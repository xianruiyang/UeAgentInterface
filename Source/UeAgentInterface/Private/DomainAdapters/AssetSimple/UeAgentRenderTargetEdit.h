#pragma once
#include "CoreMinimal.h"

namespace UE::UAI::RenderTargetEdit
{
	/** Keep normal chain notifications, including the resource and capture update. */
	void Notify(UObject& Owner,TFunctionRef<void()> Dispatch);
	void Inspect(UObject& Owner,FJsonObject& Rule);
}
