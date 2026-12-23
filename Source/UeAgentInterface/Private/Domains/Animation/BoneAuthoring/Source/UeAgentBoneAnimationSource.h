#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "UeAgentAssetEdit.h"

class ULevelSequence;
class UWorld;
class USkeletalMesh;
class USkeleton;
class USkeletalMeshComponent;
class UUeAgentSkeletonDefinition;
struct FMovieSceneBinding;

namespace UE::UAI::BoneAuthoring::Source
{
struct FBinding
{
	FString Alias;
	FGuid Id;
	UObject* Object = nullptr;
	USkeletalMeshComponent* Component = nullptr;
	USkeletalMesh* Mesh = nullptr;
	bool bResolved = false;
};
UObject* ResolveBoundObject(ULevelSequence& Sequence, FGuid Id, UWorld& World, TSet<FGuid>& Seen,
                            bool bAllowTemplate = true);

/** Assign readable aliases from native identities, then resolve only requested aliases to objects. */
struct FBindings
{
	explicit FBindings(ULevelSequence& InSequence);
	ULevelSequence& Sequence;
	TArray<FBinding> Entries;
	TMap<FString, int32> ByAlias;
	FBinding* Find(const FString& Alias);
	void Resolve(FBinding& Binding);
	void CollectTrackBindings(const FBinding& Bound, TArray<FGuid>& Out);
};
USkeletalMeshComponent* BoundMeshComponent(UObject* Object);

using FObject = TSharedPtr<FJsonObject>;
using FValue = TSharedPtr<FJsonValue>;
using FPath = TArray<FString>;
inline constexpr bool DefaultAutoAvoidance = false;
bool ReadAutoAvoidance(const FValue& Field, bool& Enabled);
bool ReadAutoContactGap(const FValue& Field, TOptional<double>& GapCm);
bool Validate(ULevelSequence& Sequence, const FJsonObject& Document, AssetEdit::FIssue& Issue);
bool Query(ULevelSequence& Sequence, const FJsonObject& Request, const FPath& Key, const FJsonObject* Draft, FObject& Out,
           AssetEdit::FIssue& Issue);
bool Seed(ULevelSequence& Sequence, const FPath& Key, const FObject& Document);
bool SampleAt(ULevelSequence& Sequence,FBindings& Bindings,const FJsonObject& Request,const FPath& Key,
	const FObject& Role,const FObject& Events,bool bDraft,const FObject& Rule,AssetEdit::FIssue& Issue);
void CaptureIds(ULevelSequence& Sequence, FJsonObject& Workspace);
bool CheckOpenedBindings(TConstArrayView<AssetEdit::FDocumentEdit> Edits, const FJsonObject& Document,
                         const FObject& Current, AssetEdit::FIssue& Issue);
void StoreIds(ULevelSequence& Sequence, const FJsonObject& Document, TMap<FString, FGuid>& Ids);
} // namespace UE::UAI::BoneAuthoring::Source
