#pragma once
#include "CoreMinimal.h"
#include "Domains/Animation/Analysis/UeAgentMotionReadback.h"
#include "UObject/StrongObjectPtr.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneWindowRefinement.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionScene.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneResponseCalibration.h"
class ULevelSequence;
class ULevelSequencePlayer;
class UMovieSceneSkeletalAnimationSection;
class UAnimSequence;
class USkeletalMesh;
class FJsonObject;
class FJsonValue;
namespace UE::UAI::AssetEdit
{
struct FIssue;
}
namespace UE::UAI::BoneAuthoring::Output
{
struct FSampleGrid;
struct FObjectTracks;
struct FPlayedPhysics;
struct FPlayedRelations;
}
namespace UE::UAI::BoneAuthoring::Diagnostics { struct FSnapshot; }
namespace UE::UAI::BoneAuthoring::Preview
{
struct FNativeTrack
{
	FName Name;
	TArray<FVector3f> Positions, Scales;
	TArray<FQuat4f> Rotations;
	FJointFrame Joint;
	TArray<uint16> Owned; // joint-coordinate ownership at each persistent output sample
};
struct FWatch
{
	FName Bone, Channel;
	Input::FGoalSpec Goal;
	FTransform Anchor = FTransform::Identity;
	Input::FReference Reference;
	uint8 Axes = 7;
	FVector4d Desired = FVector4d(0, 0, 0, 0);
	FString Action;
	TOptional<FTransform> ConfirmedAtSample;
	FTransform SavedBoneWorld = FTransform::Identity, TrackBoneWorld = FTransform::Identity;
	TArray<TPair<double, double>> SolveErrors; // native seconds and channel errors at the bracketing model samples
};
/** Native sample grid and accepted local transforms. The window begins at Samples[0] and has one more key than
 * intervals. */
struct FJointTangent
{
	int32 Track = INDEX_NONE;
	EJointComponent Component = EJointComponent::Count;
	// Accepted joint chart value at this exact time: scalar in X, or quaternion XYZW.
	FVector4d Value = FVector4d(0, 0, 0, 0);
	FVector Left = FVector::ZeroVector, Right = FVector::ZeroVector;
	uint8 Sides = 0;
	const TCHAR* CurveConstruction = TEXT("recorded_sides");
};
struct FRateReadback
{
	int32 Source = INDEX_NONE;
	bool Left = false, Covered = true;
	FVector Desired = FVector::ZeroVector, Actual = FVector::ZeroVector;
	double AlongError = 0., Lateral = 0., Tolerance = 0.;
	TOptional<double> AlongMaximum;
};
struct FVelocityKey
{
	Input::FRational At;
	TArray<FJointTangent> Tangents;
	TArray<FRateReadback> Targets;
	TArray<FString> Issues;
	int32 LeftEquations = 0, RightEquations = 0, LeftRank = 0, RightRank = 0;
	int32 ImpactSource = INDEX_NONE;
	bool Impact = false;
};
struct FPlaybackGoal
{
	FName Bone, ReferenceBone, Channel;
	FString AuthoredReference;
	FTransform Anchor = FTransform::Identity, ReferenceAnchor = FTransform::Identity;
	uint8 Axes = 7;
};
struct FPlaybackSample
{
	int32 Window = INDEX_NONE, Witness = INDEX_NONE, Goal = INDEX_NONE;
	Input::FRational Neighbor;
	bool AuthoredReferenceActive = false;
	FTransform Component, OtherComponent, Reference, OtherReference;
};
struct FResponseWindow
{
	FName Bone, Parent, Segment;
	EJointComponent Component = EJointComponent::Angle;
	int Axis = 0, Steps = 0;
	Input::FTimeWindow Measured, Authored;
	Source::FResponse Spec;
	Solve::Follow::EResponseStatus Status = Solve::Follow::EResponseStatus::Inactive;
	FJointCoordinates RestBegin, RestEnd;
	double Stiffness = 0., MinH = 0., MaxH = 0., Mass = 0., BaseDamping = 0., K = 0., AddedDamping = 0.;
	double PoleRealA = 0., PoleRealB = 0., PoleImag = 0.;
	bool ParentKnown = false, RestKnown = false, BaseDampingMeasured = false, MovingParent = false, MovingRest = false,
	     Tracked = false, Contact = false;
};
// Each tolerance comes from the accepted side's hard equality, in the contact's own axes.
struct FPublicationContact
{
	int32 Series = INDEX_NONE;
	TArray<FString> Source;
	TArray<double> PointTolerances;
};
struct FPreviewCoverage
{
	Input::FTimeWindow Support;
	FString Expansion;
	int32 CompressedTimes=0,SolvingBones=0,UpdatedBones=0;
	int32 AcceptedImprovements=0,UnmeasuredSurfaces=0;
	int32 ReusedPairs=0;
	bool ExistingProfile=false;
	double MaxHard=0.;
	bool SoftMeasured=false;
	bool Compressed=false;
};
struct FNativeClip
{
	FString Alias;
	FString Solver;
	TSharedPtr<FJsonObject> CurveReach; // pre-compression, conditional on solved endpoints and lengths
	TArray<TSharedPtr<FJsonValue>> TransformPassages; // post-handoff target times, before IK error
	TOptional<FPreviewCoverage> PreviewCoverage;
	FGuid Binding;
	TArray<FGuid> TrackBindings;
	TWeakObjectPtr<USkeletalMesh> Mesh;
	FFrameRate Rate;
	Input::FTimeWindow Window;
	TRange<FFrameNumber> Ticks;
	TArray<FNativeTrack> Tracks;
	TArray<FVelocityKey> VelocityKeys;
	TArray<FResponseWindow> ResponseWindows;
	TSharedPtr<FJsonObject> PhysicalReport;
	TSharedPtr<Output::FObjectTracks> Objects;
	TSharedPtr<Output::FPlayedPhysics> PlayedPhysics;
	TSharedPtr<Output::FPlayedRelations> PlayedRelations;
	TSharedPtr<Readback::FContext> MotionReadback; // selected persistent output only
	TSharedPtr<Diagnostics::FSnapshot> MotionAnalysis;
	TArray<FPublicationContact> PublicationContacts;
	FFrameRate ContactTickRate;
	Input::FRational NativeStart;
	TMap<int32, FPlaybackGoal> PlaybackGoals;
	TArray<FPlaybackSample> PlaybackSamples;
	int32 PlaybackLocalReads = 0;
	double PlaybackMeasureMs = 0.;
	TArray<Trajectory::FWindowResult> Windows;
	TOptional<Input::FRational> FirstUnavailableFollowCost;
	TMap<Input::FRational, Collision::FRecoveryResult> CollisionSamples;
	TArray<Collision::FHandObservation> HandObservations;
	bool AutoAvoidance=false;
	TOptional<double> TargetContactGapCm;
	TMap<Input::FRational, TArray<Collision::FContactGap>> TargetContactSamples;
	TArray<Collision::FGeometryReadback> CollisionPlayback;
	TArray<Collision::FIntervalResult> CollisionRanges;
	TOptional<Input::FTimeWindow> CollisionSampledRange;
	FString CollisionCoverage;
	TMap<double, Input::FRational> CollisionTimes;
	double CollisionPrepareMs = 0., CollisionReadbackMs = 0.;
	int CollisionSceneQueries = 0, CollisionPairQueries = 0;
	int64 CollisionVertexUpdates = 0;
	int32 WindowFrames = 0, WindowEvaluations = 0, WindowJacobians = 0, WindowJacobianReuses = 0,
	      CurveReferenceReads = 0, CurveReferenceReuses = 0;
	TArray<FString> RateSources;
	int32 VelocityGroups = 0, VelocityFactors = 0, ImpactProbes = 0;
	double VelocityMs = 0.;
	TArray<FString> ReplacedSources;
	TMap<double, TArray<FWatch>> Watch; // exact native tick from the same resolved FFrameTime
	TMap<FString, FGuid> ExternalIds;
	double SolveMs = 0, WriteMs = 0;
	struct FProjectionPeak
	{
		FName Bone;
		double Value = 0., Seconds = 0.;
	};
	TMap<FString, FProjectionPeak> Projection;
	struct FUntouched
	{
		FName Bone;
		FTransform Native;
	};
	TMap<double, FUntouched> Untouched; // one native local witness per observed model key
	int32 SolvedSamples = 0, TrackCount = 0, ConfirmedReads = 0, MaxVariables = 0, FK = 0, Iterations = 0;
};
struct FCapture
{
	TArray<FNativeClip> Clips;
	TMap<FString, TStrongObjectPtr<UAnimSequence>> Playback;
	TSet<FGuid> AnimatedBindings;
	int32 Seeks = 0, AdditionalSeeks = 0;
	double FreezeMs = 0, AdditionalSeekMs = 0.;
	TMap<TPair<USkeletalMesh *, FName>, int32> Vertices;
	bool Observe(ULevelSequencePlayer &Player, FFrameTime Tick, FJsonObject &Frame, AssetEdit::FIssue &Issue);
};
/** Sampling and installation are separate so a native output owner can consume the identical accepted tracks. */
bool Sample(ULevelSequence &Source, const FJsonObject &Document, TConstArrayView<FFrameTime> Ticks, FCapture &Out,
            AssetEdit::FIssue &Issue, const TMap<FString, Output::FSampleGrid> *Outputs = nullptr);
struct FReferenceView
{
	FString Alias;
	FName Bone;
	Input::FRational At;
	FJsonObject& Report;
};
bool InspectReference(ULevelSequence& Source, const FJsonObject& Document, FReferenceView& View, AssetEdit::FIssue& Issue);
void MeasureNativeWindows(FCapture& Data,const TMap<FString,UAnimSequence*>& Movies);
bool Install(ULevelSequence &Isolated, FCapture &Data, AssetEdit::FIssue &Issue);
/** Substitute an existing animation on a transient copy for capture. Never write the asset or its draft. */
ULevelSequence* PreviewSaved(ULevelSequence& Sequence, const FString& Alias, const FString& Path, AssetEdit::FIssue& Issue,
                              FGuid* OutBinding = nullptr, UMovieSceneSkeletalAnimationSection** OutSection = nullptr);

/** Per-clip active anchors for capture. An offset is in the controlled bone's frame.
 * Space is determined by the goal reference, not by the existence of an offset. */
struct FActiveAnchor
{
	FName Bone;
	FVector Offset;
	bool bLocal = false;
	TBitArray<> Samples;
};
struct FActiveControls
{
	FGuid Binding;
	FString Alias;
	TArray<FActiveAnchor> Anchors;
};
bool CollectActiveControls(ULevelSequence& Sequence, const FJsonObject& Document, const FString& SavedAlias,
                           const UMovieSceneSkeletalAnimationSection* SavedSection, TConstArrayView<FFrameTime> Ticks,
                           TArray<FActiveControls>& Out, AssetEdit::FIssue& Issue);
void CollectDraftControls(const FCapture& Preview, TConstArrayView<FFrameTime> Ticks, TArray<FActiveControls>& Out);
bool WriteTracks(UAnimSequence &Animation, const FNativeClip &Clip, AssetEdit::FIssue &Issue);
} // namespace UE::UAI::BoneAuthoring::Preview
