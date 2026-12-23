#pragma once
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentBoneConstraints.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneMotionModels.h"

namespace UE::UAI::BoneAuthoring::Solve
{
enum class EGoalChannel : uint8
{
	Position,
	Orientation,
	Scale
};
struct FGoal
{
	int32 Bone = INDEX_NONE, ReferenceBone = INDEX_NONE;
	FTransform Anchor = FTransform::Identity, ReferenceAnchor = FTransform::Identity;
	EGoalChannel Channel = EGoalChannel::Position;
	uint8 Axes = 7;
	double Weight = 1.;
	TArray<FString> Source;
	Input::FGoalSpec Spec;

	// Direction uses a three-component input but constrains two rotational DOFs.
	bool IsDirection() const { return Channel == EGoalChannel::Position && Spec.Mode == Input::EGoalMode::Direction; }
	bool IsPoint() const { return Channel == EGoalChannel::Position && Spec.Mode == Input::EGoalMode::Exact; }
	bool IsProjection() const { return Channel == EGoalChannel::Position && Spec.Mode == Input::EGoalMode::CameraProjection; }
	bool IsMarker() const { return IsPoint() || IsProjection(); }
	bool IsFormulaCurve() const
	{
		return IsDirection() || IsProjection() || (Spec.Mode == Input::EGoalMode::Exact && Channel != EGoalChannel::Scale);
	}
};
struct FGoalSample
{
	Models::FSample Expected;
	FTransform FrozenReferenceWorld = FTransform::Identity;
	TOptional<FVector> PreviousRotationError; // relative-frame radians, on the previously accepted branch
};
struct FInfluenceInputs
{
	TSet<FRuleScalar> Fixed; // actual independent coordinates fixed for this window
	TArray<int32> ActiveRuleGroups, ChangedRules, MovingBones;
	TArray<TArray<int32>> BoneLinks; // concrete time-window contacts or other two-sided couplings
	void AddRetained(const Input::FInputSnapshot &Snapshot, const FCompiledSkeletonDefinition &Tree,
	                 Input::FRational At, bool Left);
};
int32 AxisOf(EJointComponent Component);
struct FVariable
{
	FRuleScalar Field;
	int32 Axis = 0;
};
struct FInfluenceGroup
{
	TArray<int32> Bones, Variables, Goals, Rules;
	double LengthCm = 1.;
};
struct FGoalColumns
{
	int32 Group = INDEX_NONE;
	TArray<int32> Possible, ViaDerived;
};
// A compiled layout is immutable. Sites with the same rule scope and
// authored action set can share it without copying goals and nested arrays.
struct FInfluenceStorage
{
	TArray<FGoal> Goals;
	TArray<FVariable> Variables;
	TArray<FGoalColumns> Layout;
	TArray<FInfluenceGroup> Groups;
	TArray<int32> Preorder, SubtreeEnd, VariableGroup;
	TArray<TArray<int32>> RuleVariables, GeometryVariables, BoneVariables, BoneDerivedVariables;
	TMap<FRuleScalar, TArray<int32>> CoordinateVariables;
};
struct FInfluenceGraph
{
	const FConstraintProgram *Program = nullptr; // immutable and outlives this graph and its candidates
	TConstArrayView<FGoal> Goals;
	TConstArrayView<FVariable> Variables;
	TConstArrayView<FGoalColumns> Layout;
	TConstArrayView<FInfluenceGroup> Groups;
	TConstArrayView<int32> Preorder, SubtreeEnd, VariableGroup;
	TConstArrayView<TArray<int32>> RuleVariables, GeometryVariables, BoneVariables, BoneDerivedVariables;
	struct FCoordinates
	{
		TSharedPtr<const FInfluenceStorage> Storage;
		const TArray<int32>* Find(FRuleScalar Field) const
		{
			return Storage ? Storage->CoordinateVariables.Find(Field) : nullptr;
		}
		const TArray<int32>& FindChecked(FRuleScalar Field) const
		{
			return Storage->CoordinateVariables.FindChecked(Field);
		}
	} CoordinateVariables;
	TBitArray<> ActiveRuleGroups;
	bool Ancestor(int32 A, int32 B) const
	{
		return A != INDEX_NONE && B != INDEX_NONE && Preorder[A] <= Preorder[B] && Preorder[B] < SubtreeEnd[A];
	}
	static bool Compile(const FConstraintProgram &Program, TArray<FGoal> Goals, const FInfluenceInputs &Inputs,
	                    FInfluenceGraph &Out, AssetEdit::FIssue &Issue);
};
enum class EDerivative : uint8
{
	Rigid,
	LogScale,
	NumericScale,
	NumericDerived,
	NumericChart
};
struct FJacobianEntry
{
	int32 Variable = INDEX_NONE;
	FVector Residual = FVector::ZeroVector, Motion = FVector::ZeroVector;
	EDerivative Method = EDerivative::Rigid;
	int8 DifferenceSides = 0; // 2 central, +1 forward, -1 backward, 0 analytic
};
struct FGoalRow
{
	int32 Goal = INDEX_NONE, Group = INDEX_NONE;
	FVector RelativePoint=FVector::ZeroVector; // unprojected point for a moving reference
	FVector4d Actual = FVector4d(0, 0, 0, 0);
	FVector Error = FVector::ZeroVector, DisplayError = FVector::ZeroVector;
	FVector ExpectedVelocity = FVector::ZeroVector, ExpectedAcceleration = FVector::ZeroVector;
	double Weight = 1., Tolerance = 0.; // tolerance in normalized residual units
	bool bMissing = false; // observation unavailable/occluded; zero error is not success
	// Set when a difference was scheduled, even if both measured columns
	// cancel. Such rows participate in determining valid perturbation sides.
	bool bNumericSupport = false;
	bool bRigidMaterial = false; // validated world position layout on this exact pose
	TArray<FJacobianEntry> Columns;
};
struct FGoalPose
{
	explicit FGoalPose(const FConstraintProgram &In) : Program(In), Rules(In) {}
	const FConstraintProgram &Program;
	FRuleCandidate Rules;
};
// Sparse material witnesses for moving supports. No history is attached
// to a pose. Both sides are evaluated from the same trial version.
struct FMaterialPose
{
	int32 Goal = INDEX_NONE, Point = 0;
	TArray<FTransform> InTarget;
	void Capture(int32 Index,int32 Sample,TConstArrayView<FTransform> Bodies,const FTransform& Reference);
};
struct FGoalEvaluation
{
	TArray<FGoalRow> Rows;
	TArray<FMaterialPose> Transport;
	TArray<double> GroupEnergy;
	int32 FK = 0, EvaluatedRules = 0, EvaluatedDerived = 0, AnalyticPairs = 0, NumericPairs = 0, CancelledPairs = 0,
	      Perturbations = 0;
	int32 ReusedAnalyticRows = 0;
};
/** Normalized slide increments are in units of LengthCm, rotation in radians, scale in log ratio. */
bool Increment(const FVariable &V, double Step, double LengthCm, FJointCoordinates &Pose);
/** Reads the caller's single actual candidate. Sparse finite differences restore its coordinates and derived state. */
bool Evaluate(const FInfluenceGraph &Graph, FGoalPose &Candidate, const FTransform &ComponentWorld,
              TConstArrayView<FGoalSample> Samples, bool WithJacobian, FGoalEvaluation &Output,
              AssetEdit::FIssue &Issue);
/** Immutable projection of an actual target or a reference-space material point through the compiled graph. */
struct FGoalQuery
{
	const FGoal *Target = nullptr;
	const FGoalColumns *Layout = nullptr;
	const FGoalSample *Sample = nullptr;
	int32 Id = INDEX_NONE;
	bool bValidateOnly = false; // preserve batch validity, omit unconsumed Jacobian entries
	// Optional one-use donor from the same immutable native pose and
	// compiled point layout. Never supplies values. Numeric donors
	// require a complete measured batch, including all parent anchors.
	FGoalRow* MaterialDerivative = nullptr;
	bool bMaterialPoint = false;
};
bool EvaluateQueries(const FInfluenceGraph &Graph, FGoalPose &Candidate, const FTransform &ComponentWorld,
                     TConstArrayView<FGoalQuery> Queries, bool Derivatives, FGoalEvaluation &Out,
                     AssetEdit::FIssue &Issue, bool AllowUnknownRules = false);
/** Evaluates the named prefix (hard contacts) on a combined hard/soft graph without sampling soft targets. */
bool EvaluateGoalPrefix(const FInfluenceGraph &Graph, FGoalPose &Candidate, const FTransform &ComponentWorld,
                        TConstArrayView<FGoalSample> Samples, bool WithJacobian, FGoalEvaluation &Output,
                        AssetEdit::FIssue &Issue, bool AllowUnknownRules = false);
} // namespace UE::UAI::BoneAuthoring::Solve
