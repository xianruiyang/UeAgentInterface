#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionInterval.h"
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentMotionMath.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneWindowCurve.h"
#include <cmath>
namespace UE::UAI::BoneAuthoring::Collision
{
namespace
{
double Up(double X)
{
	return X == 0. ? 0. : std::nextafter(X, std::numeric_limits<double>::infinity());
}
double Down(double X)
{
	return std::nextafter(X, -std::numeric_limits<double>::infinity());
}
double CubicSpeed(FVector A, FVector B, FVector VA, FVector VB, double H)
{
	// The quadratic Bernstein derivative lies in the convex hull of its three controls.
	return Up(FMath::Max3(VA.Size(), VB.Size(), (3. * (B - A) / H - VA - VB).Size()));
}
bool Known(const FSpeed &S)
{
	return !S.Source.IsEmpty() && S.CmS && FMath::IsFinite(*S.CmS) && *S.CmS >= 0.;
}
} // namespace
bool FMotionBound::Valid() const
{
	if (Source.IsEmpty())
		return false;
	for (double X : {TranslationRadius, LinearSpeed, AngularSpeed, MaxScale, ScaleSpeed})
		if (X < 0. || !FMath::IsFinite(X))
			return false;
	return true;
}
TOptional<FMotionBound> FMotionBound::Compose(const FMotionBound &P, const FMotionBound &L)
{
	if (!P.Valid() || !L.Valid())
		return {};
	FMotionBound B;
	B.Source = P.Source + TEXT(" / ") + L.Source;
	B.TranslationRadius = Up(P.TranslationRadius + P.MaxScale * L.TranslationRadius);
	B.LinearSpeed = Up(P.PointSpeed(L.TranslationRadius) + P.MaxScale * L.LinearSpeed);
	B.AngularSpeed = Up(P.AngularSpeed + L.AngularSpeed);
	B.MaxScale = Up(P.MaxScale * L.MaxScale);
	B.ScaleSpeed = Up(P.ScaleSpeed * L.MaxScale + P.MaxScale * L.ScaleSpeed);
	return B.Valid() ? TOptional<FMotionBound>(B) : TOptional<FMotionBound>();
}
TOptional<FMotionBound> FMotionBound::Hermite(const FTransform &A, const FTransform &B, const FVector &V0,
                                              const FVector &V1, const FVector &W0, const FVector &W1,
                                              const FVector &D0, const FVector &D1, double H, FString Source)
{
	if (!(H > 0.) || !FMath::IsFinite(H) || A.ContainsNaN() || B.ContainsNaN() || A.GetScale3D().GetMin() <= 0. ||
	    B.GetScale3D().GetMin() <= 0.)
		return {};
	FMotionBound R;
	R.Source = MoveTemp(Source);
	const auto X = A.GetTranslation(), Y = B.GetTranslation();
	R.LinearSpeed = CubicSpeed(X, Y, V0, V1, H);
	R.TranslationRadius =
	    Up(FMath::Max(FMath::Max(X.Size(), Y.Size()), FMath::Max((X + H * V0 / 3.).Size(), (Y - H * V1 / 3.).Size())));
	auto Q = B.GetRotation() * A.GetRotation().Inverse();
	Q.EnforceShortestArcWith(FQuat::Identity);
	const auto Phi = Q.ToRotationVector();
	const auto DW = Motion::Math::RotationDerivative(Phi, W1, true);
	R.AngularSpeed = CubicSpeed(FVector::ZeroVector, Phi, W0, DW, H);
	FVector L0, L1;
	double Max = 0.;
	for (int K = 0; K < 3; ++K)
	{
		L0[K] = FMath::Loge(A.GetScale3D()[K]);
		L1[K] = FMath::Loge(B.GetScale3D()[K]);
		Max = FMath::Max(
		    Max, FMath::Max(FMath::Max(L0[K], L1[K]), FMath::Max(L0[K] + H * D0[K] / 3., L1[K] - H * D1[K] / 3.)));
	}
	R.MaxScale = Up(FMath::Exp(Max));
	R.ScaleSpeed = Up(R.MaxScale * CubicSpeed(L0, L1, D0, D1, H));
	return R.Valid() ? TOptional<FMotionBound>(R) : TOptional<FMotionBound>();
}
FSpeed SkinSpeed(const FRegion &R, const TMap<FName, FMotionBound> &Bounds)
{
	double V = 0.;
	FSpeed S;
	S.Source = R.Id.Asset + TEXT(".") + R.Id.Region.ToString();
	for (const auto &It : R.RadiusByBone)
	{
		const auto *B = Bounds.Find(It.Key);
		if (!B || !B->Valid())
		{
			S.Source += TEXT(": missing world deformation speed bound for ") + It.Key.ToString();
			return S;
		}
		V = FMath::Max(V, B->PointSpeed(It.Value));
	}
	if (R.RadiusByBone.IsEmpty())
	{
		S.Source += TEXT(": no weighted vertices.");
		return S;
	}
	S.CmS = Up(V);
	return S;
}
bool FContinuousResult::AllExcluded() const
{
	return !Intervals.IsEmpty() &&
	       !Intervals.ContainsByPredicate([](const auto &X) { return X.Status != EInterval::Excluded; });
}
bool Continuous(Input::FTimeWindow Range, TConstArrayView<FRational> Switches, double Clear, int Budget, FSampleAt At,
                FSpeedOver Speeds, FContinuousResult &Out, FString &Why)
{
	if (!(Range.Begin < Range.End) || !FMath::IsFinite(Clear) || Clear < 0. || Budget < 0)
	{
		Why = TEXT("Invalid collision interval, clearance or budget.");
		return false;
	}
	Out = {};
	TArray<FRational> Edges{Range.Begin, Range.End};
	TSet<FRational> Both;
	for (auto T : Switches)
		if (Range.Begin < T && T < Range.End)
		{
			Edges.AddUnique(T);
			Both.Add(T);
		}
	Edges.Sort();
	struct FRead
	{
		bool Hit = false, Outside = false, Covered = false;
		FBox Bounds[2];
		TOptional<double> Lower;
		FString Cause;
	};
	TMap<TPair<FRational, bool>, FRead> Cache;
	auto Read = [&](FRational T, bool Left, FRead &R) {
		const bool Side = Left && (Both.Contains(T) || T == Range.End);
		TPair<FRational, bool> K(T, Side);
		if (const auto *E = Cache.Find(K))
		{
			R = *E;
			++Out.Reuses;
			return true;
		}
		FPairSample S;
		if (!At(T, Side, S, Why))
			return false;
		++Out.Samples;
		R.Hit = S.Hit() || (Clear > 0. && S.Witnesses.ContainsByPredicate([&](const FWitness &W) {
			        return !W.Allowed && W.Kind == EFeature::Nearest &&
			               FVector::Distance(W.Point[0].World, W.Point[1].World) + S.ErrorCm < Clear;
		        }));
		R.Outside = S.OutsideKnown;
		R.Covered = S.Complete;
		R.Lower = S.DistanceLower;
		R.Cause = S.Coverage;
		R.Bounds[0] = S.Bounds[0];
		R.Bounds[1] = S.Bounds[1];
		if (R.Hit)
			Out.Hits.Add(MoveTemp(S));
		Cache.Add(K, R);
		return true;
	};
	TArray<Input::FTimeWindow> Stack;
	for (int I = Edges.Num() - 1; I > 0; --I)
		Stack.Add({Edges[I - 1], Edges[I]});
	while (!Stack.IsEmpty())
	{
		const auto W = Stack.Pop(EAllowShrinking::No);
		FRational Duration;
		const bool ExactDuration =
		    W.Begin.Numerator != MIN_int64 && W.End.Add({-W.Begin.Numerator, W.Begin.Denominator}, Duration);
		const double H = ExactDuration ? Up(Duration.AsDouble()) : 0.;
		FRead A, B;
		if (!Read(W.Begin, false, A) || !Read(W.End, true, B))
			return false;
		const auto V = Speeds(W);
		FIntervalResult I;
		I.Range = W;
		I.Source = V.A.Source + TEXT(" / ") + V.B.Source;
		const bool Bounded = ExactDuration && Known(V.A) && Known(V.B);
		if (Bounded && A.Covered && B.Covered && A.Outside && !A.Hit && !B.Hit)
		{
			if (A.Lower && B.Lower)
				I.DistanceFloor = Down(FMath::Min(*A.Lower, *B.Lower) - Up(Up(*V.A.CmS + *V.B.CmS) * H * .5));
			FBox Sweep[2] = {FBox(ForceInit), FBox(ForceInit)};
			for (int Side = 0; Side < 2; ++Side)
				if (A.Bounds[Side].IsValid && B.Bounds[Side].IsValid)
				{
					const double D = Up((Side ? *V.B.CmS : *V.A.CmS) * H);
					Sweep[Side] = A.Bounds[Side].ExpandBy(D).Overlap(B.Bounds[Side].ExpandBy(D));
				}
			if (Sweep[0].IsValid && Sweep[1].IsValid)
			{
				const double D = Down((Sweep[0].Min - Sweep[1].Max)
				                          .ComponentMax(Sweep[1].Min - Sweep[0].Max)
				                          .ComponentMax(FVector::ZeroVector)
				                          .Size());
				I.DistanceFloor = FMath::Max(I.DistanceFloor.Get(0.), D);
			}
			if (I.DistanceFloor && *I.DistanceFloor > Clear)
			{
				I.Status = EInterval::Excluded;
				Out.Intervals.Add(MoveTemp(I));
				continue;
			}
		}
		FRational M;
		FRead Center;
		if (!A.Hit && !B.Hit && Budget > 0 && Trajectory::Midpoint(W.Begin, W.End, M))
		{
			--Budget;
			++Out.Midpoints;
			if (!Read(M, false, Center))
				return false;
			if (!Center.Hit && Bounded && A.Covered && B.Covered && Center.Covered)
			{
				Stack.Add({M, W.End});
				Stack.Add({W.Begin, M});
				continue;
			}
		}
		if (A.Hit || B.Hit || Center.Hit)
			I.Status = EInterval::Observed;
		else if (!Bounded)
			I.Source += TEXT(": continuous clearance unconfirmed without both point-speed bounds.");
		else if (!A.Covered || !B.Covered || !Center.Cause.IsEmpty())
			I.Source += TEXT(": ") + A.Cause + TEXT(" ") + B.Cause + TEXT(" ") + Center.Cause;
		else
			I.Source += TEXT(": unresolved between the measured samples within the subdivision budget.");
		Out.Intervals.Add(MoveTemp(I));
	}
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Collision
