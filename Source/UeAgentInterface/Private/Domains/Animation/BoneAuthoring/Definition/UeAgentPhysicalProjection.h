#pragma once
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentBoneConstraints.h"

class USkeletalMeshComponent;
namespace UE::UAI::BoneAuthoring::Collision { struct FMeshLOD; }
namespace UE::UAI::BoneAuthoring::Dynamics
{
// No edits to the skeleton, mesh, authoring data, limits or target curves.
// The estimate lives on this binding, never on another mesh sharing its rig.
bool IsPermanentZero(const FConstraintProgram& Program,FRuleScalar Scalar);
bool NeedsProjection(const FJsonObject& Fields);
struct FStaticAxis;
struct FStaticSample;
struct FDefinition;
void SampleStaticLoad(const FCompiledSkeletonDefinition& Tree,const FDefinition& Definition,
	const FStaticSample& Sample,TArray<FStaticAxis>& Out);
bool ProjectDefinition(FConstraintProgram& Program,const FJsonObject& Fields,
	const USkeletalMeshComponent* Component,USkeletalMesh* Mesh,const Collision::FMeshLOD* Surface,
	AssetEdit::FIssue& Issue);
}
