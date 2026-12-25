#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneResponse.h"
#include "UeAgentJsonFields.h"
#include "Dom/JsonObject.h"
namespace UE::UAI::BoneAuthoring::Source
{
bool FResponse::Read(const FJsonObject &O, FResponse &Out, FString &Field, FString &Why)
{
	Out = {};
	const bool Settle = O.HasField(TEXT("settle_seconds"));
	for (const auto &It : O.Values)
	{
		if (It.Key == TEXT("settle_seconds") ||
		    (!Settle && (It.Key == TEXT("period_seconds") || It.Key == TEXT("peak_ratio"))))
			continue;
		Field = UaiJson::Name(It.Key);
		Why = TEXT("Use settle_seconds alone, or period_seconds together with peak_ratio.");
		return false;
	}
	auto Number = [&](const TCHAR *Name, double &X) {
		const auto *V = UaiJson::Find(O.Values, Name);
		return V && (*V)->Type == EJson::Number && (*V)->TryGetNumber(X) && FMath::IsFinite(X);
	};
	Field = Settle ? TEXT("settle_seconds") : TEXT("period_seconds");
	if (!Number(*Field, Out.Seconds) || Out.Seconds <= 0.)
	{
		Why = TEXT("Response time must be a positive finite number of seconds.");
		return false;
	}
	if (!Settle)
	{
		Field = TEXT("peak_ratio");
		if (!Number(*Field, Out.PeakRatio) || Out.PeakRatio <= 0. || Out.PeakRatio >= 1.)
		{
			Why = TEXT("Successive same-direction peak ratio must be strictly between zero and one.");
			return false;
		}
	}
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Source
