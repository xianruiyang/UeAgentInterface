#pragma once
#include "CoreMinimal.h"
class FJsonObject;
namespace UE::UAI::BoneAuthoring::Source
{
struct FResponse
{
	double Seconds = 0., PeakRatio = 0.; // zero peak ratio selects critical settling
	bool operator==(const FResponse &) const = default;
	static bool Read(const FJsonObject &Object, FResponse &Out, FString &Field, FString &Why);
};
} // namespace UE::UAI::BoneAuthoring::Source
