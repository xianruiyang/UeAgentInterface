#pragma once
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneGoalTracking.h"
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentActiveMotion.h"

namespace UE::UAI::BoneAuthoring::Solve::Follow
{
struct FAccepted
{
	Input::FRational Time;
	FTransform Component = FTransform::Identity;
	TArray<FJointCoordinates> Local;
	TMap<int32, FTransform> World;
	TMap<FRuleScalar,FVector> Rates;
	TMap<int32,Motion::FBodyMotion> BodyRates;
};
struct FHistory
{
	TOptional<FAccepted> Before, Previous, MeasuredEntry;
	// The final chord lives in the next copy of sequence world only
	// for an explicitly cyclic trajectory with editable prior support.
	TOptional<FTransform> Period;
	/** MeasuredEntry and Before are the endpoints of the measured native velocity at entry.
	 * Previous also contains any accepted initial IK correction, which is not an impulse. */
	void Push(FAccepted Accepted);
};
struct FParameters
{
	TArray<FRuleScalar> Authored;
	TMap<FRuleScalar, FJointCoordinates> Rest;
	TMap<FRuleScalar, FJointCoordinates> DriveTargets;
	TMap<FRuleScalar, FVector> ContinuousRestRates; // measured local tangent, cm/s, rad/s or log scale/s
	TMap<FRuleScalar, FJointCoordinates> ModelPrediction;
	TMap<FRuleScalar, double> GravityScale;
	FVector GravityWorld = FVector::ZeroVector;
	double ParentDrag = 6., MarginOmega = 16., DefaultGravityScale = 0.;
};
struct FStatistics
{
	int32 Group = INDEX_NONE, Variables = 0, Points = 0, MissingParent = 0, MarginRows = 0, MarginFactors = 0,
	      RestProjections = 0, Evaluations = 0, Jacobians = 0, FK = 0, Rows = 0, Iterations = 0;
	TArray<FName> MissingParentBones;
	TMap<FRuleScalar, FJointCoordinates> ResponseRest;
	double Before = 0., After = 0., Milliseconds = 0.;
};
double Difference(const FVariable &Column, const FJointCoordinates &Value, const FJointCoordinates &Base,
                  double Length);
bool PreviousParentPoint(const FAccepted &Previous, int Parent, const FVector &WorldPoint, FVector &OnParent);
bool PrepareResponseMetric(const Hard::FPlan &Plan, FGoalPose &At, const Tracking::FSettings &Settings,
                           const FGoalEvaluation &Material, Tracking::FGroupMetric &Metric, AssetEdit::FIssue &Issue);
bool Capture(FGoalPose &Pose, const FTransform &Component, Input::FRational At, TConstArrayView<int32> Bones,
             FAccepted &Out, AssetEdit::FIssue &Issue);
void SeedInfluence(const FConstraintProgram &Program, const FGoalPose &Native, const FTransform &Component,
                   const Tracking::FSettings &Settings, const FParameters &Params, const FHistory &History,
                   FInfluenceInputs &Out);
bool Seed(const Hard::FPlan &Plan, FGoalPose &Pose, const Tracking::FSettings &Settings, const FHistory &History,
          AssetEdit::FIssue &Issue);
// One adjacent pair of chords. Poses and plans belong to this immutable
// observation page; the history must not outlive it or cross a material group.
struct FChordHistory
{
	struct FAnchor
	{
		int32 Bone;
		FVector Local,Parent;
		bool HasParent,NumericParent;
	};
	const FGoalPose* Pose=nullptr;
	const FInfluenceGraph* Graph=nullptr;
	FTransform Component=FTransform::Identity;
	int32 Group=INDEX_NONE;
	TArray<FAnchor> Anchors;
	TArray<FGoalRow> Rows;
	// Same graph and material anchors, but at the unperturbed *end*
	// of this chord. Never confuse this pose with the earlier one above.
	const FGoalPose* MetricSource=nullptr;
	FTransform MetricComponent=FTransform::Identity;
	TArray<FGoalRow> MetricRows;
};
// Optional earlier-time derivatives in the same local coordinate map as
// the endpoint. A trajectory scatters each side through its own support.
struct FHistoryJacobian
{
	// Optional trajectory consumer. Inputs are the actual measured
	// derivatives, including the current and previous parent anchors.
	// A declined triplet is expanded by the original scalar path.
	struct FPointInput
	{
		const FGoalRow& End;
		const FGoalRow* Parent;
		const FGoalRow* Prior;
		const FGoalRow* PriorParent;
		const FGoalRow* Earlier;
		const FTransform* OldFrame;
		const FTransform* NewFrame;
		double Weight,Travel,MaterialWeight;
	};
	TFunction<bool(int32,const FPointInput&)> Point;
	int64 ScalarPoints=0;
	// Consumed by the immediately following preference at the same pose.
	Tracking::FMaterialBasis Endpoint;
	int32 MaterialReuse = 0, HistoryParentsSkipped = 0;
	int32 NumericMaterial=0, HistoryReuse=0;
	int64 PackedPoints=0, SeparatePoints=0;
	int64 PriorPoints=0, PriorReuse=0;
	const FGoalPose* MetricSource=nullptr;
	FChordHistory* Chord=nullptr;
	struct FRow
	{
		Hard::FSparse Previous, Before, RateEnd;
		// A material point owns three consecutive component slices in its
		// first row. Scalar and unusually large rows keep their own arrays.
		int8 Axis=INDEX_NONE;
		bool JoinedSupports=false;
	};
	struct FTerms
	{
		TConstArrayView<Hard::FCoefficient> Previous, Before, RateEnd;
		bool JoinedSupports=false;
	};
	FTerms Terms(int32 Id) const
	{
		const auto& Row=Rows[Id];
		if (Row.Axis==INDEX_NONE) return {Row.Previous,Row.Before,Row.RateEnd,Row.JoinedSupports};
		const auto& Owner=Rows[Id-Row.Axis];
		auto Slice=[&](const Hard::FSparse& Storage) -> TConstArrayView<Hard::FCoefficient> {
			if (Storage.IsEmpty()) return {};
			const int32 Size=Storage.Num()/3;
			return MakeArrayView(Storage.GetData()+Row.Axis*Size,Size);
		};
		return {Slice(Owner.Previous),Slice(Owner.Before),Slice(Owner.RateEnd),Row.JoinedSupports};
	}
	TArray<int32> Inertia;
	struct FMaterial { int First,Bone; FVector At; double Weight; };
	TArray<FMaterial> Materials;
	const FGoalPose* Previous=nullptr;
	const FGoalPose* Before=nullptr;
	const FGoalPose* RateEnd=nullptr;
	TArray<FRow> Rows;
};
Tracking::FConstrainedObjective Preference(const Hard::FPlan &Plan, const Tracking::FSettings &Settings,
                                           const FParameters &Parameters, const FHistory &History,
                                           TArray<FStatistics> &Statistics,FHistoryJacobian* HistoryTerms=nullptr);
/** Minimize E_F using the accepted previous state and actual elapsed time, under Track's original hard and channel
 * bounds. */
bool Optimize(Tracking::FResult &Tracking, FGoalPose &Pose, const Tracking::FSettings &Settings,
              const FParameters &Parameters, const FHistory &History, TArray<FStatistics> &Stats,
              AssetEdit::FIssue &Issue, TConstArrayView<Tracking::FContinuingTarget> PriorOffsets = {},
              Tracking::FProbeFollowTrials* ProbeFollow = nullptr);
} // namespace UE::UAI::BoneAuthoring::Solve::Follow
