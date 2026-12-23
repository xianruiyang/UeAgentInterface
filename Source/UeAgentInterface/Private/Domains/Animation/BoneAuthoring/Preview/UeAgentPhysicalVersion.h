#pragma once

#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalPlayback.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// This is an in-process comparison, not a hashed identifier or a second
// authoring format. Exact input values are retained only by the bounded cache.
struct FPhysicalVersion
{
	struct FSection
	{
		Input::FRational Begin;
		TOptional<Input::FRational> LastEffect;
		int32 Order=INDEX_NONE;
		TArray<uint8> Values;
		// Byte offsets into Values, not sampled poses or a lossy hash. One cut
		// certifies a closed prefix of the compiled speed law and its arc support.
		struct FCut { double Through; int32 PathEnd,TimingEnd; };
		int32 TimingBegin=0;
		TArray<FCut> Cuts;
		double UnchangedSeconds(const FSection& Other) const;
	};
	TArray<uint8> Constant;
	TMap<FString,FSection> Sections;
	TArray<TSharedPtr<const AnimationSurface::FReferenceFoldShapes>> Folds;
	TArray<Input::FRational> Clock;
	TArray<Input::FRational> Steps;
	bool Assisted=false;
	static FString ActionId(const FParticipant& P,int32 Index);
	bool SameSections(const FPhysicalVersion& Other) const;
	FString Bypass;
	bool Capture(FScene& Scene,TConstArrayView<FParticipant> Cast,bool Independent,double MaterialStep,double Discovery);
	int32 Common(const FPhysicalVersion& Previous,FString& Reason,int32& PossibleTail) const;
	int64 Bytes() const;
};
}
