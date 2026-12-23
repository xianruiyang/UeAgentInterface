#pragma once
#include "CoreMinimal.h"
class AActor;
class FJsonObject;
class UWorld;
namespace UE::UAI::Contract { struct FDiagnostic; }

namespace UE::UAI::DomainAdapters::WorldSpatial
{
	void RegisterLevelDraftProvider();
	void UnregisterLevelDraftProvider();
	void PublishActorImpact(AActor& Actor,const TCHAR* Kind,const TSharedPtr<FJsonObject>& Observation);
	bool CheckModelingPlacement(AActor& Actor,const FJsonObject& Parameters,Contract::FDiagnostic& Error);
	bool InspectLevelDraft(UWorld& World,const FString& Directory,TSharedPtr<FJsonObject>& Bundle,Contract::FDiagnostic& Error);
}
