#pragma once
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
struct FParticipant;
struct FScene;
struct FLoadProgram;

// Sampling requests have no authority to restart a physical integration.
// An input discontinuity and a passive observation may share a timestamp.
struct FPhysicalSchedule
{
	using FTime=Input::FRational;
	TArray<FTime> Steps;
	TArray<int32> Boundary,StepFor;
	int32 Interior=0;
	void Bind(FScene& Scene,TConstArrayView<FParticipant> Parts,const FLoadProgram& Loads);
	void Merge(TArray<FTime>& Reads,TSet<FTime> Breaks);
	bool Restartable(int I) const { return StepFor[I]!=INDEX_NONE; }
};
}
