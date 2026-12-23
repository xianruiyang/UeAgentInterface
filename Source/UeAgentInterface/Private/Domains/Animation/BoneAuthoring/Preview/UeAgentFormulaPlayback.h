#pragma once

#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneFollowProfile.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneTargetInputs.h"

namespace UE::UAI::BoneAuthoring::Preview
{
// One accepted history per binding. A witness influences following samples,
// but only the requested native grid is ever written.
class FFormulaPlayback
{
public:
	explicit FFormulaPlayback(const Trajectory::FNativeLayout& Layout, TOptional<FTransform> Cycle);
	bool Step(Solve::Hard::FFrame& Frame, const Input::FFrozenPose& Native,
	          TArray<Solve::FGoal> Goals, TConstArrayView<Solve::FGoalSample> Samples,
	          Models::FFollowProfile& Follow, Models::FBatch& Batch, FNativeClip& Clip,
	          bool Emit, AssetEdit::FIssue& Issue);
	const Solve::Follow::FAccepted& Accepted() const { return History.Previous.GetValue(); }
	const Solve::Follow::FAccepted* AcceptedAt(Input::FRational Time) const
	{
		if (History.Previous && History.Previous->Time == Time) return &History.Previous.GetValue();
		return History.Before && History.Before->Time == Time ? &History.Before.GetValue() : nullptr;
	}
	const Solve::Follow::FAccepted* Before() const { return History.Before ? &History.Before.GetValue() : nullptr; }
	int32 DirectSamples() const { return LocalSamples; }
	void MarkPeriodic(const Solve::FGoal& Goal);
	Solve::Tracking::FCurveGuide CorrectionGuide;

private:
	const Trajectory::FNativeLayout& Layout;
	Solve::FGoalPose Pose;
	Solve::Follow::FHistory History;
	TArray<int32> Bones;
	TArray<uint16> Owned;
	int32 LocalSamples = 0;
	TOptional<FTransform> Period;
	TArray<Solve::Follow::FAccepted> Opening;
	TMap<int32, uint8> PeriodicChannels;
	void FitSeam(const Solve::Hard::FPlan& Plan, const FNativeClip& Clip, Solve::Hard::FEvaluation& Checked, bool Direct);
};
}
