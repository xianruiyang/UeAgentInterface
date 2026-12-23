#pragma once

#include "CoreMinimal.h"
#include "Core/Contract/UeAgentDiagnostic.h"

class FJsonObject;

namespace UE::UAI::AnimationSurface
{
    bool Analyze(const FJsonObject& Params, TFunctionRef<bool()> Cancelled,
        FJsonObject& Result, Contract::FDiagnostic& Error);
}
