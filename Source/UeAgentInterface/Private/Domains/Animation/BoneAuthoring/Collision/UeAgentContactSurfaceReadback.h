#pragma once
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"
class FJsonObject;
namespace UE::UAI::BoneAuthoring::Collision
{
// Collected during the existing native seek. Only explicitly selected contact endpoints participate.
class FContactSurfaceReadback
{
  public:
	FContactSurfaceReadback(const FString& Owner, FName Bone, const Input::FReference& Other);
	void Observe(const FString& Alias, UObject& Selected);
	TSharedRef<FJsonObject> Measure(Input::FRational At);

  private:
	FString Binding[2];
	FName Bone[2];
	FRegionPose From;
	TArray<FRegionPose> Bodies;
	TArray<FString> Missing;
};
} // namespace UE::UAI::BoneAuthoring::Collision
