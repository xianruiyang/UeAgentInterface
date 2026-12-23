#pragma once

#include "CoreMinimal.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
struct FDefinition;
struct FRegionSurface;

// IDs are definition keys, never array indices in a particular instance.
struct FSurfaceLayer
{
	enum class EMode : uint8 { Cover, Attached, Boundary, Deformable };
	EMode Mode=EMode::Cover;
	FString Id,Surface,Material,MassSource;
	// SI material data, independent of sample rate and point count.
	struct FSheetMaterial
	{
		double KgM2=0.,Stretch=0.,Bend=0.,RelaxSeconds=0.,Anchor=0.;
	};
	FSheetMaterial Sheet;
	TArray<FString> Support;
	struct FCover
	{
		FString Region;
		int8 Side=1; // +1 outward, -1 inward, 0 both
	};
	TArray<FCover> Covers;
};

// Vertices of a remaining triangle are expressed in the *original* render
// triangle. Neither its indices nor its skin weights are rewritten on the mesh.
struct FMaterialTriangle
{
	FVector Bary[3];
	FVector Point(FVector B) const { return B.X*Bary[0]+B.Y*Bary[1]+B.Z*Bary[2]; }
	double Fraction() const;
};
struct FSurfaceLayers
{
	TMap<int,TArray<FMaterialTriangle>> Visible;
	double MergedCM2=0.,SharedCM2=0.;
	int64 BroadPairs=0,Comparable=0,Separate=0,Masked=0;
	void Merge(const FRegionSurface& Outer,const FRegionSurface& Under,int8 Side);
	void Withdraw(const FRegionSurface& Source);
	void Compile(const FDefinition& Def);
};
}
