#pragma once
#include "CoreMinimal.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Motion
{
enum class ELimit : uint8
{
	Speed,
	Accel,
	Brake,
	Normal,
	Count
};
const TCHAR *LimitName(ELimit Field);
FString LimitUnit(const FString &Channel, ELimit Field);
struct FLimits
{
	double Values[int(ELimit::Count)]{};
	double operator[](ELimit Field) const
	{
		return Values[int(Field)];
	}
	// Called only for an explicitly supplied limits object. Zero denotes an omitted field.
	bool Read(const FJsonObject &Fields, FString &Bad, FString &Why);
};
} // namespace UE::UAI::BoneAuthoring::Motion
