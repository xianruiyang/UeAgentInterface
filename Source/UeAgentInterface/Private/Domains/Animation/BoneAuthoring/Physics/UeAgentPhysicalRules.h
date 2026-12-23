#pragma once
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentBoneConstraints.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
struct FRuleStencil
{
	int Id=INDEX_NONE, Scalar=INDEX_NONE,FirstRow=INDEX_NONE;
	TArray<int,TInlineAllocator<3>> Inputs;
	TArray<FVector2D,TInlineAllocator<3>> Slopes;
	FJointEllipsoid Domain;
};

struct FProbeAxis
{
	int32 Axis=INDEX_NONE;
	FJointCoordinates Before;
};
struct FProbeSet
{
	struct FReading { int32 Stencil, Local; FConstraintValue Minus; };
	TArray<FProbeAxis> Axes;
	TArray<FReading> Reads;
};

struct FRuleLines
{
	TArray<FJointEnvelope> Curves;
	TArray<FJointEnvelope> Visible;
	TArray<TOptional<double>> Known;
	void Substitute(const FState& State,double H,TArray<FRow>& Rows,TConstArrayView<FRow> Boundaries,bool End);
	TArray<FRuleStencil> Stencils;
	TArray<FProbeSet> Probes;
	TArray<double> Margin;
	int Curved=0;
	double MaxError=0.;
	bool Prepare(const FConstraintProgram& Program,const FDefinition& Definition,TConstArrayView<int32> Map,AssetEdit::FIssue& Issue);
	// Evaluate the original nonlinear functions. If LinearizingEnd, tangent
	// planes are taken at the trial endpoint and shifted back to the start.
	bool Build(const FConstraintProgram& Program,const FDefinition& Definition,FRuleCandidate& Candidate,
		TConstArrayView<int32> Map,const FState& State,double H,TArray<FRow>& Rows,
		bool LinearizingEnd,AssetEdit::FIssue& Issue);
double Violation(const FConstraintProgram& Program,const FRuleCandidate& Candidate,int* Witness=nullptr,double* Fraction=nullptr,
		TArray<int32>* Unreliable=nullptr,TConstArrayView<int32> Map={}) const;
	static bool ProjectEntry(TConstArrayView<FRow> Rows,const FModel& Model,FState& State);
};
}
