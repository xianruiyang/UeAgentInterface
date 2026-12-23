#pragma once
#include "CoreMinimal.h"
class FJsonObject;
class UUeAgentSkeletonDefinition;
class USkeletalMesh;
class USkeleton;
class ULevelSequence;
namespace UE::UAI::AssetEdit
{
struct FTarget;
struct FIssue;
struct FDocumentEdit;
} // namespace UE::UAI::AssetEdit
namespace UE::UAI::BoneAuthoring::Source
{
void PreparedDefinition(const FString &Package, USkeleton *Skeleton, USkeletalMesh *Mesh,
                        const TSharedPtr<FJsonObject> &Fields);
UUeAgentSkeletonDefinition *SelectedDefinition(const FString &Path, AssetEdit::FIssue &Issue);
bool NeedsSelectedDefinition(ULevelSequence &Sequence, AssetEdit::FIssue &Issue);
bool PrepareOutputs(ULevelSequence &Sequence, const FJsonObject &Document,
                    TConstArrayView<AssetEdit::FDocumentEdit> Edits, AssetEdit::FIssue &Issue);
} // namespace UE::UAI::BoneAuthoring::Source
