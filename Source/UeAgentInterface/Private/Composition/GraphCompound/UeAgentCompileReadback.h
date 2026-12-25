#pragma once

#include "CoreMinimal.h"

class FJsonObject;

namespace UeAgentCompileReadback
{
	// HJSON providers defer observation until all writes have finished. Native
	// operations append the same fields directly after their final reload.
	UEAGENTINTERFACE_API TFunction<TSharedPtr<FJsonObject>()> AfterBatch(FString AssetPath);
	void Append(FJsonObject& Out, const FString& AssetPath);
}
