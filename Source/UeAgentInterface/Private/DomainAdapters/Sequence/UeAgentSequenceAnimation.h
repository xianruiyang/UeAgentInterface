#pragma once

#include "UeAgentAssetEdit.h"
#include "Core/Contract/UeAgentDiagnostic.h"
#include "Misc/FrameNumber.h"
#include "Misc/FrameTime.h"

class ULevelSequence;
namespace UE::UAI::BoneAuthoring::Preview { struct FCapture; }
class UUeAgentSequenceAnimationData;
class UControlRig;
class UMovieSceneControlRigParameterSection;
struct FRigControlElement;
struct FMovieSceneFloatChannel;
namespace UE::UAI::Authoring::Timeline { struct FMovieSceneFloatKeyRanges; struct FTimelineAnimationStructure; struct FMovieSceneCreationState; struct FBoundedTranslationEdit; }

namespace UE::UAI::DomainAdapters::Sequence::Animation
{
	inline constexpr const TCHAR* File = TEXT("animation.hjson");
	inline constexpr const TCHAR* Field = TEXT("animation_data");
	using FObject = TSharedPtr<FJsonObject>;
	using FValue = TSharedPtr<FJsonValue>;
	// Numeric suggestions from this prepared transaction only. The final native
	// subject rechecks its own bounds, contacts and measured surfaces before use.
	struct FCollisionReference;
	struct FSeparationHints
	{
		TMap<FString,TMap<int32,FVector>> BySpan;
		TSharedPtr<FCollisionReference> Reference;
	};

	struct FRigTarget
	{
		FString Alias;
		FString BindingName;
		FString NativeId;
		FGuid BindingId;
		UControlRig* Rig = nullptr;
		TArray<UMovieSceneControlRigParameterSection*> Sections;
	};

	struct FControlComponent
	{
		FString Name;
		FString Unit;
		TArray<FMovieSceneFloatChannel*> Axes;
	};

	void Discover(ULevelSequence& Sequence, TArray<FRigTarget>& Targets);
	void Components(UMovieSceneControlRigParameterSection& Section, const FRigControlElement& Control,
		TArray<FControlComponent>& Result);
	bool Read(ULevelSequence& Sequence, FObject& Out, AssetEdit::FIssue& Issue);
	bool ReadShared(ULevelSequence& Sequence,TSharedPtr<const FJsonObject>& Out,AssetEdit::FIssue& Issue);
	bool Validate(ULevelSequence& Sequence, const FObject& Document, AssetEdit::FIssue& Issue);
	bool Apply(ULevelSequence& Sequence, const FObject& Document, Contract::FDiagnostic& Error,
	ULevelSequence* BeforeMovieSceneEdit=nullptr,FSeparationHints* Hints=nullptr,const Authoring::Timeline::FBoundedTranslationEdit* Translation=nullptr);
	bool Verify(ULevelSequence& Sequence, const FObject& Document, Contract::FDiagnostic& Error);
	bool UpdateObstacleTracks(ULevelSequence& Sequence,const Authoring::Timeline::FTimelineAnimationStructure& Before,
	const Authoring::Timeline::FTimelineAnimationStructure& After,Authoring::Timeline::FMovieSceneCreationState* State,Contract::FDiagnostic& Error);
	void LocateIssue(const Contract::FDiagnostic& Error, AssetEdit::FIssue& Issue);
	bool Query(ULevelSequence& Sequence, const FJsonObject& Request, const TArray<FString>& Key,
		const FJsonObject* Draft, FObject& Result, AssetEdit::FIssue& Issue);
	bool Seed(ULevelSequence& Sequence, const TArray<FString>& Key, const FObject& Document);
	bool Time(const ULevelSequence& Sequence, const FValue& Value, const FObject& Events, FFrameNumber& Out);
	FValue DisplayFrame(const ULevelSequence& Sequence, FFrameNumber Tick);
	FObject ModelDescription(const FString& Id, const FString& Role);
	TArray<FValue> ModelOptions();
	bool Generate(ULevelSequence& Sequence, const FObject& Document, ::UUeAgentSequenceAnimationData& Data, Contract::FDiagnostic& Error,
	ULevelSequence* BeforeMovieSceneEdit, bool bSourceChanged,FSeparationHints* Hints=nullptr,const Authoring::Timeline::FBoundedTranslationEdit* Translation=nullptr);
	bool VerifyTracks(ULevelSequence& Sequence, const ::UUeAgentSequenceAnimationData& Data, Contract::FDiagnostic& Error);
void CollectGeneratedKeyRanges(ULevelSequence& Sequence,Authoring::Timeline::FMovieSceneFloatKeyRanges& Ranges);
	ULevelSequence* Preview(ULevelSequence& Sequence,const FObject& Document,Contract::FDiagnostic& Error);
	class IPendingBonePreview
	{
	public:
		virtual ~IPendingBonePreview()=default;
		virtual bool Poll(bool& Ready,BoneAuthoring::Preview::FCapture& Out,Contract::FDiagnostic& Error)=0;
		virtual void Cancel()=0;
		virtual void WhenFinished(TFunction<void()> Done)=0;
	};
	ULevelSequence* PreviewDraft(ULevelSequence& Sequence,const FString& Directory,Contract::FDiagnostic& Error,
		TConstArrayView<FFrameTime> NativeTicks={},BoneAuthoring::Preview::FCapture* BonePreview=nullptr,TSharedPtr<IPendingBonePreview>* Pending=nullptr);
	bool Sample(ULevelSequence& Sequence,const FObject& Document,const TArray<FString>& Key,FFrameTime Tick,FObject& Out,AssetEdit::FIssue& Issue);
	bool SampleContact(ULevelSequence& Sequence,const FObject& Document,const TArray<FString>& Key,FFrameTime Tick,
		const FObject& Points,FObject& Out,AssetEdit::FIssue& Issue);
}
