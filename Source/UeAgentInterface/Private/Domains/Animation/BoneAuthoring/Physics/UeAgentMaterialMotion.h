#pragma once
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentLayerTopology.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
struct FScene;
struct FModel;
class FContactGeometry;
struct FMaterialMotion
{
	using FTime=Input::FRational;
	int Owner=INDEX_NONE,Body=INDEX_NONE,Bones=0,First=INDEX_NONE;
	FString Id,Problem;
	FSurfaceLayer::EMode Mode=FSurfaceLayer::EMode::Cover;
	FLayerTopology Mesh;
	TArray<FTime> Times;
	TArray<FVector> Samples;
	double MaxSpeed=0.,Mass=0.;
	FSurfaceLayer::FSheetMaterial Material;
	int SheetIndex=INDEX_NONE;
	void Assemble(FScene& Scene,FVector Scale);
	void Initialize(FScene& Scene) const;
	void Feedback(const FScene& Scene,FJsonObject& O) const;
	bool Bind(FScene& Scene,int Site,int Root,const FDefinition& Definition,const FSurfaceLayer& Spec);
	bool Read(FScene& Scene,const FJsonObject& Source);
	void Sample(FModel& Model,FTime At) const;
	void Append(const FScene& Scene,FContactGeometry& Geometry) const;
	void Describe(FJsonObject& Object) const;
	bool Provided() const { return Problem.IsEmpty() && First>=0; }
};
}
