#pragma once

#include "Domains/Animation/BoneAuthoring/Drive/UeAgentJointEffort.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace Guidance
{
	// Left-trivialized spatial velocity. Relative coordinates are already in
	// the moving observation frame when they reach this function.
	FVector InverseLeft(const FVector& R,const FVector& W);
	FVector LogRate(const FVector& R,const FVector& Desired,const FVector& Measured);
	double Smooth(double X);
	double Dot(TConstArrayView<double> A,TConstArrayView<double> B);
}

struct FMotionReference
{
	struct FNode
	{
		Input::FRational At;
		FState State;
		bool Uncertain=false;
		TArray<int32> Unreliable,Secant;
	};
	TArray<FNode> Nodes;
	int32 Refinements=0,Iterations=0,LowConfidence=0,External=0;
	double MaxLimitRatio=0.,MaxResidual=0.;
bool Sample(const FModel& Model,double Seconds,FState& Out,TArray<int32>* Unreliable=nullptr) const;
	static void Interpolate(const FModel& Model,const FNode& A,const FNode& B,double U,FState& Out);
};

// One backward Euler increment. The dual lives on active measured
// components only. A product is two sparse scatters and one tree solve.
// It is never necessary to construct M^-1 or a joint x joint matrix.
struct FReferenceIncrement
{
	struct FTask
	{
		int First,Last;
		double Scale,Rhs,Preconditioner;
	};
	TArray<FTask> Tasks;
	TArray<FEntry> Terms;
	TArray<double> Free,Force,Correction,StepDirection,Product,Residual,Weighted,Scratch;
	void Begin(const FModel& Model,const FState& State,FStep& Step,TConstArrayView<FRow> Bounds);
	void Add(const FStep& Step,double H,int First,double Error,double TargetRate,double Weight,
		double K,double D,double Bias,const FAutomaticResponse* Auto,bool Synthesize);
	void Maintain(const FDrive& Drive,const FStep& Step,double H);
	void Solve(const FModel& Model,FStep& Step,double H,FMotionReference& Report);
};
}
