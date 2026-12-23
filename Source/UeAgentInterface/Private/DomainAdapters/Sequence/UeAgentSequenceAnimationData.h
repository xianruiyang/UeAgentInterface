#pragma once

#include "Engine/AssetUserData.h"
#include "Channels/MovieSceneFloatChannel.h"
#include "UeAgentSequenceAnimationData.generated.h"

class FJsonObject;

USTRUCT()
struct FUeAgentMotionAxisPatch
{
	GENERATED_BODY()
	UPROPERTY() FString Target;
	UPROPERTY() FName Section;
	UPROPERTY() FName Control;
	UPROPERTY() FString Component;
	UPROPERTY() int32 Axis = 0;
	UPROPERTY() FFrameNumber First;
	UPROPERTY() FFrameNumber Last;
	/** Inputs of an independently reproducible control-local action window. Empty when native evaluation is required. */
	UPROPERTY() FString LocalSolveKey;
	UPROPERTY() TArray<FFrameNumber> OriginalTimes;
	UPROPERTY() TArray<FMovieSceneFloatValue> OriginalValues;
	UPROPERTY() TArray<FFrameNumber> WrittenTimes;
	UPROPERTY() TArray<FMovieSceneFloatValue> WrittenValues;
};

// Entry before an earlier physical projection. Only used when the same
// binding and tick still contain that projection, not an artist's edit.
USTRUCT()
struct FUeAgentObjectEntry
{
	GENERATED_BODY()
	UPROPERTY() FFrameNumber Tick;
	UPROPERTY() FFrameRate Rate;
	UPROPERTY() FTransform Before;
	UPROPERTY() FTransform Written;
};

/** Editor authoring source. Runtime playback uses the cooked MovieScene channels. */
UCLASS()
class UUeAgentSequenceAnimationData final : public UAssetUserData
{
	GENERATED_BODY()
public:
	virtual bool IsEditorOnly() const override { return true; }

	UPROPERTY()
	FString SourceJson;
	/** Read-only projection for repeated positioned queries; refreshed after native undo, load or write. */
	mutable FString CachedSourceJson;
	mutable TSharedPtr<FJsonObject> CachedSource;

	/** Stable native binding/track identities for authored target aliases. */
	UPROPERTY()
	TMap<FString, FString> TargetIds;

	/** Native binding identities used by direct bone authoring and its references. */
	UPROPERTY() TMap<FString, FGuid> BoneBindingIds;
	UPROPERTY() TMap<FGuid,FUeAgentObjectEntry> PhysicalEntries;

	UPROPERTY() TArray<FUeAgentMotionAxisPatch> Generated;
	UPROPERTY() TMap<FString, FString> ModelVersions;
	/** Latest measured local solve for each authored follow span. */
	UPROPERTY() TMap<FString, FString> FollowObservations;
};
