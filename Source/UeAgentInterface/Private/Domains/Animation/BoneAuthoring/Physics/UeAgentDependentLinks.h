#pragma once
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentBoneConstraints.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Compile massless affine motion into the same joint chart used by
// forward dynamics. Report anything that remains display-only.
void BindDependent(FModel& Model,const FConstraintProgram& Program,TConstArrayView<FJointCoordinates> Initial,
	TConstArrayView<int32> Dofs,int Begin,TArray<FString>& Uncovered,const FString& Alias);
}
