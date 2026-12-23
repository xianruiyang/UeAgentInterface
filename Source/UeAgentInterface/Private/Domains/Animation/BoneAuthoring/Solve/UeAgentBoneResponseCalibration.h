#pragma once
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneResponse.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"

namespace UE::UAI::BoneAuthoring::Solve::Follow
{
enum class EResponseStatus : uint8
{
	Calibrated,
	BaseDamping,
	Phase,
	Unrepresentable,
	Inactive,
	Unmeasured
};
struct FResponseRates
{
	double LinearK = 0., LinearD = 0., DiscreteK = 0., DiscreteD = 0.;
	EResponseStatus Status = EResponseStatus::Calibrated;
};
struct FResponseKey
{
	Source::FResponse Spec;
	double Stiffness = 0., Step = 0.;
	bool operator==(const FResponseKey &) const = default;
	friend uint32 GetTypeHash(const FResponseKey &X)
	{
		return HashCombine(HashCombine(::GetTypeHash(X.Spec.Seconds), ::GetTypeHash(X.Spec.PeakRatio)),
		                   HashCombine(::GetTypeHash(X.Stiffness), ::GetTypeHash(X.Step)));
	}
};
struct FResponseCache
{
	TMap<FResponseKey, FResponseRates> Entries;
	int Builds = 0, Hits = 0, Bisections = 0;
	double BuildMs=0.;
	const FResponseRates &Resolve(const FResponseKey &Key);
};
struct FResponseSetting
{
	FResponseKey Key;
	FResponseRates Rates;
	FName Segment;
	Input::FTimeWindow Window;
};
struct FResponseAxis
{
	FResponseSetting Setting;
	double Mass = 0., BaseDamping = 0., K = 0., AddedDamping = 0.;
	double PoleRealA = 0., PoleRealB = 0., PoleImag = 0.; // dominant / second implicit pole, or conjugate pair
	EResponseStatus Status = EResponseStatus::Inactive;
};
FResponseAxis FitResponseAxis(const FResponseSetting &Setting, double Mass, double BaseDamping);
} // namespace UE::UAI::BoneAuthoring::Solve::Follow
