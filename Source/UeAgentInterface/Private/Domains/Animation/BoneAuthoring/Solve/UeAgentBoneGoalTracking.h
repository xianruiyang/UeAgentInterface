#pragma once
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentHardDomain.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneResponseCalibration.h"
namespace UE::UAI::BoneAuthoring::Solve::Follow
{
struct FAccepted;
}
namespace UE::UAI::BoneAuthoring::Solve::Tracking
{
struct FGroupMetric;
struct FResidual;
// Absolute channel in the parent's frame, including root/component conversion.
// This only proposes a local transform. Ownership and constraints belong to the caller.
bool SetParentChannel(const FGoal& Goal, int32 Parent, const FVector4d& Value, const FTransform& Reference,
                      const FTransform& Component, FGoalPose& Pose, FTransform& Local);
struct FSettings
{
	double Seconds = 1. / 60., Omega = 16., Zeta = .8, LocalInertia = .04, DefaultStiffness = .5;
	TMap<FRuleScalar, double> Stiffness;
	TSharedPtr<TMap<FRuleScalar, Follow::FResponseSetting>> Responses;
	const Follow::FAccepted *ResponseHistory = nullptr; // borrowed only while the step or window owns its evaluation
	double ResponseParentDrag = 0.;
	int32 Iterations = 6;
	Hard::FBudget HardBudget;
	TFunction<bool(FGoalPose &)> PreserveMeasuredGeometry;
	TFunction<void(FGoalPose&, const FGroupMetric&, TArray<Hard::FLinearRow>&)> ContactStepRows;
	// Only stationary soft channels supporting a measured, actively loaded contact have an offset.
	TMap<int32, FVector> ContactSupportOffsets;
	TFunction<void(FGoalPose&, int32, bool, TArray<FResidual>&)> ContactResiduals;
	bool ContactResidualsReadOnly = false;
	// The complete window can prove some reference frames carry no
	// material or declared load. Local kinematic terms remain active.
	const TBitArray<>* KinematicOnly=nullptr;
	TFunction<bool(FGoalPose&, int32, bool&)> AdvanceMeasuredContact;
	TFunction<int()> ContactCutVersion;
};
struct FMaterialPoint
{
	FGoal Anchor;
	int32 Layout = INDEX_NONE;
	double Weight = 0.;
};
struct FGroupMetric
{
	int32 Group = INDEX_NONE, CoordinateCount = 0;
	TArray<int32> Columns, Bones;
	TMap<int32, int32> LocalColumn;
	TArray<FMaterialPoint> Points;
	TArray<FGoalColumns> Layouts;
	TArray<double> Inertia, StepMetric;              // row-major in Columns; frozen at the accepted hard reference
	TMap<int32, Follow::FResponseAxis> ResponseAxes; // global variable id in this group's normalized chart
	bool ResponseMeasured = false;
	int32 MetricFK = 0;
	bool Prepared = false; // material-point work is deferred for an already satisfied or empty target set
};
// One local linearization, consumed immediately by the follow objective.
// Requesting this basis selects the window calculation (no local StepMetric).
// The native FK may differ from the local chart after a margin probe.
struct FMaterialBasis
{
	TArray<FGoalRow> Rows;
	// Only the owner of this interval borrows the result of the full
	// native +/- stencil. It never survives to the next measured pose.
	TSharedPtr<FGoalPose> AfterProbes;
	TArray<FJointCoordinates> Chart;
	TArray<FTransform> Component;
	TBitArray<> Used;
};
bool BuildMetric(const Hard::FPlan &Plan, int32 Group, FGoalPose &Pose, const FSettings &Settings, FGroupMetric &Out,
                 AssetEdit::FIssue &Issue, FMaterialBasis *Material = nullptr);
bool RefreshMetric(const Hard::FPlan &Plan, FGoalPose &Pose, const FSettings &Settings, FGroupMetric &Metric,
                   AssetEdit::FIssue &Issue, FMaterialBasis *Material = nullptr);
bool EvaluatePoints(const Hard::FPlan &Plan, const FGroupMetric &Metric, FGoalPose &Pose, bool Derivatives,
                    FGoalEvaluation &Out, AssetEdit::FIssue &Issue);
struct FChannel
{
	int32 Goal = INDEX_NONE, Group = INDEX_NONE;
	bool Reached = false;
	FVector4d Desired = FVector4d(0, 0, 0, 0), Actual = FVector4d(0, 0, 0, 0);
	FVector DisplayError = FVector::ZeroVector;
	double Error = 0., Tolerance = 0.;
	// Error and tolerance use cm, degrees or log-ratio. Scale DisplayError is percent.
	TArray<int32> RelevantHardRows;
	TOptional<double> CertifiedMinErrorCm;
	TArray<FString> ReachSource;
};
struct FStats
{
	int Group = INDEX_NONE, Variables = 0, Goals = 0, HardRows = 0, Iterations = 0, Trials = 0, Projections = 0,
	    Probes = 0, Changes = 0, Factors = 0, FactorReuses = 0, FK = 0;
	int HardRejected = 0, MeritRejected = 0, SurfaceRejected = 0;
	double Milliseconds = 0., SecondaryBefore = 0., SecondaryAfter = 0.;
	bool SecondaryUnavailable = false;
};
struct FResult
{
	const Hard::FPlan *Plan = nullptr; // immutable graph and samples describe this frame only
	Hard::EStatus Status = Hard::EStatus::InvalidInput;
	Hard::FEvaluation Hard;
	int32 ContactCorrections = 0;
	TArray<FGoalSample> Samples;
	TArray<FChannel> Channels;
	TArray<FGroupMetric> Metrics;
	TArray<FStats> Groups;
};
struct FResidual
{
	double Value = 0.;
	Hard::FSparse Jacobian;
}; // derivative per normalized pose increment; global variable ids of this group
using FObjective = TFunction<bool(const FGroupMetric &, FGoalPose &, bool, TArray<FResidual> &, AssetEdit::FIssue &)>;
using FConstrainedObjective = TFunction<bool(const FGroupMetric &, FGoalPose &, const Hard::FEvaluation &, bool,
                                             TArray<FResidual> &, AssetEdit::FIssue &)>;
// A measured dwell only resists lateral movement around a chain chord.
// It never owns a channel or creates a hard contact.
struct FCurveDwell
{
	int32 Bone = INDEX_NONE;
	FVector Point = FVector::ZeroVector, Tangent = FVector::ZeroVector;
	double Weight = 0.;
};
struct FCurveGuide
{
	TArray<TOptional<FVector>> Errors;
	TArray<int32> FramePositions; // active authored samples, before contact rows
	TArray<int32> AutoFrameTurns; // rigid rotations without an explicit orientation weight
	TMap<int32,FVector> Internal; // radians in the joint's own coordinate chart
	TArray<FCurveDwell> Dwells;
	bool Pilot = false;
};
/** Restore nonlinear equality rows on a curve prediction or on one tangent step. */
bool ConstrainCurve(const Hard::FPlan& Plan, FGoalPose& Pose, const FSettings& Settings,
                    Hard::FEvaluation& Checked, int32& FK, bool Prediction);
/** Refine a feasible free-motion prediction in the observable joint coordinates of the active curves. */
bool TrackCurves(const Hard::FPlan& Plan, TConstArrayView<FGoalSample> Samples, FGoalPose& Pose,
	const FSettings& Settings, Hard::FEvaluation& Checked, int32& Iterations, int32& FK,
	const FCurveGuide& Guide, bool HasHistory);
/** Recover hard feasibility once, then track every active channel. Returns the actual accepted pose in Candidate. */
bool Track(const Hard::FPlan &Plan, TConstArrayView<FGoalSample> Active, FGoalPose &Candidate,
           const FSettings &Settings, FResult &Out, AssetEdit::FIssue &Issue,
           TConstArrayView<TArray<FJointCoordinates>> RecoverySeeds = {});
/** Minimize weighted tracking and caller-defined pose residuals within the original hard program. */
bool Refine(FResult &State, FGoalPose &Candidate, const FSettings &Settings, const FObjective &Objective,
            AssetEdit::FIssue &Issue);
bool Refine(FResult &State, FGoalPose &Candidate, const FSettings &Settings, const FConstrainedObjective &Objective,
            AssetEdit::FIssue &Issue);
/** Relative tracking offset for the axes continuing from the preceding accepted pose (cm, radians or log scale). */
struct FContinuingTarget
{
	FVector Offset = FVector::ZeroVector;
	uint8 Axes = 0;
};
struct FProbeFollowTrials
{
	int Candidates = 0;
};
// Only FirstHit's prepared Follow objective can measure a value without consuming the geometry verdicts.
bool Refine(FResult &State, FGoalPose &Candidate, const FSettings &Settings, const FConstrainedObjective &Objective,
            AssetEdit::FIssue &Issue, TConstArrayView<FContinuingTarget> PriorOffsets,
            FProbeFollowTrials* ProbeFollow = nullptr);

} // namespace UE::UAI::BoneAuthoring::Solve::Tracking
