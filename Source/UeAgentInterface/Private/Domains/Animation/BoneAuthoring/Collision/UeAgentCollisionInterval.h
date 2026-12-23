#pragma once
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
namespace UE::UAI::BoneAuthoring::Collision
{
// Bounds for the actual native SRT curve over one uninterrupted interval, in world cm and seconds.
struct FMotionBound
{
	double TranslationRadius = 0., LinearSpeed = 0., AngularSpeed = 0., MaxScale = 1., ScaleSpeed = 0.;
	FString Source;
	bool Valid() const;
	double PointSpeed(double Radius) const
	{
		return LinearSpeed + (AngularSpeed * MaxScale + ScaleSpeed) * Radius;
	}
	static TOptional<FMotionBound> Compose(const FMotionBound &Parent, const FMotionBound &Local);
	static TOptional<FMotionBound> Hermite(const FTransform &Start, const FTransform &End, const FVector &Linear0,
	                                       const FVector &Linear1, const FVector &Angular0, const FVector &Angular1,
	                                       const FVector &LogScaleRate0, const FVector &LogScaleRate1, double Seconds,
	                                       FString Source);
};
struct FSpeed
{
	TOptional<double> CmS;
	FString Source;
};
FSpeed SkinSpeed(const FRegion &R, const TMap<FName, FMotionBound> &WorldBones);
struct FPairSpeed
{
	FSpeed A, B;
};
enum class EInterval : uint8
{
	Excluded,
	Observed,
	Unconfirmed
};
struct FIntervalResult
{
	Input::FTimeWindow Range;
	EInterval Status = EInterval::Unconfirmed;
	TOptional<double> DistanceFloor;
	FString Source;
};
struct FContinuousResult
{
	TArray<FIntervalResult> Intervals;
	TArray<FPairSample> Hits;
	int Samples = 0, Reuses = 0, Midpoints = 0;
	bool AllExcluded() const;
};
using FSampleAt = TFunctionRef<bool(FRational, bool, FPairSample &, FString &)>;
using FSpeedOver = TFunctionRef<FPairSpeed(Input::FTimeWindow)>;
bool Continuous(Input::FTimeWindow Range, TConstArrayView<FRational> Switches, double RequiredCm, int MidpointBudget,
                FSampleAt Sample, FSpeedOver Speeds, FContinuousResult &Out, FString &Why);
} // namespace UE::UAI::BoneAuthoring::Collision
