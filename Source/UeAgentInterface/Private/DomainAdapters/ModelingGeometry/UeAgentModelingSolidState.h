#pragma once

#include "Components/ActorComponent.h"
#include "UeAgentModelingSolidState.generated.h"

class UDynamicMesh;

// Authoring only. The ordinary DynamicMeshComponent is the single rendered/physical result.
UCLASS(NotBlueprintable)
class UUeAgentModelingSolidState final : public UActorComponent
{
	GENERATED_BODY()
public:
	virtual bool IsEditorOnly() const override { return true; }
	UPROPERTY() FString RecipeJson;
	UPROPERTY() FString FactsJson;
	UPROPERTY() int32 Revision = 0;
	// Mesh operands are private geometry, never registered scene components.
	UPROPERTY(Instanced) TMap<FString, TObjectPtr<UDynamicMesh>> SourceMeshes;
};
