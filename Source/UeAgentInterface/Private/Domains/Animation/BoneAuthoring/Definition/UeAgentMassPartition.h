#pragma once

#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalDefinition.h"

namespace UE::UAI::BoneAuthoring::Dynamics::Partition
{
// All quantities in a partition share an SI basis. A portion is a fraction
// of a physical cell, never an additional copy of the parent body.
struct FIntegral
{
	double M=0.;
	FVector First=FVector::ZeroVector;
	FTensor Origin;
	void Add(const FBody& Piece,const FTransform& ToCommon,double Share=1.);
	bool Finish(FBody& Out) const;
};
struct FFit
{
	TArray<double> Fraction;
	double Original=0.,Residual=0.,KKTErr=0.;
	int32 Iterations=0;
	bool Resolved=false;
};
FFit Fit(const FIntegral& Measured,TConstArrayView<FIntegral> Cells);
}
