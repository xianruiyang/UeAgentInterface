#pragma once

#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationValidation.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"

namespace UE::UAI::BoneAuthoring::Source
{
bool ReadGoalSpec(FSourceValidator& V, const FNode& Relation, Input::FGoalSpec& Goal);
struct FInputSelection
{
	FName Bone;
	EJointComponent Component = EJointComponent::Count;
	FString Channel;
	bool bContact = false;
	FTransform Anchor = FTransform::Identity;
	Input::FReference Reference;
	Input::FGoalSpec Goal;
};
/** Project one positioned target, joint, or contact into typed inputs without running the native player. */
bool PrepareInput(FSourceValidator& Validator, const FNode& Role, const FPath& Location, FInputSelection& Selection,
                  Input::FInputSnapshot& Snapshot, TArray<Input::FBindingRequest>& Requests);
} // namespace UE::UAI::BoneAuthoring::Source
