#pragma once
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationValidation.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneMarkerPlan.h"

namespace UE::UAI::BoneAuthoring::Source
{
bool ReadMarkerGroups(FSourceValidator& Validator, const FNode& Binding, const FWindow& Scope, Input::FMarkerPlan& Out);
}
