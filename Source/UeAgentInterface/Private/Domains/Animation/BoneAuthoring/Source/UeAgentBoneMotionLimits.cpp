#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneMotionLimits.h"
namespace UE::UAI::BoneAuthoring::Motion
{
const TCHAR *LimitName(ELimit Field)
{
	static const TCHAR *Names[] = {TEXT("speed_max"), TEXT("accel_max"), TEXT("brake_max"), TEXT("normal_accel_max")};
	return Names[int(Field)];
}
FString LimitUnit(const FString &Channel, ELimit Field)
{
	const FString Base = Channel == TEXT("orientation") ? TEXT("deg")
	                     : Channel == TEXT("scale")     ? TEXT("log multiplier")
	                                                    : TEXT("cm");
	return Base + (Field == ELimit::Speed ? TEXT("/s") : TEXT("/s^2"));
}
bool FLimits::Read(const FJsonObject &Fields, FString &Bad, FString &Why)
{
	*this = {};
	if (Fields.Values.IsEmpty())
	{
		Why = TEXT("Provide at least one positive finite motion limit.");
		return false;
	}
	for (const auto &KV : Fields.Values)
	{
		int K = 0;
		while (K < int(ELimit::Count) && KV.Key != LimitName(ELimit(K)))
			++K;
		if (K == int(ELimit::Count))
		{
			Bad = KV.Key;
			Why = TEXT("Unknown target motion limit.");
			return false;
		}
		if (!KV.Value || KV.Value->Type != EJson::Number || !KV.Value->TryGetNumber(Values[K]) ||
		    !FMath::IsFinite(Values[K]) || Values[K] <= 0.)
		{
			Bad = KV.Key;
			Why = TEXT("Supply a strictly positive finite number in channel units.");
			return false;
		}
	}
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Motion
