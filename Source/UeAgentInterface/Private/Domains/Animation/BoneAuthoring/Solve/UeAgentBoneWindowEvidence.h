#pragma once
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneWindowRefinement.h"
class FJsonObject;

namespace UE::UAI::BoneAuthoring::Solve::Window
{
TSharedRef<FJsonObject> DescribeRates(TConstArrayView<Trajectory::FWindowResult> Windows,
                                     TConstArrayView<Input::FTimeWindow> Scope = {});
}
