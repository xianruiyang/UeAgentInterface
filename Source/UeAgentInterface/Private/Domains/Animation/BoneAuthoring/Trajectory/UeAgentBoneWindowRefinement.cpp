#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneWindowRefinement.h"
namespace UE::UAI::BoneAuthoring::Trajectory
{
void FWindowMeasurement::ObserveRate(const TArray<FString>& Source, FStringView Side, FStringView Unit,
                                    double Speed, double ReferenceSpeed, bool Equality, TOptional<double> NativeDrive)
{
	if (!FMath::IsFinite(Speed) || !FMath::IsFinite(ReferenceSpeed) || ReferenceSpeed <= 0.)
	{
		++UnmeasuredRates;
		return;
	}
	const double Ratio = (Equality ? FMath::Abs(Speed) : FMath::Max(0., -Speed)) / ReferenceSpeed;
	if (!FMath::IsFinite(Ratio))
	{
		++UnmeasuredRates;
		return;
	}
	++MeasuredRates;
	if (Ratio <= RateRatio)
		return;
	RateRatio = Ratio;
	if (Ratio > 1. + 1e-6)
	{
		auto& Warning = RateWarning.Emplace(FWindowRateObservation{Source, FString(Unit), Speed, ReferenceSpeed, NativeDrive});
		if (!Side.IsEmpty())
			Warning.Source.Emplace(Side);
	}
}
} // namespace UE::UAI::BoneAuthoring::Trajectory
