#pragma once
#include "CoreMinimal.h"

namespace UE::UAI::BoneAuthoring::Dynamics::Transport
{
// Interpolate shares of one material load, without pulling across an
// unsupported edge. Reject the warm start if its moment is not reproducible.
bool Shares(FVector Origin,TConstArrayView<FVector> Candidates,FVector Direction,
	double Radius,double Tolerance,TArray<double>& Coefficients);
double Recovery(double CompressionWork,double Linear,double Quadratic);
}
