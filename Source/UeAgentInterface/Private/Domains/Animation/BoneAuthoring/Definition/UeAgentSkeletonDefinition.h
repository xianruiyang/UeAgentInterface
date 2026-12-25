#pragma once

#include "Engine/DataAsset.h"
#include "Templates/SharedPointer.h"
#include "UObject/SoftObjectPtr.h"
#include "UeAgentSkeletonDefinition.generated.h"

class USkeletalMesh;
class USkeleton;
class FJsonObject;

/** Editor authoring data. Bone identities and reference poses belong to the referenced skeleton. */
UCLASS(HideCategories=(DefinitionStorage), meta=(DisplayName="UAI Skeleton Definition"))
class UUeAgentSkeletonDefinition : public UDataAsset
{
	GENERATED_BODY()

public:
	virtual bool IsEditorOnly() const override { return true; }

	UPROPERTY(EditAnywhere, AssetRegistrySearchable, Category="DefinitionStorage")
	TSoftObjectPtr<USkeleton> Skeleton;

	UPROPERTY(EditAnywhere, AssetRegistrySearchable, Category="DefinitionStorage")
	TSoftObjectPtr<USkeletalMesh> TargetMesh;

	/** Only authored values. The default joint description is projected from the raw reference skeleton. */
	UPROPERTY(EditAnywhere, Category="DefinitionStorage")
	FString AuthoringOverrides;

	TSharedPtr<const FJsonObject> ReadOverrides() const;

private:
	mutable FString ParsedSource;
	mutable TSharedPtr<FJsonObject> ParsedOverrides;
};
