#pragma once

#include "CoreMinimal.h"

class FJsonObject;
class UWorld;
class UActorComponent;
namespace UE::UAI::Contract { struct FDiagnostic; }

namespace UE::UAI::DomainAdapters::ModelingGeometry::Solid
{
	bool IsAction(const FString& Action);
	TSharedPtr<FJsonObject> DescribeComponent(UActorComponent& Component);
	bool ApplyRecipe(UActorComponent& Component,const TSharedPtr<const FJsonObject>& Recipe,bool bCheck,Contract::FDiagnostic& Error);
	bool Execute(UWorld& World, const FString& Action, const TSharedPtr<FJsonObject>& Params,
		TSharedPtr<FJsonObject>& Observation, Contract::FDiagnostic& Error);
}
