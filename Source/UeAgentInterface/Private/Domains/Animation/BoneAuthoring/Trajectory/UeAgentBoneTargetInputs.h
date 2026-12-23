#pragma once
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneGoalSystem.h"
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentActiveMotion.h"

namespace UE::UAI::BoneAuthoring::Trajectory
{
struct FRetainedGoalChange
{
	Input::FRational At;
	bool Left=false;
	int32 Compared=0,ChangedTarget=0,Version=0;
	double Before=0.,After=0.;
};
struct FNativeRemainder
{
	int32 Bone = INDEX_NONE;
	FPoseResidual Difference;
};
/** The frozen snapshot can contain a selected tree. Names map its native rows onto the full constraint tree once. */
struct FNativeLayout
{
	const FConstraintProgram *Program = nullptr;
	const Input::FFrozenBinding *Binding = nullptr;
	TArray<int32> ToProgram;
	bool Bind(const FConstraintProgram &P, const Input::FFrozenBinding &In, AssetEdit::FIssue &Issue);
	bool Read(const Input::FFrozenPose &Source, Solve::FGoalPose &Pose, TArray<FNativeRemainder> &Remainders,
	          AssetEdit::FIssue &Issue) const;
};
struct FTargetTrack
{
	Solve::FGoal Goal;
	Input::FReference Reference;
	const Models::FCandidate *Path = nullptr;
	const Models::FCandidate *Timing = nullptr;
	const Input::FInputSnapshot *Snapshot = nullptr;
	/** Curves and immutable snapshot outlive this view. A candidate-side reference holds a program index, never a
	 * frozen bone pose. */
	bool Bind(const FNativeLayout &Native, const Input::FInputSnapshot &Input, const FTransform &BoneAnchor,
	          const Input::FReference &Reference, const Input::FGoalSpec &Spec, const Models::FCandidate &Path, const Models::FCandidate &Timing,
	          double Weight, AssetEdit::FIssue &Issue);
	Motion::ETargetState Sample(Input::FRational At, bool Left, Solve::FGoalSample &Out,
	                            AssetEdit::FIssue &Issue) const;
};
} // namespace UE::UAI::BoneAuthoring::Trajectory
