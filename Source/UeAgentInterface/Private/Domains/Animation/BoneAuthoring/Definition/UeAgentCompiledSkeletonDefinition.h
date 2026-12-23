#pragma once

#include "Domains/Animation/BoneAuthoring/Pose/UeAgentJointPose.h"

class FJsonObject;
class USkeleton;
class USkeletalMesh;
class UUeAgentSkeletonDefinition;
namespace UE::UAI::AssetEdit { struct FIssue; }

namespace UE::UAI::BoneAuthoring
{
namespace Dynamics { struct FDefinition; }
enum class EReferenceCoverage : uint8 { Skeleton, Mesh, FixedSkeletonFallback, MissingMeshBone };

struct FCompiledBone
{
	FJointFrame Frame;
	int32 Parent = INDEX_NONE;
	int32 SkeletonIndex = INDEX_NONE;
	int32 MeshIndex = INDEX_NONE;
	EReferenceCoverage ReferenceCoverage = EReferenceCoverage::Skeleton;
};

/** An immutable-by-convention snapshot in native parent order. Recompile for changed sources or binding. */
struct FCompiledSkeletonDefinition
{
	TArray<FCompiledBone> Bones;
	TMap<FName, int32> IndexByName;
	int32 DeclaredMeshLODCount = INDEX_NONE;
	TSharedPtr<const Dynamics::FDefinition> Physical;

	/** Empty selection compiles the full raw skeleton; otherwise compile only the selected bones and ancestors. */
	static bool Compile(const UUeAgentSkeletonDefinition& Definition, USkeletalMesh* BindingMesh,
		TConstArrayView<FName> Selection, FCompiledSkeletonDefinition& Out, AssetEdit::FIssue& Issue);
	static bool Compile(const USkeleton& Skeleton, const USkeletalMesh* DefinitionMesh, const USkeletalMesh* BindingMesh,
		const FJsonObject& Fields, TConstArrayView<FName> Selection, FCompiledSkeletonDefinition& Out, AssetEdit::FIssue& Issue);

	/** UE transform composition: local * parent = child in component space; component * ComponentToWorld = world. */
	bool BuildComponentPose(TConstArrayView<FTransform> Local, TArray<FTransform>& Component, FString& Error) const;
	static FTransform ToWorld(const FTransform& ComponentBone, const FTransform& ComponentToWorld)
	{
		return ComponentBone * ComponentToWorld;
	}
};
}
