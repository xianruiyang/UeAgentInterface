#pragma once

#include "Domains/Animation/BoneAuthoring/Pose/UeAgentRelationLayout.h"
#include "Domains/Animation/BoneAuthoring/Pose/UeAgentRelationSkin.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneRelations.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalPlayback.h"

namespace UE::UAI::BoneAuthoring::Relations
{
using FPose=TArray<FJointCoordinates>;
struct FPointGoal
{
	int Bone=INDEX_NONE;
	FVector Local=FVector::ZeroVector, Target=FVector::ZeroVector;
	double Weight=1.;
	bool Direction=false;
};
struct FGeometry
{
	FBundle Sides[2];
	FLayout Layout;
	int Common=INDEX_NONE;
	int Incoming[2]={INDEX_NONE,INDEX_NONE};
	FVector Across=FVector::ZeroVector, Normal=FVector::ZeroVector, Forward=FVector::ZeroVector;
	FVector Center=FVector::ZeroVector;
	double Thickness=0., RootDepth[2]={}, RimDepth[2]={}, CrossSlope[2]={};
	bool Build(const FRequest& Request,const FCompiledSkeletonDefinition& Tree,
		TConstArrayView<FTransform> Ref,const Collision::FMeshLOD& Mesh);
	void Goals(const FRequest& Request,int Option,TConstArrayView<FTransform> Ref,TArray<FPointGoal>& Out,
		double Close=1.,double Apart=0.,double Drape=1.) const;
};
struct FVariable
{
	FRuleScalar Key;
	int Axis=0;
	double Radius=1.,Comfort=.075;
};
struct FPoseProblem
{
	const Dynamics::FParticipant& Actor;
	const FConstraintProgram& Program;
	FRuleCandidate State;
	const FCompiledSkeletonDefinition& Tree;
	FPose Rest,Q;
	TArray<FTransform> Ref,FK;
	TArray<FVariable> Variables;
	TArray<TBitArray<>> Subtree;
	TArray<uint16> Ownership;
	TArray<FPointGoal> Goals;
	TArray<FGeometry> Geometry;
	TArray<int> Option;
	TArray<FRelationSkin> Surfaces;
	TArray<FPathReview> PathReview;
	TArray<FPairRow> Rows;
	bool ClearApproach(AssetEdit::FIssue& Issue);
	bool Refine(int Rounds,AssetEdit::FIssue& Issue);
	double HardError=0.,Cost=0.;
	int Iterations=0;
	explicit FPoseProblem(const Dynamics::FParticipant& P);
	bool Initialize(const Input::FInputSnapshot& Snap,AssetEdit::FIssue& Issue);
	bool Project(FPose& Target,AssetEdit::FIssue& Issue);
	bool Pose(const FPose& Value,AssetEdit::FIssue& Issue);
	bool Optimize(int Steps,AssetEdit::FIssue& Issue);
	bool Emit(AssetEdit::FIssue& Issue);
	void Partials(const FPose& Value,TArray<double>& Residual) const;
};
bool IsKinematic(const FJsonObject& Document,TConstArrayView<Dynamics::FParticipant> Participants);
bool GeneratePose(TArray<Dynamics::FParticipant>& Participants,const Input::FInputSnapshot& Snap,AssetEdit::FIssue& Issue);
}
