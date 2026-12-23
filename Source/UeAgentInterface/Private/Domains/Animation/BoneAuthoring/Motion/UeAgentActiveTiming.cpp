#include "Domains/Animation/BoneAuthoring/Motion/UeAgentMotionTimingFit.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneMotionEnvelope.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneModelData.h"
#include "Algo/BinarySearch.h"
#include "Math/PolynomialRootSolver.h"
#include <limits>

namespace UE::UAI::BoneAuthoring::Motion
{
namespace
{
using namespace Models;
double Since(FRational A, FRational B)
{
	FRational D;
	return A.Numerator != MIN_int64 && B.Add({-A.Numerator, A.Denominator}, D) ? D.AsDouble()
	                                                                           : B.AsDouble() - A.AsDouble();
}
bool Error(const FOperation &Op, const TCHAR *Code, TArray<FString> At, const FString &Why, AssetEdit::FIssue &Issue)
{
	auto Source = Op.Use.Source;
	Source.Append(MoveTemp(At));
	Issue = {Code, Why, MoveTemp(Source)};
	Issue.File = TEXT("animation.hjson");
	return false;
}
bool Shape(const FObject &Params, const TCHAR *Name, Math::FBetaShape &Out)
{
	if (!Params->HasField(Name))
		return true;
	const TArray<FValue> *Values = nullptr;
	double A = 0, B = 0;
	if (!Params->TryGetArrayField(Name, Values) || Values->Num() != 2 || (*Values)[0]->Type != EJson::Number ||
	    !(*Values)[0]->TryGetNumber(A) || (*Values)[1]->Type != EJson::Number || !(*Values)[1]->TryGetNumber(B) ||
	    !FMath::IsFinite(A) || !FMath::IsFinite(B) || A <= 1 || B <= 1)
		return false;
	Out = Math::FBetaShape(A, B);
	Math::FBetaPoint P;
	return Out.At((A - 1.) / (A + B - 2.), P);
}
struct FSchedule
{
	double Up = 0., Down = 0., Ia = 0., Ib = 0.;
	TOptional<double> RequestedPeak;
};
bool ReadProfile(const FOperation &Op, FFrameRate Display, FTimeLaw &Law, FSchedule &S, AssetEdit::FIssue &I)
{
	const auto P = Data::Child(Op.Intent, TEXT("timing"));
	if (!P)
		return true;
	FString Profile = TEXT("hermite");
	P->TryGetStringField(TEXT("profile"), Profile);
	auto Bad = [&](const TCHAR *Field, const TCHAR *Why) {
		return Error(Op, TEXT("animation_target_timing_conflict"), {TEXT("timing"), Field}, Why, I);
	};
	if (Profile == TEXT("hermite"))
		return true;
	if (Profile != TEXT("beta"))
		return Bad(TEXT("profile"), TEXT("Expected hermite or beta."));
	Law.Beta = true;
	const auto MovingEnd = Op.HoldBegin && Law.Window.Begin < *Op.HoldBegin ? *Op.HoldBegin : Law.Window.End;
	const double Frames = Since(Law.Window.Begin, MovingEnd) * Display.AsDecimal();
	auto Fraction = [&](const TCHAR *Name, double &F) {
		double V = 0;
		if (!P->TryGetNumberField(Name, V) || !FMath::IsFinite(V) || !(V > 0) || !(Frames > 0))
			return false;
		F = V / Frames;
		return true;
	};
	if (!Fraction(TEXT("accel_frames"), S.Up))
		return Bad(TEXT("accel_frames"), TEXT("Provide positive acceleration frames."));
	if (!Fraction(TEXT("brake_frames"), S.Down) || S.Up + S.Down > 1. + 1e-12)
		return Bad(TEXT("brake_frames"),
		           TEXT("Positive acceleration and braking durations must fit the locked window."));
	S.Down = FMath::Min(S.Down, 1. - S.Up);
	if (!Shape(P, TEXT("accel_shape"), Law.Accel))
		return Bad(TEXT("accel_shape"), TEXT("The finite beta shape must exceed one and converge."));
	const auto Power = Data::Child(P, TEXT("brake_shape"));
	if (Power)
	{
		FString Kind;
		if (!Power->TryGetStringField(TEXT("kind"), Kind) || Kind != TEXT("power") ||
		    !Power->TryGetNumberField(TEXT("exponent"), Law.BrakePower) || !FMath::IsFinite(Law.BrakePower) ||
		    Law.BrakePower <= 1.)
			return Bad(TEXT("brake_shape"), TEXT("Expected a power brake with exponent greater than one."));
	}
	else if (!Shape(P, TEXT("brake_shape"), Law.Brake))
		return Bad(TEXT("brake_shape"), TEXT("The finite beta shape must exceed one and converge."));
	S.Ia = Law.Accel.B / (Law.Accel.A + Law.Accel.B);
	S.Ib = Law.BrakePower ? Law.BrakePower / (1. + Law.BrakePower) : Law.Brake.B / (Law.Brake.A + Law.Brake.B);
	if (P->HasField(TEXT("peak_speed")))
	{
		double V = 0.;
		if (!P->TryGetNumberField(TEXT("peak_speed"), V) || !FMath::IsFinite(V) || V <= 0.)
			return Bad(TEXT("peak_speed"), TEXT("Provide a positive finite peak in channel units per second."));
		S.RequestedPeak = V;
	}
	return true;
}
void BetaPiece(FTimePiece &P, const FSchedule &S, bool Sensitivity = false)
{
	const double T = P.End - P.Begin;
	P.AccelTime = S.Up * T;
	P.BrakeTime = S.Down * T;
	const double W = T - P.AccelTime * (1. - S.Ia) - P.BrakeTime * S.Ib;
	P.Peak = (P.S1 - P.S0 - P.AccelTime * (1. - S.Ia) * P.V0 - P.BrakeTime * S.Ib * P.V1) / W;
	if (!Sensitivity)
		P.Peak = FMath::Max(0., P.Peak);
	P.AccelArea = P.AccelTime * (P.V0 + (P.Peak - P.V0) * S.Ia);
}
void Quintic(FTimePiece &P, double A0, double A1)
{
	const double T = P.End - P.Begin, D0 = P.V0 * T, D1 = P.V1 * T, E0 = A0 * T * T, E1 = A1 * T * T;
	const double Delta = P.S1 - P.S0 - D0 - .5 * E0, U = D1 - D0 - E0, V = E1 - E0;
	auto &C = P.Coeff;
	C[0] = 0;
	C[1] = D0;
	C[2] = .5 * E0;
	C[3] = 10 * Delta - 4 * U + .5 * V;
	C[4] = -15 * Delta + 7 * U - V;
	C[5] = 6 * Delta - 3 * U + .5 * V;
}
double Slope(const double *C, double U)
{
	return C[1] + U * (2 * C[2] + U * (3 * C[3] + U * (4 * C[4] + U * 5 * C[5])));
}
bool Monotone(FTimePiece &P)
{
	const auto &C = P.Coeff;
	const double A[] = {2 * C[2], 6 * C[3], 12 * C[4], 20 * C[5]};
	UE::Math::TPolynomialRootSolver<double, 3> Roots(MakeArrayView(A), 0., 1., 1e-12, 48, 1e-11);
	double Lo = FMath::Min(P.V0, P.V1), Hi = FMath::Max(P.V0, P.V1);
	for (double U : Roots.Roots)
	{
		const double V = Slope(C, U) / (P.End - P.Begin);
		Lo = FMath::Min(Lo, V);
		Hi = FMath::Max(Hi, V);
	}
	P.Peak = Hi;
	return FMath::IsFinite(Hi) && Lo >= -1e-10 * FMath::Max(1., Hi);
}
void SetPieces(const TArray<FSpeedBoundary> &E, FTimeLaw &L)
{
	L.Pieces.SetNum(E.Num() - 1);
	for (int32 I = 0; I < L.Pieces.Num(); ++I)
	{
		auto &P = L.Pieces[I];
		const auto &A = E[I];
		const auto &B = E[I + 1];
		P.FirstKey = A.Key;
		P.LastKey = B.Key;
		P.Begin = A.Seconds;
		P.End = B.Seconds;
		P.S0 = A.Arc;
		P.S1 = B.Arc;
		P.V0 = A.Speed;
		P.V1 = B.Speed;
	}
}
bool FitQuintic(TArray<FSpeedBoundary> &E, FTimeLaw &L, int32 &Bad, int *SharedAdjustments = nullptr)
{
	const double Requested = E[0].Speed;
	const int LastPass = SharedAdjustments ? 8 : 9;
	for (int32 Pass = 0; Pass <= LastPass; ++Pass)
	{
		SetPieces(E, L);
		TBitArray<> Shrink(false, E.Num());
		bool Good = true;
		for (int32 I = 0; I < L.Pieces.Num(); ++I)
		{
			auto &P = L.Pieces[I];
			Quintic(P, E[I].Accel, E[I + 1].Accel);
			if (!Monotone(P))
			{
				Good = false;
				Bad = I;
				Shrink[I] = true;
				Shrink[I + 1] = true;
			}
		}
		if (Good)
		{
			// The scalar inlet is measured, not authored. Restore the closest feasible value with other edges held.
			if (!E[0].FixedSpeed && E[0].Speed < Requested)
			{
				auto &P = L.Pieces[0];
				double Lo = P.V0, Hi = Requested;
				for (int32 I = 0; I < 36; ++I)
				{
					P.V0 = (Lo + Hi) * .5;
					Quintic(P, E[0].Accel, E[1].Accel);
					if (Monotone(P))
						Lo = P.V0;
					else
						Hi = P.V0;
				}
				E[0].Speed = P.V0 = Lo;
				Quintic(P, E[0].Accel, E[1].Accel);
				Monotone(P);
			}
			return true;
		}
		if (Pass == LastPass)
			return false;
		if (SharedAdjustments)
			++*SharedAdjustments;
		bool Changed = false;
		for (TConstSetBitIterator<> It(Shrink); It; ++It)
		{
			auto &B = E[It.GetIndex()];
			const double F = Pass + 1 == LastPass ? 0. : .5;
			if (!B.FixedSpeed && B.Speed != 0)
			{
				B.Speed *= F;
				Changed = true;
			}
			if (!B.FixedAccel && B.Accel != 0)
			{
				B.Accel *= F;
				Changed = true;
			}
		}
		if (!Changed)
			return false;
	}
	return false;
}
void BetaBounds(const FSchedule &S, const FTimeLaw &L, const FLimits &Limits, TArray<FEdgeBound> &Out)
{
	const double Left = S.Up * (1. - S.Ia), Right = S.Down * S.Ib, W = 1. - Left - Right;
	Math::FBetaPoint Rise, Brake;
	L.Accel.At((L.Accel.A - 1.) / (L.Accel.A + L.Accel.B - 2.), Rise);
	if (!L.BrakePower)
		L.Brake.At((L.Brake.A - 1.) / (L.Brake.A + L.Brake.B - 2.), Brake);
	const double BrakeDensity = L.BrakePower ? L.BrakePower : Brake.Density;
	for (int K = 0; K < L.Pieces.Num(); ++K)
	{
		const auto &P = L.Pieces[K];
		const double H = P.End - P.Begin, Mean = (P.S1 - P.S0) / H;
		if (const double Max = Limits[ELimit::Speed]; Max > 0.)
			Out.Add({K, Left, Right, Mean - W * Max});
		if (const double Max = Limits[ELimit::Accel]; Max > 0. && Rise.Density > 0.)
			Out.Add({K, W + Left, Right, Mean - W * Max * P.AccelTime / Rise.Density});
		if (const double Max = Limits[ELimit::Brake]; Max > 0. && BrakeDensity > 0.)
			Out.Add({K, Left, W + Right, Mean - W * Max * P.BrakeTime / BrakeDensity});
	}
}
bool FitLimited(const Models::FOperation &Op, const FSchedule &S, const FEnvelope &Check, TArray<FSpeedBoundary> &E,
                FTimeLaw &L, int AlreadyUsed, AssetEdit::FIssue &Issue)
{
	const FLimits &Limits = Check.Limits;
	TArray<FEdgeBound> Bounds;
	double CheckMs = 0.;
	int Intervals = 0, Builds = 0, Reuses = 0;
	for (int Pass = AlreadyUsed; Pass <= 8; ++Pass)
	{
		auto R = Check.Check(L);
		CheckMs += R.CheckMs;
		Intervals += R.Intervals;
		Builds += R.GeometryBuilds;
		Reuses += R.GeometryReuses;
		R.Adjustments = Pass;
		if (R.Status == ELimitStatus::Within)
		{
			R.CheckMs = CheckMs;
			R.Intervals = Intervals;
			R.GeometryBuilds = Builds;
			R.GeometryReuses = Reuses;
			L.Envelope = MakeShared<FLimitReport>(MoveTemp(R));
			return true;
		}
		if (R.Status == ELimitStatus::Unconfirmed || !L.Pieces.IsValidIndex(R.Piece))
			return LimitIssue(Op, R, TEXT("The available interval evidence did not establish this candidate."), Issue);
		const int K = R.Piece;
		auto &P = L.Pieces[K];
		const bool Free[] = {!E[K].FixedSpeed, !E[K + 1].FixedSpeed, !E[K].FixedAccel && !L.Beta,
		                     !E[K + 1].FixedAccel && !L.Beta};
		if (!Free[0] && !Free[1] && !Free[2] && !Free[3])
			return LimitIssue(Op, R, TEXT("These derivatives and source times are fixed."), Issue);
		auto Limited = [&](const TCHAR *Why) {
			LimitIssue(Op, R, Why, Issue);
			Issue.Code = TEXT("animation_motion_limit_adjustment_unresolved");
			return false;
		};
		if (Pass == 8)
			return Limited(TEXT("The adjustable derivatives did not meet the limits in eight local adjustments."));
		if (R.Corner && !L.Beta)
			return Limited(TEXT("The path corner requires a stop or editable tangent at the identified arc."));
		const double H = P.End - P.Begin, SpeedScale = FMath::Max(1.e-5, (P.S1 - P.S0) / H);
		double V = 0., Acc = 0.;
		const double Arc = P.At(R.Begin, R.Left, L, V, Acc);
		const bool AtArc = R.Field == ELimit::Normal;
		const double Target = AtArc ? (R.Corner ? 0. : V * FMath::Sqrt(R.Cap / R.Actual)) : R.Cap;
		const double Current = AtArc || R.Field == ELimit::Speed ? V : R.Field == ELimit::Brake ? -Acc : Acc;
		// A fixed-arc speed cut linearizes a nonlinear time inversion. Leave a trust inset proportional
		// to the measured excess; the next candidate must still pass the original certified bound.
		const double Excess = Current - Target;
		const double Violation =
		    Excess + (AtArc && !R.Corner ? FMath::Clamp(.25 * Excess, .001 * Target, .01 * Target) : 0.);
		if (!(Violation > 0.))
			return Limited(TEXT("No regular one-sided rate gradient at this arc."));
		const double Values[] = {E[K].Speed, E[K + 1].Speed, E[K].Accel, E[K + 1].Accel};
		double Grad[4]{}, Norm = 0.;
		for (int J = 0; J < 4; ++J)
		{
			if (!Free[J])
				continue;
			// Both temporal laws are affine in the two boundary speeds (quintic also in boundary accelerations).
			// Evaluate their exact unit-basis response at fixed time, then pull back to fixed arc.
			const double Step = J < 2 ? SpeedScale : SpeedScale / H;
			auto Basis = P;
			double A0 = Values[2], A1 = Values[3];
			if (J == 0)
				Basis.V0 += Step;
			else if (J == 1)
				Basis.V1 += Step;
			else if (J == 2)
				A0 += Step;
			else
				A1 += Step;
			if (L.Beta)
				BetaPiece(Basis, S, true);
			else
				Quintic(Basis, A0, A1);
			double W = 0., A = 0.;
			const double NewArc = Basis.At(R.Begin, R.Left, L, W, A, true);
			double G = R.Field == ELimit::Accel ? A - Acc : R.Field == ELimit::Brake ? Acc - A : W - V;
			if (AtArc && V > 1.e-10)
				G -= Acc * (NewArc - Arc) / V;
			Grad[J] = G / Step;
			Norm += G * G;
		}
		if (L.Beta)
		{
			if (Pass == AlreadyUsed)
				BetaBounds(S, L, Limits, Bounds);
			if (AtArc)
			{
				if (Norm <= 1.e-20)
					return Limited(TEXT("The regular arc has no usable free rate direction."));
				Bounds.Add({K, -Grad[0], -Grad[1], Violation - Grad[0] * Values[0] - Grad[1] * Values[1]});
			}
			int Bad = 0;
			FString Why;
			if (!FitBetaEdges(E, S.Up, S.Down, S.Ia, S.Ib, S.RequestedPeak, Bad, Why, Bounds))
				return Limited(*(FString(TEXT("No accepted boundary-speed adjustment: ")) + Why));
			SetPieces(E, L);
			for (auto &X : L.Pieces)
				BetaPiece(X, S);
		}
		else
		{
			if (Norm <= 1.e-20)
				return Limited(TEXT("The measured extremum is insensitive to the free boundary derivatives."));
			const auto Old0 = E[K], Old1 = E[K + 1];
			bool Accepted = false;
			// Retain the fixed source times and the monotonicity of the changed piece and its neighbors.
			for (double Fraction : {1., .5, .25, .125})
			{
				E[K] = Old0;
				E[K + 1] = Old1;
				for (int J = 0; J < 4; ++J)
					if (Free[J])
					{
						const double Unit = J < 2 ? SpeedScale : SpeedScale / H;
						const double Delta =
						    FMath::Clamp(-Violation * Grad[J] * Unit * Unit / Norm, -2. * Unit, 2. * Unit) * Fraction;
						auto &B = E[K + (J & 1)];
						if (J < 2)
							B.Speed = FMath::Max(0., B.Speed + Delta);
						else
							B.Accel += Delta;
					}
				bool Valid = true;
				for (int J = FMath::Max(0, K - 1); J <= FMath::Min(K + 1, L.Pieces.Num() - 1); ++J)
				{
					auto &X = L.Pieces[J];
					X.V0 = E[J].Speed;
					X.V1 = E[J + 1].Speed;
					Quintic(X, E[J].Accel, E[J + 1].Accel);
					Valid &= Monotone(X);
				}
				if (Valid)
				{
					Accepted = true;
					break;
				}
			}
			if (!Accepted)
				return Limited(TEXT("The local adjustment could not retain monotone progress within its trust step."));
		}
	}
	return false;
}
bool Entry(const FOperation &Op, TArray<FSpeedBoundary> &E, FTimeLaw &L, AssetEdit::FIssue &I)
{
	auto &A = E[0];
	auto &B = E.Last();
	const bool StopStart = A.FixedSpeed, StopEnd = B.FixedSpeed;
	A.FixedSpeed = true;
	B.FixedSpeed = true;
	auto Conflict = [&](const FString &Why) {
		return Error(Op, TEXT("animation_target_handoff_conflict"), {TEXT("handoff"), TEXT("velocity")}, Why, I);
	};
	if (Op.Rigid)
	{
		const auto& Curve = Op.Path->Geometry;
		const double K2 = FMath::Square(Op.Rigid->RadiusCm * UE_PI / 180.);
		FSample Linear, Turn;
		auto Tangent = [&](double Arc, bool Left) {
			return Curve && Curve->Sample(Arc, Left, Linear) && Curve->Sample(Arc, Left, Turn, true);
		};
		if (Op.ActualEntry && Tangent(0., false))
		{
			const auto& State = *Op.ActualEntry;
			auto Use = Op.Use;
			Use.Channel = TEXT("position");
			auto& H = L.Entry;
			H.Measured = true;
			H.Relative = RelativeRate(State, Use, 7);
			Use.Channel = TEXT("orientation");
			const auto W = RelativeRate(State, Use, 7);
			H.MeasuredAlong = Linear.Velocity.Dot(H.Relative) + K2 * Turn.Velocity.Dot(W);
			H.Lateral = H.Relative - H.MeasuredAlong * Linear.Velocity;
			H.Locked = State.PreviousStop && State.SameAnchorChannel;
			H.Requested = H.Locked ? 0. : FMath::Max(0., H.MeasuredAlong);
			A.FixedSpeed = StopStart || H.Locked;
			A.Speed = StopStart ? 0. : H.Requested;
		}
		if (!StopEnd && Op.ExitHint && Op.AngularExitDegS && Tangent(B.Arc, true))
		{
			B.Speed = FMath::Max(0., Linear.Velocity.Dot(*Op.ExitHint) + K2 * Turn.Velocity.Dot(*Op.AngularExitDegS));
			B.FixedSpeed = false;
		}
		return true;
	}
	if (Op.ActualEntry)
	{
		const auto &State = *Op.ActualEntry;
		auto &H = L.Entry;
		H.Measured = true;
		H.Relative = RelativeRate(State, Op.Use, Op.Axes);
		FVector Want = H.Relative;
		const bool Same = State.PreviousActive && State.SameAnchorChannel && State.SameReference;
		if (Same && (State.PreviousStop || State.PreviousExplicitVelocity))
		{
			for (int32 Axis = 0; Axis < 3; ++Axis)
				if ((Op.Axes & State.ContinuingAxes) & (1 << Axis))
					Want[Axis] = State.PreviousStop ? 0. : (*State.PreviousExplicitVelocity)[Axis];
		}
		FSample G;
		if (!Op.Path->SamplePath(0, false, G))
			return Conflict(TEXT("The inlet has no path tangent."));
		const FVector T = G.Velocity;
		const int32 Active = Op.Axes & State.ContinuingAxes;
		const double Along = T.Dot(Want);
		H.Requested = FMath::Max(0., Along);
		H.MeasuredAlong = H.Relative.Dot(T);
		H.Lateral = H.Relative - H.MeasuredAlong * T;
		const bool Command = Same && (State.PreviousStop || State.PreviousExplicitVelocity.IsSet());
		H.Locked = Command && Active && (Active == Op.Axes || [&] {
			           for (int32 J = 0; J < 3; ++J)
				           if ((Active & (1 << J)) && FMath::Abs(T[J]) > 1e-8)
					           return true;
			           return false;
		           }());
		if (H.Locked && Active != Op.Axes)
		{
			double V = 0, W = 0;
			for (int32 J = 0; J < 3; ++J)
				if (Active & (1 << J))
				{
					V += T[J] * Want[J];
					W += T[J] * T[J];
				}
			if (W > 1e-14)
				H.Requested = FMath::Max(0., V / W);
		}
		if (Command)
		{
			for (int32 J = 0; J < 3; ++J)
				if ((Active & (1 << J)) && FMath::Abs(Want[J] - T[J] * H.Requested) > 1e-6)
					return Conflict(TEXT("Locked incoming velocity cannot follow this path direction."));
		}
		if (StopStart && H.Locked && H.Requested > 1e-8)
			return Conflict(TEXT("A fixed inlet velocity conflicts with the required dwell."));
		A.FixedSpeed = StopStart || H.Locked;
		A.Speed = StopStart ? 0. : H.Requested;
		if (!StopStart)
		{
			const auto Accel = RelativeAcceleration(State, Op.Use, Op.Axes);
			if (Accel)
				A.Accel = Accel->Dot(T);
		}
	}
	if (!StopEnd && Op.ExitHint)
	{
		FSample G;
		if (Op.Path->SamplePath(B.Arc, true, G))
		{
			B.Speed = FMath::Max(0., G.Velocity.Dot(*Op.ExitHint));
			B.FixedSpeed = false;
		}
	}
	const auto End = Data::Child(Op.Intent, TEXT("handoff"));
	if (End && End->HasField(TEXT("velocity")))
	{
		FVector4d V(0, 0, 0, 0);
		FSample G;
		if (!Data::ReadValue(End->TryGetField(TEXT("velocity")), 3, V) || !Op.Path->SamplePath(B.Arc, true, G))
			return Conflict(TEXT("Cannot read the outgoing velocity and its one-sided tangent."));
		const FVector Vec(V.X, V.Y, V.Z);
		const double Along = FMath::Max(0., G.Velocity.Dot(Vec));
		if ((Vec - Along * G.Velocity).Size() > 1e-6 || (StopEnd && Along > 1e-8))
			return Conflict(TEXT("Outgoing velocity conflicts with the endpoint direction or dwell."));
		B.Speed = Along;
		B.FixedSpeed = true;
	}
	return true;
}
} // namespace
double FTimePiece::At(double Seconds, bool Left, const FTimeLaw &L, double &Speed, double &Acceleration,bool UnclampedArc) const
{
	const double T = End - Begin, X = FMath::Clamp(Seconds - Begin, 0., T), U = X / T;
	if (S0 == S1)
	{
		Speed = Acceleration = 0.;
		return S0;
	}
	if (!L.Beta)
	{
		const auto &C = Coeff;
		Speed = X == 0 ? V0 : X == T ? V1 : Slope(C, U) / T;
		Acceleration = (2 * C[2] + U * (6 * C[3] + U * (12 * C[4] + U * 20 * C[5]))) / (T * T);
		const double Value = S0 + U * (C[1] + U * (C[2] + U * (C[3] + U * (C[4] + U * C[5]))));
		return X == 0 ? S0 : X == T ? S1 : UnclampedArc ? Value : FMath::Clamp(Value, S0, S1);
	}
	Math::FBetaPoint F;
	const double BrakeBegin = T - BrakeTime;
	auto Before = [&](double Boundary) {
		return X < Boundary - 1e-13 * T || (Left && FMath::Abs(X - Boundary) <= 1e-13 * T);
	};
	double Distance = 0;
	if (Before(AccelTime))
	{
		const double Phase = FMath::Clamp(X / AccelTime, 0., 1.);
		if (!L.Accel.At(Phase, F))
			return std::numeric_limits<double>::quiet_NaN();
		Speed = V0 + (Peak - V0) * F.CDF;
		Acceleration = (Peak - V0) * F.Density / AccelTime;
		Distance = AccelTime * (V0 * Phase + (Peak - V0) * F.Integral);
	}
	else if (Before(BrakeBegin))
	{
		Speed = Peak;
		Acceleration = 0.;
		Distance = AccelArea + (X - AccelTime) * Peak;
	}
	else
	{
		const double Phase = FMath::Clamp((X - BrakeBegin) / BrakeTime, 0., 1.), D = Peak - V1;
		Distance = AccelArea + (BrakeBegin - AccelTime) * Peak;
		if (L.BrakePower)
		{
			const double W = 1. - Phase, Weight = FMath::Pow(W, L.BrakePower);
			Speed = V1 + D * Weight;
			Acceleration = -D * L.BrakePower * FMath::Pow(W, L.BrakePower - 1.) / BrakeTime;
			Distance += BrakeTime * (V1 * Phase + D * (1. - Weight * W) / (L.BrakePower + 1.));
		}
		else
		{
			if (!L.Brake.At(Phase, F))
				return std::numeric_limits<double>::quiet_NaN();
			Speed = Peak - D * F.CDF;
			Acceleration = -D * F.Density / BrakeTime;
			Distance += BrakeTime * (Peak * Phase - D * F.Integral);
		}
	}
	return X==0?S0:X==T?S1:UnclampedArc?S0+Distance:FMath::Clamp(S0+Distance,S0,S1);
}
bool FTimeLaw::Sample(Input::FRational At, bool Left, Models::FSample &Out) const
{
	if (Pieces.IsEmpty() || At < Window.Begin || At > Window.End)
		return false;
	const double Seconds = Since(Window.Begin, At);
	int32 I = Left ? Algo::LowerBoundBy(Pieces, Seconds, &FTimePiece::End)
	               : Algo::UpperBoundBy(Pieces, Seconds, &FTimePiece::End);
	const auto &P = Pieces[FMath::Min(I, Pieces.Num() - 1)];
	double V = 0, A = 0;
	const double S = P.At(Seconds, Left, *this, V, A);
	if (!FMath::IsFinite(S) || !FMath::IsFinite(V) || !FMath::IsFinite(A))
		return false;
	Out.Value = FVector4d(S, 0, 0, 0);
	Out.Velocity = FVector(V, 0, 0);
	Out.Acceleration = FVector(A, 0, 0);
	return true;
}
bool CompileTiming(const Models::FOperation &Op, FFrameRate Display, FTimeLaw &Out, AssetEdit::FIssue &Issue)
{
	using namespace Models;
	FTimeLaw L;
	L.Window = Op.Use.Range;
	FSchedule Schedule;
	if (!Op.Path || !ReadProfile(Op, Display, L, Schedule, Issue))
		return false;
	TOptional<FLimits> Limits;
	if (!MotionLimits(Op, Limits, Issue))
		return false;
	TOptional<FEnvelope> Envelope;
	if (Limits)
		Envelope.Emplace(*Op.Path, *Limits);
	auto Stop = [&](const auto &Point) { return Point.Stop || (Envelope && Envelope->Corners.Contains(Point.Arc)); };
	const auto &Points = Op.Path->Points;
	const int32 N = Op.Keys.Num();
	TArray<int32> KeyAt;
	KeyAt.Init(INDEX_NONE, Points.Num());
	TArray<double> Arcs;
	Arcs.Reserve(N);
	for (int32 I = 0; I < Points.Num(); ++I)
		if (!Points[I].Key.IsEmpty())
		{
			KeyAt[I] = Arcs.Add(Points[I].Arc);
		}
	if (Arcs.Num() != N || N < 2)
		return Error(Op, TEXT("animation_target_timing_conflict"), {TEXT("keys")},
		             TEXT("The validated path lost original keys."), Issue);
	L.KeySeconds.SetNumZeroed(N);
	L.LockedTimes.Reserve(N);
	for (const auto &K : Op.Keys)
		L.LockedTimes.Add(K.LockedTime);
	TArray<FSpeedBoundary> E;
	auto Add = [&](int32 Row, double T) {
		const auto &P = Points[Row];
		FSpeedBoundary B;
		B.Key = KeyAt[Row];
		B.Seconds = T;
		B.Arc = P.Arc;
		B.FixedSpeed = B.FixedAccel = Stop(P);
		if (!E.IsEmpty() && E.Last().Seconds == T && E.Last().Arc == P.Arc)
		{
			if (B.Key != INDEX_NONE)
				E.Last().Key = B.Key;
			E.Last().FixedSpeed |= Stop(P);
			E.Last().FixedAccel |= Stop(P);
		}
		else
			E.Add(B);
	};
	Add(0, 0.);
	int32 First = 0;
	for (int32 End = 1; End < Points.Num(); ++End)
	{
		const int32 K = KeyAt[End];
		if (K == INDEX_NONE || !Op.Keys[K].LockedTime)
			continue;
		const double Start = E.Last().Seconds, Finish = Since(L.Window.Begin, *Op.Keys[K].LockedTime);
		const double Arc0 = Points[First].Arc, D = Points[End].Arc - Arc0;
		for (int32 I = First + 1; I < End; ++I)
			if (Stop(Points[I]) && D > 0)
				Add(I, FMath::Lerp(Start, Finish, (Points[I].Arc - Arc0) / D));
		Add(End, Finish);
		First = End;
	}
	auto AtKey = [&](int32 Key) { return TArray<FString>{TEXT("keys"), LexToString(FMath::Max(0, Key)), TEXT("at")}; };
	for (int32 I = 0; I + 1 < E.Num(); ++I)
	{
		const double T = E[I + 1].Seconds - E[I].Seconds, D = E[I + 1].Arc - E[I].Arc;
		if (!(T > 0.) || D < 0.)
			return Error(Op, TEXT("animation_target_timing_conflict"), AtKey(E[I + 1].Key),
			             TEXT("Locked times must increase across the required stops."), Issue);
		if (D == 0.)
			E[I].FixedSpeed = E[I].FixedAccel = E[I + 1].FixedSpeed = E[I + 1].FixedAccel = true;
		if (Schedule.RequestedPeak && D > *Schedule.RequestedPeak * T + 1e-8)
			return Error(Op, TEXT("animation_target_peak_conflict"), {TEXT("timing"), TEXT("peak_speed")},
			             FString::Printf(TEXT("Keys %d to %d require %.9g %s in %.9g s. Peak %.9g permits %.9g."),
			                             E[I].Key, E[I + 1].Key, D, *Data::Unit(Op.Use), T, *Schedule.RequestedPeak,
			                             *Schedule.RequestedPeak * T),
			             Issue);
	}
	// Match adjacent secants across a cyclic boundary. A translating
	// two-key cycle then has constant speed without duplicate keys.
	const bool Wrap = Op.bPeriodic && !Op.ActualEntry && !Limits;
	auto Passage = [&](int32 Left, int32 Right, FSpeedBoundary& Point)
	{
		const double H0 = E[Left+1].Seconds - E[Left].Seconds;
		const double H1 = E[Right+1].Seconds - E[Right].Seconds;
		const double V0 = (E[Left+1].Arc - E[Left].Arc) / H0;
		const double V1 = (E[Right+1].Arc - E[Right].Arc) / H1;
		Point.Speed = FMath::Min(V0, V1);
		if (Wrap && V0 > 0. && V1 > 0.)
		{
			// A very short fast segment can dominate the weighted harmonic
			// mean. Bound an inferred passage before sharing it at the seam.
			// With zero edge accelerations, speeds in [0, 2 * secant] on
			// both ends make the quintic monotone (its slope is affine in
			// the two speeds and nonnegative at all four corners).
			const double PassageSpeed = (H0 + H1) / (H1 / V0 + H0 / V1);
			Point.Speed = FMath::Min(2. * Point.Speed, PassageSpeed);
		}
	};
	for (int32 I = 1; I + 1 < E.Num(); ++I)
		if (!E[I].FixedSpeed) Passage(I - 1, I, E[I]);
	if (Wrap && E.Num() >= 2 && !E[0].FixedSpeed && !E.Last().FixedSpeed)
	{
		Passage(E.Num() - 2, 0, E[0]);
		E.Last().Speed = E[0].Speed;
	}
	if (!Entry(Op, E, L, Issue))
		return false;
	if (Limits)
	{
		for (int J = 0; J + 1 < E.Num(); ++J)
		{
			auto Cap = *Limits;
			if (E.Num() > 2 && Schedule.RequestedPeak &&
			    (Cap[ELimit::Speed] == 0. || *Schedule.RequestedPeak < Cap[ELimit::Speed]))
				Cap.Values[int(ELimit::Speed)] = *Schedule.RequestedPeak;
			FLimitReport R;
			if (!RestDistance(E[J + 1].Seconds - E[J].Seconds, E[J + 1].Arc - E[J].Arc,
			                  E[J].FixedSpeed && E[J + 1].FixedSpeed && E[J].Speed == 0. && E[J + 1].Speed == 0., Cap,
			                  E.Num() == 2 ? Schedule.RequestedPeak : TOptional<double>(), R))
			{
				R.Begin += E[J].Seconds;
				R.End += E[J].Seconds;
				return LimitIssue(Op, R, TEXT("Necessary distance bound for this locked interval."), Issue);
			}
		}
	}
	int32 Bad = 0, Adjustments = 0;
	if (L.Beta)
	{
		FString Why;
		if (!FitBetaEdges(E, Schedule.Up, Schedule.Down, Schedule.Ia, Schedule.Ib, Schedule.RequestedPeak, Bad, Why))
			return Error(Op,
			             Schedule.RequestedPeak ? TEXT("animation_target_peak_conflict")
			                                    : TEXT("animation_target_timing_conflict"),
			             Schedule.RequestedPeak ? TArray<FString>{TEXT("timing"), TEXT("peak_speed")}
			                                    : AtKey(E[Bad + 1].Key),
			             FString::Printf(TEXT("Keys %d to %d (%s/s): %s"), E[Bad].Key, E[Bad + 1].Key,
			                             *Data::Unit(Op.Use), *Why),
			             Issue);
		SetPieces(E, L);
		for (auto &P : L.Pieces)
			BetaPiece(P, Schedule);
	}
	else if (!FitQuintic(E, L, Bad, Envelope ? &Adjustments : nullptr))
		return Error(Op, TEXT("animation_target_timing_conflict"),
		             Bad + 2 == E.Num() && Data::Child(Op.Intent, TEXT("handoff"))
		                 ? TArray<FString>{TEXT("handoff"), TEXT("velocity")}
		                 : AtKey(E[Bad + 1].Key),
		             FString::Printf(TEXT("Locked boundaries at keys %d and %d force reversal of quintic progress: "
		                                  "%.9g %s in %.9g s, boundary speeds %.9g and %.9g %s/s."),
		                             E[Bad].Key, E[Bad + 1].Key, E[Bad + 1].Arc - E[Bad].Arc, *Data::Unit(Op.Use),
		                             E[Bad + 1].Seconds - E[Bad].Seconds, E[Bad].Speed, E[Bad + 1].Speed,
		                             *Data::Unit(Op.Use)),
		             Issue);
	if (Envelope && !FitLimited(Op, Schedule, *Envelope, E, L, Adjustments, Issue))
		return false;
	L.Entry.Used = E[0].Speed;
	L.Entry.Difference = E[0].Speed - L.Entry.Requested;
	for (const auto &P : L.Pieces)
		L.Peak = FMath::Max(L.Peak, P.Peak);
	int32 Piece = 0;
	for (int32 K = 0; K < N; ++K)
	{
		if (Op.Keys[K].LockedTime)
		{
			L.KeySeconds[K] = Since(L.Window.Begin, *Op.Keys[K].LockedTime);
			continue;
		}
		const double S = Arcs[K];
		while (Piece + 1 < L.Pieces.Num() && S > L.Pieces[Piece].S1)
			++Piece;
		const auto &P = L.Pieces[Piece];
		double A = P.Begin, B = P.End;
		if (S == P.S0)
			B = A;
		else if (S == P.S1)
			A = B;
		for (int32 J = 0; J < 32 && B - A > 1e-6; ++J)
		{
			const double M = .5 * (A + B);
			double V = 0, Acc = 0;
			const double X = P.At(M, false, L, V, Acc);
			if (!FMath::IsFinite(X))
				return Error(Op, TEXT("animation_target_timing_conflict"), {TEXT("timing")},
				             TEXT("Timing evaluation did not converge."), Issue);
			if (X < S)
				A = M;
			else
				B = M;
		}
		L.KeySeconds[K] = .5 * (A + B);
	}
	Out = MoveTemp(L);
	return true;
}
TArray<Models::FValue> FTimeLaw::PassageFrames(const Models::FOperation& Op, FFrameRate Display) const
{
	TArray<Models::FValue> Frames;
	Frames.Reserve(KeySeconds.Num());
	for (int32 I = 0; I < KeySeconds.Num(); ++I)
	{
		if (Op.Keys[I].Id == TEXT("hold")) continue;
		const double At = Op.Keys[I].LockedTime ? Op.Keys[I].LockedTime->AsDouble() : Window.Begin.AsDouble() + KeySeconds[I];
		Frames.Add(MakeShared<FJsonValueNumber>(At * Display.AsDecimal()));
	}
	return Frames;
}
} // namespace UE::UAI::BoneAuthoring::Motion
