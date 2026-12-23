#pragma once

#include "Domains/Animation/BoneAuthoring/Motion/UeAgentAttachmentReview.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentBoneOutput.h"

namespace UE::UAI::BoneAuthoring::Relations { struct FRelationPath; }
namespace UE::UAI::BoneAuthoring::Output
{
namespace Played { struct FRelationStages; }
struct FPlayedRelations
{
	struct FBranch
	{
		FString Member;
		int Side=0;
		bool Offset=false;
		TArray<int> Chain;
		int Tip=-1;
	};
	struct FDetail
	{
		FString Key;
		Relations::FRelationSkin Skin;
		Relations::FPathReview Path;
		int Roots[2]={};
		FVector LocalAcross[2];
		TArray<FBranch> Branches;
		Input::FTimeWindow Hold,Range;
		Relations::FAttachmentReview Trace;
	};
	TArray<FDetail> Entries;
	TArray<int> Tracks,Parents;
	TArray<FName> Names;
	TArray<FTransform> BindPose;
	TArray<Input::FRational> Times;
	int Preserved=0;
	bool Physical=false;
	FGuid PreviousModel;
	TFunction<void(FGuid)> Publish;
	TSharedPtr<FJsonObject> Report;
	TSharedPtr<Played::FRelationStages> Stages;
	void Prepare(const Relations::FPoseProblem& Job,const Relations::FRelationPath& Path);
	void Inspect(const FPrepared& Plan,const Preview::FNativeClip& Clip,UAnimSequence& Movie);
};
}
