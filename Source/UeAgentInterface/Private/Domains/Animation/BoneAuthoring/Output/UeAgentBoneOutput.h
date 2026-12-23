#pragma once
#include "CoreMinimal.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"
#include "Animation/AnimTypes.h"
#include "UObject/StrongObjectPtr.h"
#include "Domains/Animation/Authoring/UeAgentAnimationSequenceStructure.h"

namespace UE::UAI::BoneAuthoring { struct FJointFrame; }
class UAnimSequence;
class ULevelSequence;
class FJsonObject;
namespace UE::UAI::AssetEdit
{
struct FIssue;
}
namespace UE::UAI::BoneAuthoring::Preview
{
struct FNativeClip;
}
namespace UE::UAI::BoneAuthoring::Output
{
UAnimSequence* MakeSequenceProposal(UAnimSequence& Original, UObject* Outer, FName Name, EObjectFlags Flags);
UAnimSequence* CloneSequence(UAnimSequence& Original,UObject* Outer,FName Name,EObjectFlags Mask);
struct FSampleGrid
{
	FString SearchOwner, SourcePackage;
	Input::FTimeWindow Window;
	FFrameRate Rate;
	int32 Intervals = 0;
	bool SharedStart = false, SharedEnd = false;
	bool Existing = false;
	bool StepInterpolation = false;
	// Existing shared native keys, frozen on the owner thread. A Sequence
	// occurrence may read a different base pose from this destination.
	TMap<int32,TMap<FName,FTransform>> SharedKeys;
	TArray<TArray<FString>> ChangedSource; // empty selects the complete affected binding
	TFunction<bool(const Preview::FNativeClip&, TBitArray<>&, AssetEdit::FIssue&)> PrepareSparseMerge;
	struct FPlayedLocals : TMap<Input::FRational,TArray<FTransform>>
	{
		// Owned by this immutable native page only. Extra witnesses and the
		// preview section must use the exact decoder that passed measurement.
		TSharedPtr<TStrongObjectPtr<UAnimSequence>> Decoder;
		Input::FRational SourceBegin;
		int32 StartFrame = 0;
		// Requested retained bones on entry. ReadCandidate leaves only real
		// tracks whose decoder guarantees one local rotation arc per interval.
		TSet<FName> ArcBones;
		double ArcOriginSeconds = 0., ArcRate = 0.;
		FString OutsideMismatch;
		TArray<TPair<FName,int32>> Edges;
	};
	TFunction<bool(const Preview::FNativeClip&,TConstArrayView<Input::FRational>,FPlayedLocals&,AssetEdit::FIssue&)> ReadCandidate;
};
struct FSelection
{
	FString Binding, Package;
	UAnimSequence *Target = nullptr; // caller owns the native asset or the factory-created proposal
	bool New = false;
	TOptional<FFrameRate> SelectedModelRate;
};
struct FTrackEdit
{
	FName Bone;
	int32 First = 0;
	bool Add = false;
	FRawAnimSequenceTrack Keys, Before;
};
struct FBoundary
{
	FName Bone;
	FFrameTime Frame;
	FTransform Raw, Played;
};
struct FPrepared
{
	FSelection Selection;
	FSampleGrid Grid;
	int32 Start = 0, Total = 0, PreviousCount = 0;
	FFrameRate PreviousRate, ObservedPlatformRate;
	bool ObservedCompressed = false;
	bool ChangeGrid = false, Merged = false, ExplicitRate = false, ReusedObservedMerge = false;
	FGuid BindingId;
	UeAgentAnimationAuthoring::FSamplingGrid NativeGrid;
	TArray<FTrackEdit> Changes;
	TArray<FBoundary> Outside, Playback;
	TBitArray<> ChangedOutsideMeasurement; // actual native frame changes beyond the selected motion windows
	double MaxSampleTranslationCm = 0., MaxSampleRotationDegrees = 0., MaxSampleScaleDifference = 0.;
	int32 ExaminedTracks = 0, ComparedSamples = 0, Writes = 0, WrittenSamples = 0;
	double PrepareMs = 0, WriteMs = 0;
};
/** Resolve all selected targets before one freeze/solve, then plan sparse merges without touching the models. */
bool Resolve(ULevelSequence &Source, const FJsonObject &Document, const FSelection &Target, FPrepared &Plan,
             AssetEdit::FIssue &Issue);
bool Merge(const Preview::FNativeClip &Solved, FPrepared &Plan, AssetEdit::FIssue &Issue, UAnimSequence *Observed = nullptr);
bool ReadCandidate(const FPrepared& Baseline,const Preview::FNativeClip& Candidate,TConstArrayView<Input::FRational> Times,
                   FSampleGrid::FPlayedLocals& Locals,AssetEdit::FIssue& Issue);
bool ReadDraftCandidate(const Preview::FNativeClip& Candidate,const UAnimSequence* Existing,TConstArrayView<Input::FRational> Times,
                        FSampleGrid::FPlayedLocals& Locals,AssetEdit::FIssue& Issue);
bool MergeJointSample(const FJointFrame& Joint,uint16 Mask,const FTransform& Solved,FTransform& Local,FString& Why);
/** Verify selected model inputs again before opening a controller bracket. The transaction owner saves or reverts the
 * package. */
bool Apply(FPrepared &Plan, AssetEdit::FIssue &Issue,bool* BaselineChanged=nullptr);
/** The same oracle also accepts a freshly reloaded package instance. */
bool Verify(const FPrepared &Plan, UAnimSequence &Actual, AssetEdit::FIssue &Issue);
bool CheckPhysics(const FPrepared& Plan,const Preview::FNativeClip& Clip,UAnimSequence& Movie,
	bool Reopened,AssetEdit::FIssue& Issue);
} // namespace UE::UAI::BoneAuthoring::Output
