#pragma once

#include "CoreMinimal.h"

class FJsonObject;
class USkeleton;
class USkeletalMesh;
namespace UE::UAI::AssetEdit { struct FIssue; }

namespace UE::UAI::BoneAuthoring
{
TSharedPtr<FJsonObject> SelectDraftJointFields(const USkeleton& Skeleton, FName Name, const FJsonObject& Overrides, const FJsonObject& Draft);
bool DescribePhysicalFields(USkeleton& Skeleton,USkeletalMesh* Mesh,const FJsonObject& Saved,
	const FJsonObject* Draft,const TArray<FString>& Key,const FString& Want,const FString& Text,
	const FString& Root,const FString& File,TSharedPtr<FJsonObject>& Out,AssetEdit::FIssue& Issue);
/** Read a joint and its ancestors, or the complete native frame table at the bones collection. */
bool DescribeJointField(USkeleton& Skeleton, USkeletalMesh* Mesh, const FJsonObject& Fields,
	const FJsonObject& Request, const TArray<FString>& Key, FJsonObject& Rule, AssetEdit::FIssue& Issue,
	const FJsonObject* CollectionDraft = nullptr);
}
