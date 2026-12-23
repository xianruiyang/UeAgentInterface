#pragma once

#include "Containers/Array.h"
#include "Math/Transform.h"
#include "Templates/Function.h"
#include "UObject/NameTypes.h"

namespace UE::UAI::DomainAdapters::Sequence::Animation
{
	struct FJointGoal
	{
		FName Bone;
		bool bRotation=false;
		FVector Wanted=FVector::ZeroVector;
	};
	struct FJointVariable
	{
		FVector Angles=FVector::ZeroVector;
		FVector Min=FVector(-DBL_MAX),Max=FVector(DBL_MAX);
		TOptional<FVector> PriorCorrection;
		double Rigidity=0.;
		TArray<int32> Goals;
	};
	struct FJointObservation
	{
		TArray<FTransform> Ends,Joints,Bases;
	};
	struct FJointProjectionResult
	{
		FJointObservation Pose;
		int32 Iterations=0;
		bool bObservable=true;
		bool bReached=false;
	};
	// The native consumer supplies all simultaneous endpoints after each joint update.
	// All rotation variables are local native channel degrees, including their input limits.
	FJointProjectionResult ProjectJointGoals(const TArray<FJointGoal>& Goals,TArray<FJointVariable>& Variables,
		TFunctionRef<bool(FJointObservation&,bool)> Observe,TFunctionRef<void(const TArray<FJointVariable>&)> Write);
}
