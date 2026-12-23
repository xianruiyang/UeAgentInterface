#pragma once

#include "CoreMinimal.h"
namespace UE::UAI::BoneAuthoring
{
struct FCompiledSkeletonDefinition;
namespace Collision { struct FMeshLOD; }
namespace Dynamics { struct FMemberSet; }

namespace Relations
{
// All directions are in the bound mesh's reference component frame.
// The names come only from the selected definition. A strand may have any number of links.
struct FStrand
{
	FString Id;
	TArray<int32> Bones;
	int32 Base = 0;
	int32 TipVertex = INDEX_NONE;
	FVector Tip = FVector::ZeroVector;
	double Station = 0., Reach = 0., HalfWidth = 0., HalfDepth = 0.;
	bool Offset = false;
};
struct FMaterialPart
{
	TArray<int32> Faces;
	TArray<int32> Vertices;
	double Area = 0.;
};
struct FBundle
{
	int32 Root = INDEX_NONE;
	FVector Forward = FVector::ZeroVector, Across = FVector::ZeroVector, Inward = FVector::ZeroVector;
	TArray<FStrand> Strands;
	TMap<int32,FMaterialPart> Parts;
	double Span = 0., Length = 0.;
	bool Ordered = false;
	// No UObject access. Query and worker use identical parent, section and skin identities.
	bool Build(const FCompiledSkeletonDefinition& Definition, const Dynamics::FMemberSet& Set,
		TConstArrayView<FTransform> Components, const Collision::FMeshLOD& Mesh);
};
}
}
