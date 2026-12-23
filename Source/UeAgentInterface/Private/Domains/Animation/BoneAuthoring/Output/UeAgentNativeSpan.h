#pragma once

#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentBoneConstraints.h"

namespace UE::UAI::BoneAuthoring::Output::NativeSpan
{
// Empty means no certificate, never a zero-width limit.
struct FBand
{
	double Low=1.,High=-1.;
	bool Known() const {return Low<=High && FMath::IsFinite(Low) && FMath::IsFinite(High);}
	static FBand Point(double X) {return {X,X};}
	static FBand Hull(double A,double B) {return {FMath::Min(A,B),FMath::Max(A,B)};}
	double AbsMax() const {return FMath::Max(FMath::Abs(Low),FMath::Abs(High));}
	double AbsMin() const {return FMath::Max3(Low,-High,0.);}
};
FBand Compute(const FRuleExpr& Expression,TConstArrayView<FBand> Results);
FBand Radius(const FNumericConstraint& Rule,TConstArrayView<FBand> Results);

// Derivative bounds are per normalized key interval. The two endpoint
// transforms are local. Center is read in the same chart as playback.
struct FArc
{
	double Speed=0.;
	double Angular[3]={0.,0.,0.};
	static double SpeedBound(const FQuat& A,const FQuat& B);
	void Build(const FJointFrame& Frame,const FTransform& A,const FTransform& B,
		const FJointCoordinates& Center,double Reach);
};
}
