#include "Domains/Animation/BoneAuthoring/Motion/UeAgentActiveMotion.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneModelData.h"
#include "Algo/BinarySearch.h"

namespace UE::UAI::BoneAuthoring::Motion
{
namespace
{
FVector Mask(FVector V, uint8 Axes)
{
	for (int32 I = 0; I < 3; ++I)
		if (!(Axes & (1 << I)))
			V[I] = 0;
	return V;
}
FQuat Quat(FVector4d V)
{
	return FQuat(V.X, V.Y, V.Z, V.W).GetNormalized();
}
FVector Coord(FVector4d V, bool Scale)
{
	return Scale ? FVector(FMath::Loge(V.X), FMath::Loge(V.Y), FMath::Loge(V.Z)) : FVector(V.X, V.Y, V.Z);
}
void Geometry(const FPathCubic &P, bool Rot, double U, FVector &X, FVector &V, FVector *A)
{
	X = FMath::CubicInterp(P.Start, P.T0, P.End, P.T1, U);
	V = FMath::CubicInterpDerivative(P.Start, P.T0, P.End, P.T1, U);
	if (A)
	{
		*A = FMath::CubicInterpSecondDerivative(P.Start, P.T0, P.End, P.T1, U);
		if (Rot)
			*A = Math::AngularAcceleration(X, V, *A) * (180. / UE_PI);
	}
	if (Rot)
		V = Math::RotationDerivative(X, V, false) * (180. / UE_PI);
}
double Norm(const FPathPiece &P, bool Rot, double U)
{
	FVector X, V;
	Geometry(P, Rot, U, X, V, nullptr);
	if (P.Turn)
	{
		FVector W;
		Geometry(*P.Turn, true, U, X, W, nullptr);
		return FMath::Sqrt(V.SizeSquared() + (W * P.Turn->CmPerDegree).SizeSquared());
	}
	return V.Size();
}
double Simpson(double A, double B, double F0, double F1, double F2)
{
	return (B - A) * (F0 + 4. * F1 + F2) / 6.;
}
bool Integrate(FPathPiece &P, bool Rot, double A, double B, double F0, double F1, double F2, double S, double Tol,
               int32 Depth)
{
	const double M = .5 * (A + B), L = Norm(P, Rot, .5 * (A + M)), R = Norm(P, Rot, .5 * (M + B));
	const double SL = Simpson(A, M, F0, L, F1), SR = Simpson(M, B, F1, R, F2), Error = SL + SR - S;
	if (!FMath::IsFinite(Error))
		return false;
	if (FMath::Abs(Error) <= 15. * Tol)
	{
		const double End = P.ArcEnd + FMath::Max(0., SL + SR + Error / 15.);
		P.Leaves.Add({A, B, P.ArcEnd, End});
		P.ArcEnd = End;
		return true;
	}
	return Depth > 0 && Integrate(P, Rot, A, M, F0, L, F1, SL, Tol * .5, Depth - 1) &&
	       Integrate(P, Rot, M, B, F1, R, F2, SR, Tol * .5, Depth - 1);
}
double Partial(const FPathPiece &P, bool Rot, double A, double B)
{
	const double M = (A + B) * .5, H = (B - A) * .5;
	return H *
	       (.5688888888888889 * Norm(P, Rot, M) +
	        .4786286704993665 * (Norm(P, Rot, M - H * .5384693101056831) + Norm(P, Rot, M + H * .5384693101056831)) +
	        .2369268850561891 * (Norm(P, Rot, M - H * .9061798459386640) + Norm(P, Rot, M + H * .9061798459386640)));
}
bool Forward(const FPathCubic &P)
{
	const FVector Delta = P.End - P.Start;
	const double L = Delta.Size();
	if (L < 1e-14)
		return true;
	const FVector D = Delta / L;
	const double A = 3. * D.Dot(P.T0 + P.T1 - 2. * Delta), B = D.Dot(6. * Delta - 4. * P.T0 - 2. * P.T1),
	             C = D.Dot(P.T0);
	double Min = FMath::Min(C, A + B + C);
	if (A > 0)
	{
		const double U = -B / (2. * A);
		if (U > 0 && U < 1)
			Min = FMath::Min(Min, (A * U + B) * U + C);
	}
	return Min >= -1e-11 * L;
}
bool Error(const Models::FOperation &Op, int32 Key, FString Why, AssetEdit::FIssue &I, bool Handoff = false)
{
	auto At = Op.Use.Source;
	if (Handoff)
		At.Append({TEXT("handoff"), TEXT("velocity")});
	else
	{
		At.Add(TEXT("keys"));
		if (Key >= 0)
			At.Add(LexToString(Key));
	}
	I = {TEXT("animation_target_path_conflict"), MoveTemp(Why), MoveTemp(At)};
	I.File = TEXT("animation.hjson");
	return false;
}
// Length on R^3 x SO(3) measures angular travel at the control's effective
// radius. A knot is one pose, not two samples that can slide past each other.
struct FRigidSlope
{
	FVector Linear = FVector::ZeroVector, Angular = FVector::ZeroVector; // angular part in equivalent cm
	double Size() const { return FMath::Sqrt(Linear.SizeSquared() + Angular.SizeSquared()); }
	FRigidSlope Unit() const
	{
		const double S = Size();
		return S > 1.e-12 ? FRigidSlope{Linear / S, Angular / S} : FRigidSlope{};
	}
};
FVector Through(const FVector& A, const FVector& B)
{
	const double X = A.Size(), Y = B.Size();
	// If a component rests for a whole piece, its tangent must vanish on
	// both boundaries. The other component is still free to carry motion.
	if (X <= 1.e-12 || Y <= 1.e-12) return FVector::ZeroVector;
	return (A / X + B / Y) * (.5 * FMath::Min(X, Y));
}
void RigidPieces(const Models::FOperation& Op, FPath& Path, TBitArray<>& Stop)
{
	const auto& Poses = Op.Rigid->Poses;
	const int32 N = Poses.Num();
	const double R = Op.Rigid->RadiusCm;
	TArray<FRigidSlope> In, Out, Dir;
	In.SetNum(N);
	Out.SetNum(N);
	Dir.SetNum(N);
	TArray<double> Length;
	Length.SetNum(N - 1);
	FQuat Base = Poses[0].GetRotation();
	for (int32 I = 0; I + 1 < N; ++I)
	{
		auto& P = Path.Pieces[I];
		P.Start = Poses[I].GetTranslation();
		P.End = Poses[I+1].GetTranslation();
		P.Turn = MakeShared<FRigidTurn>();
		auto& Q = *P.Turn;
		Q.CmPerDegree = R * UE_PI / 180.;
		Q.Base = Base;
		FQuat D = (Poses[I+1].GetRotation() * Base.Inverse()).GetNormalized();
		if (D.W < 0.) D = D * -1.;
		Q.End = D.ToRotationVector();
		if (FMath::Abs(D.W) < 1.e-8)
		{
			// At exactly pi, q and -q give the same orientation but opposite
			// arcs. Continue an adjacent turn, then break a true tie by axis.
			double Sense = In[I].Angular.Dot(Q.End);
			if (FMath::Abs(Sense) < 1.e-8 && I + 2 < N)
			{
				auto Next = Poses[I+2].GetRotation() * Poses[I+1].GetRotation().Inverse();
				if (Next.W < 0.) Next = Next * -1.;
				if (Next.W > 1.e-8) Sense = Next.ToRotationVector().Dot(Q.End);
			}
			if (FMath::Abs(Sense) < 1.e-8)
			{
				int32 Axis = 0;
				for (int32 J = 1; J < 3; ++J)
					if (FMath::Abs(Q.End[J]) > FMath::Abs(Q.End[Axis])) Axis = J;
				Sense = Q.End[Axis];
			}
			if (Sense < 0.) Q.End *= -(2. * UE_DOUBLE_PI - Q.End.Size()) / Q.End.Size();
		}
		Base = (FQuat::MakeFromRotationVector(Q.End) * Base).GetNormalized();
		const FRigidSlope Chord{P.End - P.Start, Q.End * R};
		Length[I] = Chord.Size();
		In[I+1] = Length[I] > 1.e-12 ? Chord.Unit() : In[I];
		if (Length[I] <= 1.e-12 && Op.Keys[I].LockedTime && Op.Keys[I+1].LockedTime)
		{
			Stop[I] = true;
			Stop[I+1] = true;
		}
	}
	for (int32 I = N - 2; I >= 0; --I) Out[I] = Length[I] > 1.e-12 ? In[I+1] : Out[I+1];
	const bool Loop = Op.bPeriodic && !Op.ActualEntry;
	if (Loop)
	{
		In[0] = In.Last();
		Out.Last() = Out[0];
		if (Stop[0] || Stop[N-1])
		{
			Stop[0] = true;
			Stop[N-1] = true;
		}
	}
	for (int32 I = 0; I < N; ++I)
	{
		if (Stop[I]) continue;
		if (In[I].Size() <= 1.e-12) Dir[I] = Out[I];
		else if (Out[I].Size() <= 1.e-12) Dir[I] = In[I];
		else
		{
			Dir[I] = {Through(In[I].Linear, Out[I].Linear), Through(In[I].Angular, Out[I].Angular)};
			if (Dir[I].Size() < 1.e-6) Stop[I] = true;
		}
	}
	// Do not manufacture translation during an in-place turn, or a twist
	// during a pure translation, even when the previous action had both.
	auto Fit = [](const FVector& Proposed, const FVector& Edge) {
		return Proposed.Dot(Edge) > 1.e-10 ? Proposed.GetClampedToMaxSize(Edge.Size()) : Edge;
	};
	if (Op.ActualEntry && !Op.ActualEntry->PreviousStop && !Stop[0])
	{
		auto Use = Op.Use;
		Use.Channel = TEXT("position");
		const auto V = RelativeRate(*Op.ActualEntry, Use, 7);
		Use.Channel = TEXT("orientation");
		const auto W = RelativeRate(*Op.ActualEntry, Use, 7);
		const auto D = FRigidSlope{V, W * (R * UE_PI / 180.)}.Unit();
		Dir[0] = {Fit(D.Linear, Dir[0].Linear), Fit(D.Angular, Dir[0].Angular)};
	}
	if (Op.ExitHint && Op.AngularExitDegS && !Stop[N-1])
	{
		const auto D = FRigidSlope{*Op.ExitHint, *Op.AngularExitDegS * (R * UE_PI / 180.)}.Unit();
		Dir.Last() = {Fit(D.Linear, Dir.Last().Linear), Fit(D.Angular, Dir.Last().Angular)};
	}
	for (int32 I = 0; I + 1 < N; ++I)
	{
		auto& P = Path.Pieces[I];
		auto& Q = *P.Turn;
		P.T0 = Dir[I].Linear * Length[I];
		P.T1 = Dir[I+1].Linear * Length[I];
		Q.T0 = Dir[I].Angular * (Length[I] / R);
		Q.T1 = Math::RotationDerivative(Q.End, Dir[I+1].Angular * (Length[I] / R), true);
	}
}
bool FinishPath(const Models::FOperation& Op, FPath& P, const TBitArray<>& Stop, FPath& Result, AssetEdit::FIssue& Issue)
{
	const int32 N = Op.Keys.Num();
	double Arc = 0.;
	for (int32 I = 0; I < N - 1; ++I)
	{
		auto &B = P.Pieces[I];
		B.ArcBegin = B.ArcEnd = Arc;
		P.Knots[I].Arc = Arc;
		P.Knots[I].Stop = Stop[I];
		const double F0 = Norm(B, P.Rotation, 0), F1 = Norm(B, P.Rotation, .5), F2 = Norm(B, P.Rotation, 1);
		const double S = Simpson(0, 1, F0, F1, F2);
		if (!Integrate(B, P.Rotation, 0, 1, F0, F1, F2, S, 1e-5 * FMath::Max(1., S) / (N - 1), 12))
			return Error(Op, I, TEXT("Arc integration did not reach the specified tolerance."), Issue);
		Arc = B.ArcEnd;
	}
	P.Knots.Last().Arc = Arc;
	P.Knots.Last().Stop = Stop[N - 1];
	Result = MoveTemp(P);
	return true;
}
} // namespace
bool CompilePath(const Models::FOperation &Op, FPath &Result, AssetEdit::FIssue &Issue)
{
	using namespace Models;
	if (Op.Keys.Num() < 2)
		return Error(Op, 0, TEXT("The path needs two original keys."), Issue);
	FPath P;
	P.Use = Op.Use;
	P.Axes = Op.Axes;
	P.Rotation = !Op.Rigid && Data::Rotation(Op.Use);
	if (const auto Timing = Data::Child(Op.Intent, TEXT("timing")))
		P.CheckArcResidual = Timing->HasField(TEXT("limits"));
	P.Scale = Data::Scale(Op.Use);
	const int32 N = Op.Keys.Num();
	TArray<FVector> Chord, Dir;
	TArray<double> Len;
	TBitArray<> NearPi(false, N - 1), Locked(false, N), Stop(false, N);
	Chord.SetNum(N - 1);
	Len.SetNum(N - 1);
	Dir.Init(FVector::ZeroVector, N);
	P.Pieces.SetNum(N - 1);
	P.Knots.SetNum(N);
	for (int32 I = 0; I < N; ++I)
	{
		P.Knots[I].Key = Op.Keys[I].Id;
		P.Knots[I].Value = Op.Keys[I].Value;
	}
	if (Op.Rigid)
	{
		RigidPieces(Op, P, Stop);
		return FinishPath(Op, P, Stop, Result, Issue);
	}
	for (int32 I = 0; I < N - 1; ++I)
	{
		auto &Piece = P.Pieces[I];
		if (P.Rotation)
		{
			Piece.Base = Quat(Op.Keys[I].Value);
			FQuat D = Quat(Op.Keys[I + 1].Value) * Piece.Base.Inverse();
			if (D.W < 0)
				D = D * -1.;
			Chord[I] = D.ToRotationVector();
			NearPi[I] = FMath::Abs(Chord[I].Size() - UE_PI) < 1e-5;
		}
		else
		{
			const FVector Start = Coord(Op.Keys[I].Value, P.Scale), End = Coord(Op.Keys[I + 1].Value, P.Scale);
			const FVector Frozen = Coord(Op.Keys[0].Value, P.Scale);
			Piece.Start = Frozen + Mask(Start - Frozen, P.Axes);
			Chord[I] = Mask(End - Start, P.Axes);
		}
		Len[I] = Chord[I].Size();
	}
	auto ReadVector = [](const Models::FObject &O, const TCHAR *K) -> TOptional<FVector> {
		auto V = O ? O->TryGetField(K) : nullptr;
		FVector4d A(0, 0, 0, 0);
		if (Models::Data::ReadValue(V, 3, A))
			return FVector(A.X, A.Y, A.Z);
		return {};
	};
	auto Handoff = Models::Data::Child(Op.Intent, TEXT("handoff"));
	auto Explicit = ReadVector(Handoff, TEXT("velocity"));
	TOptional<FVector> StartDirection;
	bool LockStart = false;
	if (Op.ActualEntry)
	{
		const auto &E = *Op.ActualEntry;
		if (E.PreviousActive && E.SameAnchorChannel && E.SameReference && E.PreviousExplicitVelocity)
		{
			const uint8 Continuing = E.ContinuingAxes & P.Axes;
			StartDirection = Mask(*E.PreviousExplicitVelocity, Continuing) +
			                 Mask(RelativeRate(E, Op.Use, P.Axes), P.Axes & ~Continuing);
			LockStart = !Mask(*E.PreviousExplicitVelocity, Continuing).IsNearlyZero();
		}
		else if (E.FitIncomingDirection)
			StartDirection = RelativeRate(E, Op.Use, P.Axes);
	}
	for (int32 I = 0; I < N - 1; ++I)
	{
		if (NearPi[I])
		{
			FVector Witness = FVector::ZeroVector;
			if (I > 0 && !NearPi[I - 1])
				Witness = Chord[I - 1].GetSafeNormal();
			if (Witness.IsNearlyZero() && I + 1 < N - 1 && !NearPi[I + 1])
				Witness = Chord[I + 1].GetSafeNormal();
			if (Witness.IsNearlyZero() && I == 0 && StartDirection)
				Witness = StartDirection->GetSafeNormal();
			if (Witness.IsNearlyZero() && I == N - 2 && Explicit)
				Witness = Explicit->GetSafeNormal();
			const double Sign = Witness.Dot(Chord[I].GetSafeNormal());
			if (FMath::Abs(Sign) < 1e-5)
				return Error(Op, I + 1,
				             TEXT("Near-pi orientation branch is ambiguous at this key pair; provide an intermediate "
				                  "pose or boundary direction."),
				             Issue);
			if (Sign < 0)
			{
				Chord[I] *= -(2. * UE_PI - Len[I]) / Len[I];
				Len[I] = Chord[I].Size();
			}
		}
		P.Pieces[I].End = P.Pieces[I].Start + Chord[I];
		if (P.Rotation && I > 0)
		{
			const auto &Previous = P.Pieces[I - 1];
			const auto Aligned = (FQuat::MakeFromRotationVector(Previous.End) * Previous.Base).GetNormalized();
			if ((P.Pieces[I].Base | Aligned) < 0.)
				P.Pieces[I].Base = P.Pieces[I].Base * -1.;
		}
	}
	// Skip ordinary coincident keys when deriving a shared passage tangent; locked duplicate endpoints form a dwell.
	TArray<FVector> Incoming, Outgoing;
	Incoming.Init(FVector::ZeroVector, N);
	Outgoing.Init(FVector::ZeroVector, N);
	for (int32 I = 1; I < N; ++I)
		Incoming[I] = Len[I - 1] > 1e-14 ? Chord[I - 1] / Len[I - 1] : Incoming[I - 1];
	for (int32 I = N - 2; I >= 0; --I)
		Outgoing[I] = Len[I] > 1e-14 ? Chord[I] / Len[I] : Outgoing[I + 1];
	for (int32 I = 0; I < N; ++I)
	{
		const bool HasIn = !Incoming[I].IsNearlyZero(), HasOut = !Outgoing[I].IsNearlyZero();
		Dir[I] = HasIn && HasOut ? .5 * (Incoming[I] + Outgoing[I]) : HasIn ? Incoming[I] : Outgoing[I];
		if (HasIn && HasOut && Dir[I].Size() < 1e-5)
		{
			Dir[I] = FVector::ZeroVector;
			Stop[I] = true;
		}
		if (I && Len[I - 1] <= 1e-14 && Op.Keys[I - 1].LockedTime && Op.Keys[I].LockedTime)
		{
			Stop[I] = true;
			Stop[I - 1] = true;
			Dir[I] = Dir[I - 1] = FVector::ZeroVector;
		}
	}
	// Both chords meet at the seam. Preserve a dwell or reversal.
	const bool Wrap = Op.bPeriodic && !Op.ActualEntry && !Explicit;
	if (Wrap)
	{
		const FVector Tangent = .5 * (Incoming.Last() + Outgoing[0]);
		const bool Hold = Stop[0] || Stop[N - 1] || Tangent.Size() < 1.e-5;
		Stop[0] = Hold;
		Stop[N - 1] = Hold;
		Dir[0] = Dir.Last() = Hold ? FVector::ZeroVector : Tangent;
	}
	if (StartDirection && !StartDirection->IsNearlyZero())
	{
		Dir[0] = StartDirection->GetSafeNormal();
		Locked[0] = LockStart;
	}
	if (!Explicit && Op.ExitHint && !Stop[N - 1] && !Op.ExitHint->IsNearlyZero())
		Dir.Last() = Op.ExitHint->GetSafeNormal();
	if (Explicit && !Explicit->IsNearlyZero())
	{
		const FVector Active = Mask(*Explicit, P.Axes);
		if ((Active - *Explicit).Size() > 1e-8)
			return Error(Op, N - 1, TEXT("The explicit velocity uses an inactive axis."), Issue, true);
		Dir.Last() = Active.GetSafeNormal();
		Locked[N - 1] = true;
	}
	for (int32 Pass = 0; Pass <= 9; ++Pass)
	{
		TBitArray<> Shrink(false, N);
		bool Changed = false;
		for (int32 I = 0; I < N - 1; ++I)
		{
			auto &B = P.Pieces[I];
			B.T0 = Dir[I] * Len[I];
			B.T1 = Dir[I + 1] * Len[I];
			if (P.Rotation)
				B.T1 = Math::RotationDerivative(B.End, B.T1, true);
			if (!Forward(B))
			{
				if (Pass == 9 || (Locked[I] && Locked[I + 1]))
					return Error(Op, I + 1, TEXT("Locked boundary direction reverses the projected path."), Issue,
					             Locked[N - 1] && I == N - 2);
				if (!Locked[I])
					Shrink[I] = true;
				if (!Locked[I + 1])
					Shrink[I + 1] = true;
				Changed = true;
			}
		}
		if (!Changed)
			break;
		if (Wrap && (Shrink[0] || Shrink[N - 1]))
		{
			Shrink[0] = true;
			Shrink[N - 1] = true;
		}
		for (TConstSetBitIterator<> It(Shrink); It; ++It)
		{
			const int32 I = It.GetIndex();
			Dir[I] *= Pass == 8 ? 0. : .5;
			if (Pass == 8)
				Stop[I] = true;
		}
	}
	return FinishPath(Op, P, Stop, Result, Issue);
}
void FPathPiece::Derivatives(bool Rot, double U, FVector &Velocity, FVector &Acceleration) const
{
	FVector X;
	Geometry(*this, Rot, U, X, Velocity, &Acceleration);
}
double FPathPiece::ArcAt(bool Rot, const FArcLeaf &Leaf, double U) const
{
	return Leaf.ArcBegin + Partial(*this, Rot, Leaf.Begin, U);
}
bool FPath::Sample(double Arc, bool Left, Models::FSample &Out, bool AngularView) const
{
	if (Pieces.IsEmpty() || !FMath::IsFinite(Arc) || Arc < 0 || Arc > Knots.Last().Arc)
		return false;
	if (Knots.Last().Arc == 0)
	{
		Out = {};
		Out.Value = Knots[0].Value;
		if (Pieces[0].Turn)
		{
			const auto Q = Pieces[0].Turn->Base;
			Out.Value = AngularView ? FVector4d(Q.X, Q.Y, Q.Z, Q.W) : FVector4d(Pieces[0].Start, 0.);
		}
		return true;
	}
	int32 Index = Left ? Algo::LowerBoundBy(Pieces, Arc, &FPathPiece::ArcEnd)
	                   : Algo::UpperBoundBy(Pieces, Arc, &FPathPiece::ArcEnd);
	Index = FMath::Clamp(Index, 0, Pieces.Num() - 1);
	while (Index + 1 < Pieces.Num() && Pieces[Index].ArcEnd == Pieces[Index].ArcBegin)
		++Index;
	while (Index > 0 && Pieces[Index].ArcEnd == Pieces[Index].ArcBegin)
		--Index;
	const auto &P = Pieces[Index];
	double U = Arc <= P.ArcBegin ? 0. : 1.;
	if (P.ArcBegin < Arc && Arc < P.ArcEnd)
	{
		const auto &L = P.Leaves[FMath::Min(Algo::LowerBoundBy(P.Leaves, Arc, &FArcLeaf::ArcEnd), P.Leaves.Num() - 1)];
		double A = L.Begin, B = L.End;
		U = FMath::Lerp(A, B, (Arc - L.ArcBegin) / (L.ArcEnd - L.ArcBegin));
		const int MaxSteps = CheckArcResidual ? 64 : 24;
		for (int32 I = 0; I < MaxSteps; ++I)
		{
			const double Residual = L.ArcBegin + Partial(P, Rotation, L.Begin, U) - Arc;
			if (FMath::Abs(Residual) <= 1e-8 * FMath::Max(1., L.ArcEnd - L.ArcBegin))
				break;
			if (CheckArcResidual && I + 1 == MaxSteps)
				return false;
			if (Residual > 0)
				B = U;
			else
				A = U;
			const double Speed = Norm(P, Rotation, U), Next = Speed > 1e-12 ? U - Residual / Speed : A;
			U = I < 24 && Next > A && Next < B ? Next : (A + B) * .5;
		}
	}
	FVector X, V, A;
	Geometry(P, Rotation, U, X, V, &A);
	if (P.Turn)
	{
		FVector Y, W, Alpha;
		Geometry(*P.Turn, true, U, Y, W, &Alpha);
		const auto Q = (FQuat::MakeFromRotationVector(Y) * P.Turn->Base).GetNormalized();
		Out.Value = AngularView ? FVector4d(Q.X, Q.Y, Q.Z, Q.W) : FVector4d(X, 0.);
		const double K2 = FMath::Square(P.Turn->CmPerDegree);
		double Speed2 = V.SizeSquared() + K2 * W.SizeSquared();
		if (Speed2 < 1.e-22)
		{
			const double Near = U < .5 ? 1.e-7 : 1. - 1.e-7;
			Geometry(P, false, Near, X, V, &A);
			Geometry(*P.Turn, true, Near, Y, W, &Alpha);
			Speed2 = V.SizeSquared() + K2 * W.SizeSquared();
		}
		const auto D = AngularView ? W : V;
		const double Rate = V.Dot(A) + K2 * W.Dot(Alpha);
		Out.Velocity = Speed2 > 0. ? D / FMath::Sqrt(Speed2) : FVector::ZeroVector;
		Out.Acceleration = Speed2 > 0. ? ((AngularView ? Alpha : A) - D * (Rate / Speed2)) / Speed2 : FVector::ZeroVector;
		return !Out.Velocity.ContainsNaN() && !Out.Acceleration.ContainsNaN();
	}
	if (Rotation)
	{
		auto Q = (FQuat::MakeFromRotationVector(X) * P.Base).GetNormalized();
		Out.Value = FVector4d(Q.X, Q.Y, Q.Z, Q.W);
	}
	else
	{
		if (Scale)
			X = FVector(FMath::Exp(X.X), FMath::Exp(X.Y), FMath::Exp(X.Z));
		Out.Value = FVector4d(X.X, X.Y, X.Z, 0);
	}
	if (V.SizeSquared() < 1e-22)
	{
		FVector Ignored;
		Geometry(P, Rotation, U < .5 ? 1e-7 : 1. - 1e-7, Ignored, V, &A);
	}
	const double Speed = V.Size();
	Out.Velocity = Speed > 0 ? V / Speed : FVector::ZeroVector;
	Out.Acceleration = Speed > 0 ? (A - Out.Velocity * A.Dot(Out.Velocity)) / (Speed * Speed) : FVector::ZeroVector;
	return !Out.Velocity.ContainsNaN() && !Out.Acceleration.ContainsNaN();
}
Models::FObject FPath::Describe() const
{
	using namespace Models::Data;
	auto O = New();
	TArray<Models::FValue> Rows;
	auto V = [](FVector A) { return Value(FVector4d(A.X, A.Y, A.Z, 0), 3); };
	for (const auto &P : Pieces)
	{
		auto R = New();
		R->SetField(TEXT("p0"), V(P.Start));
		R->SetField(TEXT("p1"), V(P.End));
		R->SetField(TEXT("t0"), V(P.T0));
		R->SetField(TEXT("t1"), V(P.T1));
		if (Rotation)
			R->SetField(TEXT("base_xyzw"), Value(FVector4d(P.Base.X, P.Base.Y, P.Base.Z, P.Base.W), 4));
		R->SetNumberField(TEXT("s0"), P.ArcBegin);
		R->SetNumberField(TEXT("s1"), P.ArcEnd);
		Rows.Add(Obj(R));
	}
	O->SetStringField(TEXT("chart"), Rotation ? TEXT("left_exp_radians") : Scale ? TEXT("log_scale") : TEXT("cm"));
	O->SetArrayField(TEXT("hermite"), MoveTemp(Rows));
	return O;
}
} // namespace UE::UAI::BoneAuthoring::Motion
