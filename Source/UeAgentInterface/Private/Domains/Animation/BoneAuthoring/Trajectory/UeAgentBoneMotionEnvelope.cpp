#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneMotionEnvelope.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneModelData.h"
#include "HAL/PlatformTime.h"
#include "Math/PolynomialRootSolver.h"
#include <limits>

namespace UE::UAI::BoneAuthoring::Motion
{
bool MotionLimits(const Models::FOperation &Op, TOptional<FLimits> &Out, AssetEdit::FIssue &Issue)
{
	const auto Timing = Models::Data::Child(Op.Intent, TEXT("timing"));
	if (!Timing || !Timing->HasField(TEXT("limits")))
		return true;
	const auto Obj = Models::Data::Child(Timing, TEXT("limits"));
	FString Field, Why;
	if (Obj && Out.Emplace().Read(*Obj, Field, Why))
	{
		double Peak = 0.;
		if (!Timing->TryGetNumberField(TEXT("peak_speed"), Peak) || (*Out)[ELimit::Speed] <= 0. ||
		    Peak <= (*Out)[ELimit::Speed])
			return true;
		Field = TEXT("speed_max");
		Why = TEXT("timing.peak_speed exceeds timing.limits.speed_max.");
	}
	auto Key = Op.Use.Source;
	Key.Append({TEXT("timing"), TEXT("limits")});
	if (!Field.IsEmpty())
		Key.Add(Field);
	Issue = {TEXT("animation_motion_limit_invalid"), Obj ? Why : TEXT("Motion limits require an object."),
	         MoveTemp(Key)};
	Issue.File = TEXT("animation.hjson");
	return false;
}
bool RestDistance(double T, double D, bool FixedRest, const FLimits &Limits, TOptional<double> Peak, FLimitReport &R)
{
	R = {};
	R.Limits = Limits;
	R.Begin = 0.;
	R.End = T;
	const double A = Limits[ELimit::Accel], B = Limits[ELimit::Brake], Max = Limits[ELimit::Speed];
	if (Peak && Max > 0. && *Peak > Max)
	{
		R.Status = ELimitStatus::Exceeded;
		R.Field = ELimit::Speed;
		R.Reason = TEXT("timing.peak_speed exceeds timing.limits.speed_max.");
		return false;
	}
	if (!FixedRest || A <= 0. || B <= 0.)
		return true;
	const double C = 1. / A + 1. / B, V = Peak ? *Peak : Max > 0. ? FMath::Min(Max, T / C) : T / C;
	const double Low = Peak ? .5 * C * V * V : 0., High = V * (T - .5 * C * V);
	const double Eps = 64. * std::numeric_limits<double>::epsilon() * FMath::Max(1., FMath::Max(D, FMath::Abs(High)));
	if ((Peak && C * V > T + 1.e-12 * FMath::Max(1., T)) || D < Low - Eps || D > High + Eps)
	{
		R.Status = ELimitStatus::Exceeded;
		R.Field = ELimit::Accel;
		R.Actual = D;
		R.Cap = High;
		R.Reason = FString::Printf(TEXT("Locked rest endpoints and timing.limits.accel_max/brake_max%s permit distance "
		                                "[%.12g, %.12g] in %.12g s; actual %.12g."),
		                           Peak ? TEXT(" with timing.peak_speed") : TEXT(""), Low, High, T, D);
		return false;
	}
	return true;
}
void ReportValue(FLimitReport &R, ELimit K, int Piece, double T, double Arc, double Value, bool Left)
{
	const double Cap = R.Limits[K];
	if (Cap <= 0.)
		return;
	if (!FMath::IsFinite(Value))
	{
		if (R.Status == ELimitStatus::Within)
		{
			R.Status = ELimitStatus::Unconfirmed;
			R.Field = K;
			R.Begin = R.End = T;
			R.Piece = Piece;
			R.Reason = TEXT("Non-finite derivative at the selected one-sided curve time.");
		}
		return;
	}
	R.Peaks[int(K)] = FMath::Max(R.Peaks[int(K)], Value);
	const double Tol = 1.e-10 * FMath::Max(1.e-9, FMath::Max(Value, Cap));
	if (Value > Cap + Tol && (R.Status != ELimitStatus::Exceeded || Value / Cap > R.Actual / R.Cap))
	{
		R.Status = ELimitStatus::Exceeded;
		R.Field = K;
		R.Piece = Piece;
		R.Begin = R.End = T;
		R.Arc = Arc;
		R.Actual = Value;
		R.Cap = Cap;
		R.Left = Left;
		R.Corner = false;
		R.Reason.Reset();
	}
}
bool LimitIssue(const Models::FOperation &Op, const FLimitReport &R, const FString &Explanation,
                AssetEdit::FIssue &Issue)
{
	auto Key = Op.Use.Source;
	Key.Append({TEXT("timing"), TEXT("limits"), LimitName(R.Field)});
	FString Why = R.Reason;
	if (Why.IsEmpty())
		Why = FString::Printf(TEXT("Selected relative target curve reached %.12g %s (limit %.12g) at arc %.12g."),
		                      R.Actual, *LimitUnit(Op.Use.Channel.ToString(), R.Field), R.Cap, R.Arc);
	Why += FString::Printf(TEXT(" Action-relative time [%.12g, %.12g] s, Sequence time [%.12g, %.12g] s. %s"), R.Begin,
	                       R.End, Op.Use.Range.Begin.AsDouble() + R.Begin, Op.Use.Range.Begin.AsDouble() + R.End,
	                       *Explanation);
	Issue = {R.Status == ELimitStatus::Unconfirmed ? TEXT("animation_motion_limit_unconfirmed")
	                                               : TEXT("animation_motion_limit_exceeded"),
	         MoveTemp(Why), MoveTemp(Key)};
	Issue.File = TEXT("animation.hjson");
	return false;
}
FLimitReport FEnvelope::Check(const FTimeLaw &Law, int Budget) const
{
	const double Start = FPlatformTime::Seconds();
	FLimitReport R;
	R.Limits = Limits;
	R.PrepareMs = PrepareMs;
	TArray<FTimingExtrema> Extrema;
	Extrema.SetNum(Law.Pieces.Num());
	for (int I = 0; I < Law.Pieces.Num(); ++I)
	{
		const auto &P = Law.Pieces[I];
		const double H = P.End - P.Begin;
		auto &Times = Extrema[I].SpeedTimes;
		auto Read = [&](double T, bool Left, bool Speed, bool Tangent) {
			double V = 0., A = 0.;
			const double S = P.At(T, Left, Law, V, A);
			if (!FMath::IsFinite(S))
			{
				ReportValue(R,
				            Limits[ELimit::Speed] > 0.    ? ELimit::Speed
				            : Limits[ELimit::Normal] > 0. ? ELimit::Normal
				            : Limits[ELimit::Accel] > 0.  ? ELimit::Accel
				                                          : ELimit::Brake,
				            I, T, 0., NAN, Left);
				return;
			}
			if (Speed)
			{
				Times.AddUnique(T);
				ReportValue(R, ELimit::Speed, I, T, S, V, Left);
			}
			if (Tangent)
			{
				ReportValue(R, ELimit::Accel, I, T, S, A, Left);
				ReportValue(R, ELimit::Brake, I, T, S, -A, Left);
			}
		};
		Read(P.Begin, false, true, true);
		Read(P.End, true, true, true);
		if (I)
		{
			const double Jump = P.V0 - Law.Pieces[I - 1].V1;
			const auto K = Jump > 0. ? ELimit::Accel : ELimit::Brake;
			if (Limits[K] > 0. && FMath::Abs(Jump) > 1.e-10 * FMath::Max(1., FMath::Max(P.V0, Law.Pieces[I - 1].V1)))
			{
				R.Status = ELimitStatus::Exceeded;
				R.Field = K;
				R.Piece = I;
				R.Begin = R.End = P.Begin;
				R.Arc = P.S0;
				R.Corner = true;
				R.Reason = TEXT("The supplied one-sided speeds jump at a shared source time; bounded tangential "
				                "acceleration requires continuity.");
				break;
			}
		}
		if (P.S1 == P.S0)
			continue;
		if (Law.Beta)
		{
			const double Rise = P.Begin + P.AccelTime, Fall = P.End - P.BrakeTime;
			Read(Rise, true, true, false);
			Read(Fall, true, true, false);
			if (Limits[ELimit::Accel] > 0.)
				Read(P.Begin + P.AccelTime * (Law.Accel.A - 1.) / (Law.Accel.A + Law.Accel.B - 2.), false, false, true);
			if (Limits[ELimit::Brake] > 0.)
				Read(Law.BrakePower > 0. ? Fall
				                         : Fall + P.BrakeTime * (Law.Brake.A - 1.) / (Law.Brake.A + Law.Brake.B - 2.),
				     false, false, true);
		}
		else
		{
			const auto &C = P.Coeff;
			if (Limits[ELimit::Speed] > 0. || Limits[ELimit::Normal] > 0.)
			{
				double A[] = {2 * C[2], 6 * C[3], 12 * C[4], 20 * C[5]};
				double Norm = 0.;
				for (double Term : A)
					Norm = FMath::Max(Norm, FMath::Abs(Term));
				if (Norm > 0.)
					for (double &Term : A)
						Term /= Norm;
				UE::Math::TPolynomialRootSolver<double, 3> Z(MakeArrayView(A), 0., 1., 1.e-14, 64, 1.e-14);
				for (double U : Z.Roots)
					if (U > 0. && U < 1.)
						Read(P.Begin + U * H, false, true, false);
			}
			if (Limits[ELimit::Accel] > 0. || Limits[ELimit::Brake] > 0.)
			{
				double J[] = {6 * C[3], 24 * C[4], 60 * C[5]};
				double Norm = 0.;
				for (double Term : J)
					Norm = FMath::Max(Norm, FMath::Abs(Term));
				if (Norm > 0.)
					for (double &Term : J)
						Term /= Norm;
				UE::Math::TPolynomialRootSolver<double, 2> Z(MakeArrayView(J), 0., 1., 1.e-14, 64, 1.e-14);
				for (double U : Z.Roots)
					if (U > 0. && U < 1.)
						Read(P.Begin + U * H, false, false, true);
			}
		}
	}
	if (Limits[ELimit::Normal] > 0. && !R.Corner)
		CheckCurvature(Law, Extrema, Budget, R);
	R.CheckMs = (FPlatformTime::Seconds() - Start) * 1000.;
	return R;
}
bool VerifyProviderLimits(const Models::FOperation &Op, Models::FCandidate &Candidate, AssetEdit::FIssue &Issue)
{
	if (Candidate.Timing)
	{
		Candidate.Envelope = Candidate.Timing->Envelope;
		return true;
	}
	TOptional<FLimits> Limits;
	if (!MotionLimits(Op, Limits, Issue))
		return false;
	if (!Limits)
		return true;
	FTimeLaw L;
	L.Window = Op.Use.Range;
	const bool Ease = Candidate.Interpolation == TEXT("quintic_ease");
	for (int I = 1; I < Candidate.Points.Num(); ++I)
	{
		const auto &A = Candidate.Points[I - 1];
		const auto &B = Candidate.Points[I];
		auto &P = L.Pieces.AddDefaulted_GetRef();
		auto Since = [&](Input::FRational T) {
			Input::FRational X;
			return L.Window.Begin.Numerator != MIN_int64 &&
			               T.Add({-L.Window.Begin.Numerator, L.Window.Begin.Denominator}, X)
			           ? X.AsDouble()
			           : T.AsDouble() - L.Window.Begin.AsDouble();
		};
		P.Begin = Since(A.Time);
		P.End = Since(B.Time);
		P.S0 = A.Value.X;
		P.S1 = B.Value.X;
		const double D = P.S1 - P.S0;
		if (Ease)
		{
			P.Coeff[3] = 10. * D;
			P.Coeff[4] = -15. * D;
			P.Coeff[5] = 6. * D;
		}
		else
		{
			P.Coeff[1] = D;
			P.V0 = P.V1 = D / (P.End - P.Begin);
		}
	}
	auto Measured = *Limits;
	double Peak = 0.;
	const auto Timing = Models::Data::Child(Op.Intent, TEXT("timing"));
	const bool HasPeak = Timing && Timing->TryGetNumberField(TEXT("peak_speed"), Peak);
	if (HasPeak && Measured[ELimit::Speed] == 0.)
		Measured.Values[int(ELimit::Speed)] = DBL_MAX;
	const FEnvelope Validator(*Op.Path, Measured);
	auto Report = MakeShared<FLimitReport>(Validator.Check(L));
	Report->Limits = *Limits;
	if (Report->Status != ELimitStatus::Within)
		return LimitIssue(Op, *Report, TEXT("The provider's declared interpolation and sample times are fixed."),
		                  Issue);
	if (HasPeak && !FMath::IsNearlyEqual(Report->Peaks[int(ELimit::Speed)], Peak, 1.e-8 * FMath::Max(1., Peak)))
	{
		auto Key = Op.Use.Source;
		Key.Append({TEXT("timing"), TEXT("peak_speed")});
		Issue = {TEXT("animation_target_peak_conflict"),
		         FString::Printf(TEXT("Provider peak %.12g differs from authored %.12g %s."),
		                         Report->Peaks[int(ELimit::Speed)], Peak,
		                         *LimitUnit(Op.Use.Channel.ToString(), ELimit::Speed)),
		         MoveTemp(Key)};
		Issue.File = TEXT("animation.hjson");
		return false;
	}
	Candidate.Envelope = MoveTemp(Report);
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Motion
