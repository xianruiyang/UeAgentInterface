#pragma once

#include "CoreMinimal.h"

namespace UE::UAI::BoneAuthoring::Motion::Math
{
struct FBetaPoint
{
	double CDF = 0, Integral = 0, Density = 0;
};
struct FBetaShape
{
	double A = 3, B = 3, LogNorm = 0;
	FBetaShape(double InA, double InB);
	bool At(double U, FBetaPoint &Out) const;
};
double IntegratedBeta(const FBetaShape &Shape, double X);
FVector RotationDerivative(const FVector &R, const FVector &Velocity, bool Inverse);
FVector AngularAcceleration(const FVector &R, const FVector &First, const FVector &Second);
} // namespace UE::UAI::BoneAuthoring::Motion::Math
