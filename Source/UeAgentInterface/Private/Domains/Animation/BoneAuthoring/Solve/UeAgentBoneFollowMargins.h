#pragma once
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneFollow.h"

namespace UE::UAI::BoneAuthoring::Solve::Follow
{
struct FMargin
{
	FRuleScalar Axis;
	int32 Rule = INDEX_NONE;
	double Target = 0., Floor = 0., Scale = 1.;
};
bool PrepareMargins(const Hard::FPlan &Plan, const Tracking::FGroupMetric &Metric, FGoalPose &Pose,
                    const Hard::FEvaluation &Hard, const Tracking::FSettings &Settings, TArray<double> &RestDelta,
                    TArray<FMargin> &Margins, FStatistics &Stats, AssetEdit::FIssue &Issue, bool bSinglePose);
bool MarginResiduals(const Hard::FPlan &Plan, const FGoalPose &Pose, const Hard::FEvaluation &Hard,
                     TConstArrayView<FMargin> Margins, double Coefficient, bool Derivatives,
                     TArray<Tracking::FResidual> &Out);

} // namespace UE::UAI::BoneAuthoring::Solve::Follow
