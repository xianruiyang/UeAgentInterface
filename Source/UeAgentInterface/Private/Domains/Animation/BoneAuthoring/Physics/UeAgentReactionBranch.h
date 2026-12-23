#pragma once

#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentPivotedSystem.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Fixed-branch differential. Bilateral rows have already been eliminated
// from the response columns. A slipping pair has two independent unknowns
// and the derivative of the direction of slip couples them.
struct FReactionRows
{
	struct FItem
	{
		const FRow* Row;
		double Scale;
		int Parent=-1,Other=-1;
		double U=0.,W=0.,Slip=0.;
	};
	TArray<FItem,TInlineAllocator<32>> Block;
	void Collect(TConstArrayView<FRow> Rows,TConstArrayView<double> V);
	double Residual(int I,TConstArrayView<double> V,double Force,double NormalChange) const;
	void Evaluate(TConstArrayView<double> V,TConstArrayView<double> X,TArray<double>& Out) const;
};

// Substitution on the actual nonzero interface. No bone IDs or
// distance to an end-effector enter the choice of subspace.
struct FSupportInterface
{
	struct FCosts
	{
		int64 Builds=0,Products=0,BackSolves=0,Used=0,Rejected=0,Rows=0;
		double SetupTime=0.,SolveTime=0.,ReturnTime=0.;
	};
	// Same-left-state controller trials only. Rebuild after any change to
	// mobility, row basis, or evaluated contact branch.
	bool Predict(TConstArrayView<FRow> Constraints,TConstArrayView<double> Speed,
		TConstArrayView<double> Change,const FState& Start,double Duration,
		TArray<double>& Correction,FCosts& Cost);
private:
	TArray<int32> Active;
	TArray<double> W,Values,Loads,Rhs;
	FPivotedSystem Factor;
	TArray<int32> Rows;
	uint32 Mask=0;
	bool Ready=false;
	bool Build(TConstArrayView<FRow> Constraints,int Width);
};

// Lazy, local elimination for event predictors. Different RHS at the same
// state share one scaled factor. Never modifies the actual impulses.
struct FReactionBranch : FReactionRows
{
	FSupportInterface Interface;
	TConstArrayView<FRow> Rows;
	TConstArrayView<double> Rates;
	FReactionBranch(TConstArrayView<FRow> InRows,TConstArrayView<double> V):Rows(InRows),Rates(V){}
	bool Factor();
	bool Solve(TArray<double>& B,bool Transpose=false) const;
	// Apply the derivative of the held branch to a change in free
	// velocity. The factor includes the static and sliding equations,
	// not just the normals. Work only on a search vector: do not write
	// the trial impulses back to the physical state or its history.
	bool Transfer(TConstArrayView<double> Input,TArray<double>& Correction);
	bool Without(const FRow& Stop,TArray<double>& Change);
	bool Mobility(const FRow& Inactive,double& Out);
	bool StaticMargin(const FRow& Normal,double& Out);
	void Apply(TConstArrayView<double> X,TArray<double>& Change) const;
	int32 Probes=0,Resolved=0;
private:
	bool Tried=false,Ready=false;
	FPivotedSystem System;
	bool OnBranch(TConstArrayView<double> X,int Skip=-1) const;
};
}
