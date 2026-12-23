#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneMotionEnvelope.h"
#include "HAL/PlatformTime.h"
#include "Algo/BinarySearch.h"
#include <limits>

namespace UE::UAI::BoneAuthoring::Motion
{
namespace
{
struct FBounds
{
	double Speed = 0., First = 0., Second = 0.;
};
FBounds DerivativeBounds(const FCurvatureSpan &C, double A, double B)
{
	const double M = (A + B) * .5, H = (B - A) * .5;
	const auto &P = *C.Path;
	const double J = C.Third.Size();
	const double Acc = (C.Second0 + M * C.Third).Size() + H * J;
	const double V = FMath::CubicInterpDerivative(P.Start, P.T0, P.End, P.T1, M).Size() + H * Acc;
	// J_l(b)=integral Exp(t[b])dt. Orthogonality bounds its first and second differentials by 1/2 and 1/3.
	return {C.DistanceScale * V, C.DistanceScale * (Acc + (C.Angular ? .5 * V * V : 0.)),
	        C.DistanceScale * (J + (C.Angular ? 1.5 * V * Acc + V * V * V / 3. : 0.))};
}
double TimeAtArc(const FTimePiece &P, const FTimeLaw &L, double Arc, bool Upper)
{
	if (Arc <= P.S0)
		return P.Begin;
	if (Arc >= P.S1)
		return P.End;
	double A = P.Begin, B = P.End;
	for (int I = 0; I < 48; ++I)
	{
		const double M = (A + B) * .5;
		double V = 0., Acc = 0.;
		const double S = P.At(M, false, L, V, Acc);
		if (S < Arc)
			A = M;
		else
			B = M;
	}
	return Upper ? B : A;
}
double SpeedBound(const FTimePiece &P, const FTimingExtrema &X, const FTimeLaw &L, double A, double B)
{
	double M = 0.;
	auto Point = [&](double T) {
		double V = 0., Acc = 0.;
		P.At(T, false, L, V, Acc);
		M = FMath::Max(M, V);
	};
	Point(A);
	Point(B);
	for (double T : X.SpeedTimes)
		if (A < T && T < B)
			Point(T);
	return M;
}
bool Parallel(const FVector &A, const FVector &B)
{
	const auto C = A.Cross(B);
	return C.X == 0. && C.Y == 0. && C.Z == 0.;
}
struct FSpan
{
	double A, B;
};
} // namespace
FEnvelope::FEnvelope(const Models::FCandidate &In, const FLimits &Settings) : Path(In), Limits(Settings)
{
	const double Start = FPlatformTime::Seconds();
	if (Limits[ELimit::Normal] > 0.)
	{
		if (Path.Geometry)
			for (const auto &P : Path.Geometry->Pieces)
			{
				auto &C = Geometry.AddDefaulted_GetRef();
				C.Path = &P;
				C.Angular = Path.Geometry->Rotation;
				C.DistanceScale = C.Angular ? 180. / UE_PI : 1.;
				const FVector D = P.End - P.Start;
				C.Second0 = 6. * D - 4. * P.T0 - 2. * P.T1;
				C.Third = 6. * (P.T0 + P.T1 - 2. * D);
				C.Straight =
				    Parallel(P.T0, D) && Parallel(P.T1, D) && Parallel(P.T0, P.T1) &&
				    (!C.Angular || (Parallel(P.Start, D) && Parallel(P.Start, P.T0) && Parallel(P.Start, P.T1)));
			}
		for (int I = 1; I + 1 < Path.Points.Num(); ++I)
		{
			const double S = Path.Points[I].Arc;
			if (S <= 0. || S >= Path.Points.Last().Arc)
				continue;
			Models::FSample A, B;
			if (Path.SamplePath(S, true, A) && Path.SamplePath(S, false, B) && (A.Velocity - B.Velocity).Size() > 1.e-6)
				Corners.AddUnique(S);
		}
	}
	PrepareMs = (FPlatformTime::Seconds() - Start) * 1000.;
}
void FEnvelope::CheckCurvature(const FTimeLaw &L, TConstArrayView<FTimingExtrema> X, int Budget, FLimitReport &R) const
{
	const double Cap = Limits[ELimit::Normal];
	for (double S : Corners)
	{
		const int K = FMath::Clamp(Algo::LowerBoundBy(L.Pieces, S, &FTimePiece::S1), 0, L.Pieces.Num() - 1);
		const auto &P = L.Pieces[K];
		const double T = TimeAtArc(P, L, S, true);
		double V = 0., A = 0.;
		P.At(T, true, L, V, A);
		if (S == P.S1 && L.Pieces.IsValidIndex(K + 1))
			V = FMath::Max(V, L.Pieces[K + 1].V0);
		if (V > 1.e-9)
		{
			R.Status = ELimitStatus::Exceeded;
			R.Field = ELimit::Normal;
			R.Piece = K;
			R.Begin = R.End = T;
			R.Arc = S;
			R.Actual = V;
			R.Cap = 0.;
			R.Corner = true;
			R.Reason = TEXT("A tangent direction jump requires zero scalar speed on both sides of this path knot.");
			return;
		}
	}
	auto Unknown = [&](int K, double A, double B, const TCHAR *Why) {
		if (R.Status == ELimitStatus::Within)
		{
			R.Status = ELimitStatus::Unconfirmed;
			R.Field = ELimit::Normal;
			R.Piece = K;
			R.Begin = A;
			R.End = B;
			R.Cap = Cap;
			R.Reason = Why;
		}
		else if (R.Status == ELimitStatus::Unconfirmed && R.Begin <= B && A <= R.End)
		{
			R.Begin = FMath::Min(R.Begin, A);
			R.End = FMath::Max(R.End, B);
		}
	};
	for (const auto &C : Geometry)
	{
		const auto &Curve = *C.Path;
		if (C.Straight || Curve.ArcBegin == Curve.ArcEnd)
			continue;
		for (const auto &Leaf : Curve.Leaves)
		{
			if (Leaf.ArcEnd <= Leaf.ArcBegin)
				continue;
			const auto Wide = DerivativeBounds(C, Leaf.Begin, Leaf.End);
			// The existing five-point positive-weight Gauss evaluator for arc(l,u) has this Lipschitz bound.
			const double ArcSlope = Wide.Speed + (Leaf.End - Leaf.Begin) * Wide.First;
			const double ArcError = 1.e-8 * FMath::Max(1., Leaf.ArcEnd - Leaf.ArcBegin);
			const int Start = FMath::Max(0, Algo::LowerBoundBy(L.Pieces, Leaf.ArcBegin, &FTimePiece::S1));
			for (int K = Start; K < L.Pieces.Num() && L.Pieces[K].S0 <= Leaf.ArcEnd; ++K)
			{
				const auto &P = L.Pieces[K];
				if (P.S1 == P.S0)
					continue;
				TArray<FSpan, TInlineAllocator<24>> Stack;
				Stack.Add({Leaf.Begin, Leaf.End});
				while (!Stack.IsEmpty())
				{
					const auto Range = Stack.Pop(EAllowShrinking::No);
					const double M = (Range.A + Range.B) * .5, H = (Range.B - Range.A) * .5;
					TPair<double, double> Key(Range.A, Range.B);
					const auto *Cell = C.Cells.Find(Key);
					if (!Cell)
					{
						auto &V = C.Cells.Add(Key);
						V.Center = Curve.ArcAt(C.Angular, Leaf, M);
						V.LowArc = Range.A == Leaf.Begin
						               ? Leaf.ArcBegin
						               : FMath::Max(Leaf.ArcBegin, V.Center - H * ArcSlope - ArcError);
						V.HighArc = Range.B == Leaf.End ? Leaf.ArcEnd
						                                : FMath::Min(Leaf.ArcEnd, V.Center + H * ArcSlope + ArcError);
						FVector Tangent, Acc;
						Curve.Derivatives(C.Angular, M, Tangent, Acc);
						const auto D = DerivativeBounds(C, Range.A, Range.B);
						const double Lower = Tangent.Size() - H * D.First;
						const double Numer = Tangent.Cross(Acc).Size() + H * D.Speed * D.Second;
						V.CurvatureUpper = Lower > 0. ? Numer / (Lower * Lower * Lower) : DBL_MAX;
						Cell = &V;
						++R.GeometryBuilds;
					}
					else
						++R.GeometryReuses;
					const double Lo = FMath::Max(P.S0, Cell->LowArc), Hi = FMath::Min(P.S1, Cell->HighArc);
					if (Hi < Lo)
						continue;
					const double A = TimeAtArc(P, L, Lo, false), B = TimeAtArc(P, L, Hi, true);
					if (R.Intervals >= Budget)
					{
						Unknown(
						    K, A, B,
						    TEXT(
						        "First interval remaining when the curvature/speed subdivision budget was exhausted."));
						return;
					}
					++R.Intervals;
					const double Speed = SpeedBound(P, X[K], L, A, B);
					const double Upper = NormalAcceleration(Cell->CurvatureUpper, Speed);
					if (Upper <= Cap * (1. - 64. * std::numeric_limits<double>::epsilon()))
					{
						R.NormalUpper = FMath::Max(R.NormalUpper, Upper);
						continue;
					}
					auto Witness = [&](double S, bool Left) {
						const double T = TimeAtArc(P, L, S, Left);
						double W = 0., Accel = 0.;
						P.At(T, Left, L, W, Accel);
						Models::FSample Sample;
						if (Path.SamplePath(S, Left, Sample))
							ReportValue(R, ELimit::Normal, K, T, S, NormalAcceleration(Sample.Acceleration.Size(), W),
							            Left);
					};
					// Test exact path arcs. Recovering a knot's arc from its time can round onto the other side.
					if (Range.A == Leaf.Begin && Range.B == Leaf.End)
					{
						Witness(Lo, false);
						Witness(Hi, true);
					}
					Witness(FMath::Clamp(Cell->Center, Lo, Hi), false);
					// Once invalid, keep the stronger witness from remaining coarse leaves for the same
					// local refit. Further subdivision cannot make this candidate acceptable.
					if (R.Status == ELimitStatus::Exceeded && R.Field == ELimit::Normal)
						continue;
					if (M == Range.A || M == Range.B || H <= 1.e-12)
					{
						Unknown(
						    K, A, B,
						    TEXT("The one-sided tangent or conservative curvature upper bound remains unresolved."));
						continue;
					}
					Stack.Add({M, Range.B});
					Stack.Add({Range.A, M});
				}
			}
		}
	}
}
} // namespace UE::UAI::BoneAuthoring::Motion
