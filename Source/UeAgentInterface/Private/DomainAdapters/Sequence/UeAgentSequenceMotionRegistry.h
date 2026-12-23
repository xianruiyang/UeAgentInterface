#pragma once

#include "Dom/JsonObject.h"
#include "Delegates/IDelegateInstance.h"

class IModularFeature;

class IUeAgentSequenceMotionModel;

namespace UE::UAI::DomainAdapters::Sequence::Animation
{
enum class EMotionInput : uint8
{
	Rig,
	Bone
};

enum class EMotionModelOrigin : uint8
{
	Default,
	Binding,
	Field
};
struct FMotionChoice
{
	TSharedPtr<FJsonValue> Value;
	EMotionModelOrigin Origin = EMotionModelOrigin::Default;
};
FMotionChoice SelectMotionModel(const TSharedPtr<FJsonObject> &Local, const TSharedPtr<FJsonObject> &Binding,
                                const FString &Role);

struct FMotionProvider
{
	TSharedPtr<FJsonObject> Description;
	IUeAgentSequenceMotionModel *External = nullptr;
	bool Supports(const FString &Role, EMotionInput Input) const;
};

/** Request-local on the game thread. Never retains a provider after the request or across unregister. */
class FMotionRegistryView
{
  public:
	FMotionRegistryView();
	~FMotionRegistryView();
	FMotionRegistryView(const FMotionRegistryView&)=delete;
	FMotionRegistryView& operator=(const FMotionRegistryView&)=delete;
	const FMotionProvider *Find(const FString &Id, const FString &Role, EMotionInput Input);
	const TArray<FMotionProvider> &All();

  private:
	FMotionProvider BuiltIn;
	TArray<FMotionProvider> Providers;
	TMap<FString, TArray<int32>> ById;
	FDelegateHandle Registered, Unregistered;
	void Changed(const FName& Type, IModularFeature* Feature);
	bool Loaded = false;
};
} // namespace UE::UAI::DomainAdapters::Sequence::Animation
