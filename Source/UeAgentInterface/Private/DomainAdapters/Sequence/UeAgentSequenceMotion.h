#pragma once

#include "DomainAdapters/Sequence/UeAgentSequenceAnimation.h"
#include "DomainAdapters/Sequence/UeAgentSequenceMotionRegistry.h"
#include "Math/Quat.h"
#include "Math/Vector.h"

namespace UE::UAI::DomainAdapters::Sequence::Animation
{
	FObject Object(const FObject& Parent, const TCHAR* Name);
	FVector Vector(const FValue& Value);
	FValue Array(const FVector& Value, int32 Axes);
	bool SolveMotion(const FMotionProvider& Provider,const FString& Role,const FObject& Request,FObject& Result,Contract::FDiagnostic& Error);
	bool SolveMotion(const FString& Id,const FString& Role,const FObject& Request,FObject& Result,Contract::FDiagnostic& Error);
	FObject ControlLimits(const FRigControlElement& Control,const FString& Component,int32 Axes);
	FObject ConstraintEvidence(const TCHAR* Classification,const FString& Control,const FString& Reference,
		FFrameNumber First,FFrameNumber Last,const FString& Unit,const FValue& Expected=nullptr,const FValue& Actual=nullptr);
FName NativeFKBone(const UControlRig& Rig,FName Control);
FVector RotationVectorRadians(const FQuat& Relative);
bool PlanTheoryPassages(const TArray<FValue>& Knots,const FObject& Timing,bool Rotation,TArray<int32>& Times,TMap<int32,int32>& LockedKeys,int32& FailedKnot);
}
