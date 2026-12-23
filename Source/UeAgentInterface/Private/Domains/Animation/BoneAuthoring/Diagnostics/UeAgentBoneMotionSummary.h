#pragma once
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneMotionAnalysis.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Diagnostics
{
struct FGoalInputs;
using Input::FRational;
using Input::FTimeWindow;
using FJsonRows = TArray<TSharedPtr<FJsonValue>>;

struct FFocus
{
	FName Bone, Component;
	TOptional<FRational> At;
	bool Local = false;
	bool Includes(FTimeWindow W) const { return !At || (W.Begin <= *At && *At <= W.End); }
};
struct FPeak
{
	double Size = -1.;
	FRational Begin, End;
	FString Source;
	FName Bone;
	int32 Index = INDEX_NONE;
	bool Record(double Value, FRational A, FRational B, const Readback::FSeries& S, int32 Key = INDEX_NONE);
	TSharedRef<FJsonObject> Describe(double Fps) const;
};
struct FMotionStats
{
	FPeak Speed, Reversal, Pause, Change, Excursion;
	double Step = 0.;
	int32 Intervals = 0, Unknown = 0, Reversals = 0, Pauses = 0;
	void Observe(const Readback::FSeries& S, const Readback::FValues& Values, const FFocus& Focus, bool Keys);
	void Write(FJsonObject& Out, const TCHAR* Label, double Fps, bool Keys) const;
};
struct FLayerStats
{
	FMotionStats Authored, Target, Candidate, Native;
	FPeak PlannedPeak, KeyToTarget, TargetToCandidate, CandidateToNative, TargetToNative;
	FPeak TargetToLock;
	FString LockSource;
	// Exact same endpoints as the largest timed author-key chord. Different from a layer's own grid peak.
	TOptional<double> AtAuthorPeak[3];
	int32 ComparedKeys = 0, CandidateSamples = 0, NativeSamples = 0, GridPoints = 0;
	TSharedPtr<FJsonObject> MatchedLoss;
};
struct FSnapshot
{
	FFrameRate Display;
	TSharedRef<FJsonObject> Summary = MakeShared<FJsonObject>();
	TSharedPtr<FGoalInputs> Inputs;
	FLayerStats Channels[8]; // exact position, orientation, scale, direction, axis range, distance, camera XY, axis point
	bool Sent = false;
	void Write(FJsonObject& Report) const;
};
void DescribeRoles(const FConstraintProgram& Program, const Models::FFollowProfile& Follow, FTimeWindow Whole,
                   TConstArrayView<FActionView> Actions, TConstArrayView<Input::FRetainedComponent> Retained,
                   TConstArrayView<Solve::Hard::FContact> Contacts, const FFocus& Focus,
                   const Preview::FNativeClip* Clip, FSnapshot& Snapshot);
void AnalyzeActions(TConstArrayView<FActionView> Actions, const FFocus& Focus, FSnapshot& Snapshot);
void DraftGeometry(const FConstraintProgram& Program, TConstArrayView<FActionView> Actions,
                   TConstArrayView<Solve::Hard::FContact> Contacts, const FFocus& Focus, FSnapshot& Snapshot);
} // namespace UE::UAI::BoneAuthoring::Diagnostics
