#pragma once
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentBoneConstraints.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"

namespace UE::UAI::BoneAuthoring::Trajectory
{
using Input::FRational;
int CoordinateAxis(EJointComponent Component);
FVector4d Encode(const FJointCoordinates &Local, EJointComponent Component);
void Decode(const FVector4d &Value, EJointComponent Component, FJointCoordinates &Local);
FVector Difference(EJointComponent Component, const FVector4d &To, const FVector4d &From);
FVector4d Advance(EJointComponent Component, const FVector4d &From, FVector Step);
bool Midpoint(FRational A, FRational B, FRational &Out);
} // namespace UE::UAI::BoneAuthoring::Trajectory
