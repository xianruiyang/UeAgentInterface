#pragma once
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneVelocity.h"

namespace UE::UAI::BoneAuthoring::Collision
{
class FContactFrame;
// First variation of a measured unsigned contour. Shape gradients
// are tied to the two posed vertex sets, independent of the solver's
// current column layout or interpolation support.
struct FContourGradient
{
	struct FAnchorLoad
	{
		FName Bone;
		FVector Translation=FVector::ZeroVector;
		FVector Linear[3]={FVector::ZeroVector,FVector::ZeroVector,FVector::ZeroVector};
	};
	TArray<FAnchorLoad> Loads;
	double UnresolvedCm=0.;
};
// Both sides refer to the same observation. A frozen surface contributes explicit world motion only.
struct FObservedPair
{
	FPairSample Sample;
	double GeometryTolerance = 0.;
	FIntPoint ScenePair{INDEX_NONE, INDEX_NONE};
	bool OutsideSurvey = false;
	FRegionRef Shapes[2];
	bool Candidate[2] = {};
	// World relative velocity of the selected material witness when the caller has an accepted side.
	TFunction<TOptional<FVector>(const FWitness &)> RelativeVelocity;
	TSharedPtr<const FContourGradient> Contour;
};
void MeasureContour(FObservedPair& Pair,const FRegionPose& A,const FRegionPose& B);
bool ContourColumns(const Solve::Hard::FPlan& Plan,Solve::FGoalPose& Pose,const FContourGradient& Contour,
                    Solve::Hard::FSparse& Out,AssetEdit::FIssue& Issue);
struct FColumn
{
	int Variable = INDEX_NONE;
	FVector Relative = FVector::ZeroVector;
};
bool RelativeColumns(const Solve::Hard::FPlan &Plan, Solve::FGoalPose &Pose, const FObservedPair &Pair,
                     const FWitness &Witness, TArray<FColumn> &Out, AssetEdit::FIssue &Issue,
                     const FTransform* ComponentWorld = nullptr);
using FObserve = TFunctionRef<bool(Solve::FGoalPose &, TArray<FObservedPair> &, AssetEdit::FIssue &)>;
struct FRejectMeasured
{
	TFunctionRef<bool(const FObservedPair&)> Worse;
	TFunctionRef<TOptional<double>(FIntPoint)> CompleteBaseline;
	FIntPoint Proven{INDEX_NONE, INDEX_NONE};
	int Checks = 0, SameSix = 0;
	double Seconds = 0.;
	bool Audit = false, Checked = false, Agrees = false;
	double FullSeconds = 0., CheckedSeconds = 0.;
};
using FObservePairs = TFunction<bool(Solve::FGoalPose &, TConstArrayView<FIntPoint>, TArray<FObservedPair> &, AssetEdit::FIssue &, FRejectMeasured&)>;

struct FGapRow
{
	Solve::Hard::FSparse Gradient;
	double Gap = 0.; // normalized signed separation; nonnegative is feasible
	bool Protect = false;
};
struct FStepSolution
{
	TArray<double> Delta, Slack;
	int Factors = 0;
};
// Original rows are in the same normalized coordinates (A*x >= B). Zero displacement must satisfy H0.
bool RecoveryStep(TConstArrayView<double> Metric, int Dimension, TConstArrayView<Solve::Hard::FLinearRow> Original,
                  TConstArrayView<FGapRow> Gaps, double Trust, double Damping, FStepSolution &Out);
enum class EClearance : uint8
{
	ClearSamples,
	Residual,
	FixedConflict,
	SearchBudget,
	MissingCoverage
};
struct FRecoveryResult
{
	EClearance Status = EClearance::ClearSamples;
	double Before = 0., After = 0., WitnessMs = 0., SolveMs = 0.;
	int Pairs = 0, Steps = 0, Trials = 0, Probes = 0, Factors = 0;
	int Calls=0,UnchangedPairs=0,UnchangedTrials=0,ZeroSteps=0,HardRejected=0;
	int NullColumns=0,FocusedWorse=0,FocusedFlat=0;
	int RankedDeferred=0, RankedRetried=0;
	int ContactRows=0, ContactSteps=0;
	int AimHard=0,AimEnergy=0,AimBlocked=0,AimFaces=0,AimFlat=0,AimProjected=0,AimAccepted=0;
	int AimSupport=0,AimYield=0;
	int SeatedStatus=0;
	double SeatedError=0.;
	int SubsetChecks=0,SubsetHits=0,SameSix=0;
	double SubsetSeconds=0.;
	int AuditFull=0, AuditAgrees=0;
	double AuditFullSeconds=0., AuditSubsetSeconds=0.;
	FString Source, Coverage;
	FSurfaceId Surface[2];
	FSurfaceId FoldSurface[2];
	FIntPoint FoldPair{INDEX_NONE,INDEX_NONE};
	FVector FoldOrigin=FVector::ZeroVector;
	TSharedPtr<const AnimationSurface::FFoldTotals> Folds;
	void ObserveFold(const FObservedPair& Pair);
	TArray<int> ChangedBones;
	bool BeforeKnown=true;
};
bool Recover(const Solve::Hard::FPlan &Plan, Solve::FGoalPose &Pose, const Solve::Tracking::FSettings &Settings,
             TArray<Solve::Tracking::FGroupMetric> &Metrics, FObserve Observe, bool Locked, FRecoveryResult &Out,
             AssetEdit::FIssue &Issue, FObservePairs Selected = {}, FContactFrame* Contacts = nullptr);
double Penetration(const FPairSample &Sample);
FString DescribeFoldLine(const AnimationSurface::FFoldEvidence& Line, const AnimationSurface::FReferenceFolds& Index,
                         const FVector& Origin);
FString DescribeRecoveryWitness(TConstArrayView<FObservedPair> Pairs, bool IncludeFold = false);
FString DescribeRecoveryHardFailure(const Solve::Hard::FPlan& Plan, const Solve::Hard::FEvaluation& Hard);
bool PreservesPair(TConstArrayView<FObservedPair> Base, const FObservedPair &Trial);
bool PreservesPairs(TConstArrayView<FObservedPair> Base, TConstArrayView<FObservedPair> Trial);
TArray<TArray<int32>> MovingChains(const Solve::Hard::FPlan &Plan, TConstArrayView<FJointCoordinates> From,
                                  TConstArrayView<FJointCoordinates> To);
// Only for a globally calibrated affine gap and invariant hard bounds in the same displacement coordinates.
// A tangent plane on curved geometry and a local trust box cannot supply such a certificate.
TOptional<double> AffineResidualFloor(const FGapRow &GlobalGap, TConstArrayView<Solve::Hard::FLinearRow> GlobalBounds);
struct FNormalDrive
{
	TArray<FColumn> Columns;
	FVector Normal = FVector::ZeroVector;
	double ExplicitCmS = 0.;
};
bool VelocityRow(const FNormalDrive &Drive, Solve::Hard::FLinearRow &Out);
} // namespace UE::UAI::BoneAuthoring::Collision
