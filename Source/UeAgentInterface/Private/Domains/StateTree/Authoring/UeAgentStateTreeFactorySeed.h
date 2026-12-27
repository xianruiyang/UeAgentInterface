#pragma once

#include "CoreMinimal.h"
namespace UE::UAI::Contract { struct FDiagnostic; }
class FJsonObject;
class UPackage;
namespace UeAgentStateTreeAuthoring
{
	TArray<FString> LoadedSchemaChoices();
	UObject* CreateConfiguredSeed(UPackage&, const FJsonObject&, FName, EObjectFlags, UE::UAI::Contract::FDiagnostic&);
}
