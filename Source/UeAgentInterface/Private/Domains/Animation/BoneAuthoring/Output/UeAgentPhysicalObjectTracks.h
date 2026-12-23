#pragma once

#include "CoreMinimal.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"

class ULevelSequence;
class ULevelSequencePlayer;
class FJsonObject;
namespace UE::UAI::AssetEdit { struct FIssue; }
namespace UE::UAI::BoneAuthoring::Input { struct FFrozenTime; }
namespace UE::UAI::BoneAuthoring::Dynamics { struct FScene; }

namespace UE::UAI::BoneAuthoring::Output
{
struct FObjectChannel
{
	int32 Site=INDEX_NONE;
	FString Source,Target;
	FGuid Id;
	TArray<FFrameNumber> Ticks;
	TArray<FTransform> Local, World;
	double MaxTimeError=0.;
	FTransform SampleWorld(FFrameTime Tick) const;
};
struct FObjectTracks
{
	FFrameRate Rate;
	TArray<FObjectChannel> Items;
	struct FEntry { FFrameNumber Tick; FTransform Before,Written; };
	TMap<FGuid,FEntry> Entries;
	static FTransform ComponentWorld(const Dynamics::FScene& Scene,const Input::FFrozenTime& Frame,const FString& Alias);
	bool Bind(Dynamics::FScene& Scene);
	bool Emit(Dynamics::FScene& Scene,Input::FRational Time);
	bool Install(ULevelSequence& Sequence,AssetEdit::FIssue& Issue) const;
	bool Verify(ULevelSequence& Sequence,AssetEdit::FIssue& Issue) const;
	void Observe(ULevelSequencePlayer& Player,FFrameTime Tick,FJsonObject& Frame) const;
	TSharedPtr<FJsonObject> Describe() const;
};
}
