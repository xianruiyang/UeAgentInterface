#pragma once

#include "CoreMinimal.h"
namespace UE::UAI::Contract { struct FDiagnostic; }
class FJsonObject;
class UPackage;
namespace UeAgentReflectionAuthoring
{
	UObject* CreatePhysicsSeed(UPackage& Package,const FJsonObject& Inputs,FName Name,EObjectFlags Flags,UE::UAI::Contract::FDiagnostic& Error);
}
