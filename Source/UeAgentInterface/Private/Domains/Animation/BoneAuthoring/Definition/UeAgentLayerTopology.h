#pragma once
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalDefinition.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Material nodes may lie inside a render triangle or on a cut edge.
// Their order and provenance are shared by boundaries and inertial layers.
struct FLayerTopology
{
	struct FNode
	{
		FVector RestCM=FVector::ZeroVector;
		TArray<FRegionSurface::FInfluence,TInlineAllocator<4>> Weights;
		bool Supported=false;
		FIntVector Parents=FIntVector(INDEX_NONE);
		FVector Bary=FVector::ZeroVector;
	};
	struct FFace
	{
		int Original=INDEX_NONE;
		FIntVector Nodes;
		FMaterialTriangle Pullback;
		int8 Side=0;
	};
	// A material element can be split into many clipped integration
	// faces. Those cuts are not additional material degrees of freedom.
	struct FCell
	{
		FIntVector Nodes;
		FVector Integral=FVector::ZeroVector;
	};
	TArray<FCell> Cells;
	TArray<FRegionSurface::FCorner> Controls;
	FString Version,Problem;
	TArray<FNode> Nodes;
	TArray<FFace> Faces;
	void Build(const FDefinition& Definition,const FSurfaceLayer& Layer);
	void Describe(FJsonObject& Out,bool WithNodes) const;
};
}
