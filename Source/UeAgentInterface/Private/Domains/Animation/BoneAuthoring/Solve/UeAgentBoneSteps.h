#pragma once
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneGoalSystem.h"
namespace UE::UAI::BoneAuthoring::Solve::Steps
{
using FStored = TArray<TPair<int32, FJointCoordinates>>;
FStored Save(const FGoalPose &Pose, TConstArrayView<int32> Bones);
void Restore(FGoalPose &Pose, const FStored &Stored);
bool Move(FGoalPose &Pose, const FInfluenceGraph &Graph, TConstArrayView<int32> Columns, TConstArrayView<double> Delta,
          double Alpha);
} // namespace UE::UAI::BoneAuthoring::Solve::Steps
