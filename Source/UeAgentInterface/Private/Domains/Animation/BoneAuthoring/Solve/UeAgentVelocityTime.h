#pragma once
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneVelocity.h"
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentActiveMotion.h"
namespace UE::UAI::BoneAuthoring::Solve::Velocity
{
struct FDriving
{
	double Seconds = 0.; // signed interval to the measured sample on this side
	FTransform Component = FTransform::Identity;
	TMap<int32, FJointCoordinates> NativeLocal; // only the required keep_native bones
	TMap<int32, double> Signals;
	TMap<int32, FTransform> References; // graph goal id, absent means unavailable for an external reference
};
/** A measured instantaneous rate from a native one-sided interval. Units are world cm, radians and log ratios. */
Motion::FBodyMotion Body(const FTransform &At, const FTransform &Side, double Seconds);
Motion::FBodyMotion Anchor(const Motion::FBodyMotion &Body, const FTransform &Local);
FTransform Advance(const Motion::FBodyMotion &Body, double Seconds);
struct FObservation
{
	Hard::FEvaluation Hard;
	FGoalEvaluation Goals;
	FTemporal Time;
};
/** Reuses the current graph, substitutes only measured time-dependent values, and restores the actual candidate. */
bool Observe(Hard::FPlan &Plan, FGoalPose &Pose, TConstArrayView<FGoalSample> Samples, const FDriving *Side,
             FObservation &Out, AssetEdit::FIssue &Issue);
/** Fixed-coordinate native drive of material points. Component SRT is applied after skin-bone SRT. */
bool MaterialDrive(Hard::FPlan& Plan,FGoalPose& Pose,const FDriving& Drive,TConstArrayView<TPair<int,FVector>> Points,
                   TArray<FVector>& CmS,AssetEdit::FIssue& Issue);
/** Computes actual world body tangents including native/scene drive and the accepted joint rate. */
bool Bodies(Hard::FPlan &P, FGoalPose &Q, const FDriving *Drive, const TMap<FRuleScalar, FVector> &Rates,
            TConstArrayView<int32> Bones, TMap<int32, Motion::FBodyMotion> &Out, AssetEdit::FIssue &I);
} // namespace UE::UAI::BoneAuthoring::Solve::Velocity
