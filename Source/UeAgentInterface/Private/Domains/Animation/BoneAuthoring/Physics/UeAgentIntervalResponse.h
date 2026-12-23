#pragma once
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentPivotedSystem.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Compressed rows for a frozen branch. No magnitude truncation. The
// transpose walks the same coefficients, including off-tree couplings.
struct FFlowRows
{
	int32 Width=0;
	TArray<int32> Start,Column;
	TArray<double> Value;
	void From(TConstArrayView<double> Matrix,int32 N);
	void Add(TConstArrayView<double> In,TArrayView<double> Out,bool Reverse) const;
};

// A nonsymmetric response on one accepted interval:
//   Left * dNext = Carry * dPrevious + Input * dCommands + defect.
// A support index names a retained interface DOF, not a body type. Slow
// coordinates are recovered at EVERY substep before propagating a tangent.
struct FIntervalResponse
{
	int32 N=0;
	FFlowRows Carry,Input;
	TArray<int32> Command;
	// One mobility column per local drive. Blend both adjacent coefficients
	// before applying it and scatter the adjoint with identical weights.
	struct FHat { int32 Right; double A,B; };
	TArray<FHat> Blend;
	TArray<double> Defect;
	// Low-rank derivative after event localization, in the destination
	// tangent space. The denominator and reset live on this branch only.
	TArray<double> Timing,Normal,Source;
	bool Prepare(TArray<double>&& Left,TConstArrayView<int32> Interface,int32 Applications);
	bool Action(TConstArrayView<double> Before,TConstArrayView<double> U,
		TArray<double>& Next,bool IncludeDefect=false) const;
	bool Pullback(TConstArrayView<double> Next,TArray<double>& Before,TArrayView<double> DU) const;
	bool Event(double Crossing,TConstArrayView<double> DState,TConstArrayView<double> DInput,
		TConstArrayView<double> Jump,double Scale);
	int64 Bytes() const;
	bool Reduced() const {return !Fast.IsEmpty();}
private:
	TArray<int32> Slow,Fast;
	TArray<double> InverseDiagonal;
	FPivotedSystem Block,Edge;
	FFlowRows Coupling,Response;
	bool Solve(TArray<double>& X,bool Reverse) const;
};
}
