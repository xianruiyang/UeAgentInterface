#pragma once

#include "Domains/Animation/BoneAuthoring/Definition/UeAgentCompiledSkeletonDefinition.h"

class FJsonValue;

namespace UE::UAI::BoneAuthoring
{
enum class ERuleUnit : uint8 { Degrees, Centimeters, Ratio, Boolean };
enum class ERuleOp : uint8
{
	Constant, Scalar, Direction, Signal, Curve, Add, Sub, Mul, Div, Neg, Abs, Min, Max, Clamp,
	Sqrt, Sin, Cos, Atan2, Asin, Acos, If, Lt, Le, Eq, Ge, Gt
};
struct FRuleScalar
{
	int32 Bone = INDEX_NONE;
	EJointComponent Component = EJointComponent::Angle;
	bool operator==(const FRuleScalar&) const = default;
	friend uint32 GetTypeHash(const FRuleScalar& S) { return HashCombine(::GetTypeHash(S.Bone), ::GetTypeHash(uint8(S.Component))); }
};
struct FRuleExpr
{
	ERuleOp Op = ERuleOp::Constant;
	ERuleUnit Unit = ERuleUnit::Ratio;
	TArray<int32, TInlineAllocator<3>> Args;
	TArray<FVector2D> Points;
	FRuleScalar Scalar;
	int32 From = INDEX_NONE, To = INDEX_NONE, Space = INDEX_NONE, Axis = 0, Signal = INDEX_NONE;
	double Number = 0.;
	bool bConstant = true;
	TArray<FString> Source;
};
enum class EConstraintKind : uint8 { Interval, Lock, Region };
struct FNumericConstraint
{
	EConstraintKind Kind = EConstraintKind::Interval;
	ERuleUnit Unit = ERuleUnit::Ratio;
	TArray<FString> Source, MarginSource; // An empty MarginSource selects the model default.
	// Native time samples retain one immutable source path per compiled rule.
	TSharedPtr<const TArray<FString>> SharedSource;
	int32 Group = INDEX_NONE, Measured = INDEX_NONE, Lower = INDEX_NONE, Upper = INDEX_NONE;
	TArray<int32, TInlineAllocator<3>> Axes, Center, Negative, Positive;
	double Margin = 0., MarginScale = 0.;
};
struct FDerivedCoordinate
{
	FRuleScalar Target;
	int32 Expression = INDEX_NONE;
	TArray<FString> Source;
};
enum class EGeometryRule : uint8 { SupportChain, HandIntersection, SupportAnchor };
struct FGeometryConstraint
{
	EGeometryRule Kind = EGeometryRule::SupportChain;
	TArray<FString> Source;
	int32 Group = INDEX_NONE, Lod = INDEX_NONE, Count = 0, Support = INDEX_NONE;
	// Support: hip, knee, foot. Hand: hand followed by digits and thumb.
	TArray<int32> Bones;
	FRuleScalar Bend;
	double SingleCm = 0., EachCm = 0.;
	double HandMin = .85, DigitMin = .59, FingerExclusion = .25, ThumbExclusion = .22, PalmMax = .38, AdjacencyCm = .00001;
	bool bReferenceAnchor = true, bWorldAnchor = false;
	FTransform Anchor = FTransform::Identity;
};
struct FRuleCandidate;
struct FTemporaryRuleSet
{
	FString Name;
	const FJsonObject* Fields = nullptr; // sequence adapter owns time ranges and enables matching groups per candidate
};
struct FConstraintProgram
{
	FCompiledSkeletonDefinition Skeleton;
	TArray<FName> SignalNames;
	TArray<FString> Groups;
	TArray<FRuleExpr> Expressions;
	TArray<FNumericConstraint> Rules;
	TArray<FDerivedCoordinate> Derived; // topologically ordered
	TArray<FGeometryConstraint> Geometry;
	TMap<FRuleScalar, TArray<int32>> ScalarUsers;
	TMap<FRuleScalar, TArray<int32>> IntervalRules;
	TMap<FRuleScalar,double> AxisMargins;
	TArray<TArray<int32>> RotationUsers, SlideUsers, ScaleUsers, SignalUsers, Children;
	TArray<FQuat> ZeroComponentRotation;

	static bool Compile(FCompiledSkeletonDefinition Skeleton, const FJsonObject& Definition,
		TConstArrayView<FTemporaryRuleSet> Temporary, TConstArrayView<FName> Signals,
		FConstraintProgram& Out, AssetEdit::FIssue& Issue);
};
struct FConstraintValue
{
	bool bActive = false;
	TOptional<double> Lower, Upper;
	double Measured = 0.;
	// A lock has equality Measured-Lower. An interval has one g>=0 per present side. A region has g=1-Measured.
	double LowerSlack() const { return Measured - Lower.GetValue(); }
	double UpperSlack() const { return Upper.GetValue() - Measured; }
	TOptional<double> NormalizedMargin;
};
struct FEffectiveInterval
{
	TOptional<double> Lower, Upper;
	TOptional<double> NormalizedMargin;
	double TargetMargin = .10;
	int32 LowerRule = INDEX_NONE, UpperRule = INDEX_NONE;
	bool IsEmpty() const { return Lower && Upper && *Lower > *Upper; }
};
struct FRuleCoverage {TArray<FString> Source; FString Reason;};
struct FRuleCandidate
{
	explicit FRuleCandidate(const FConstraintProgram& InProgram);
	/** Restore constructor state without recycling any measured values across sites. */
	void ResetForPlayback();
	void SetPose(int32 Bone, const FJointCoordinates& Pose);
	bool SetSignal(int32 Signal, double Value);
	void ClearSignal(int32 Signal);
	void SetGroup(int32 Group, bool Active);
	bool Evaluate(AssetEdit::FIssue& Issue);
	/** Evaluate independently known rows while recording missing action inputs with their exact source. */
	bool EvaluateKnown(AssetEdit::FIssue& Issue);
	/** Read one compiled numeric row after its input coordinates have been supplied. */
	bool EvaluateRule(int32 Id, FConstraintValue& Value, AssetEdit::FIssue& Issue);
	/** Overlay emitted mesh tracks on this time's prepared pose, preserving observed derived channels and exact local FK. */
	bool ReadPlayback(TConstArrayView<int32> TrackByBone, TConstArrayView<FTransform> Locals, AssetEdit::FIssue& Issue,
		TConstArrayView<FJointCoordinates> Reference = {});
	const TMap<int32,FRuleCoverage>& GetUncoveredRules() const { return Uncovered; }
	bool ReadComponentTransform(int32 Bone, FTransform& Out, AssetEdit::FIssue& Issue);
	const TArray<FJointCoordinates>& GetPose() const { return Pose; }
	const TArray<FConstraintValue>& GetRows() const { return Values; }
	const TMap<FRuleScalar,FEffectiveInterval>& GetIntervals() const { return Intervals; }
	bool IsGeometryActive(const FGeometryConstraint& Rule) const { return Rule.Group == INDEX_NONE || ActiveGroups[Rule.Group]; }
	int32 EvaluatedRules = 0, EvaluatedDerived = 0, EvaluatedFK = 0;
private:
	const FConstraintProgram& Program;
	bool bEvaluated = false, bMissingInput = false;
	TMap<int32,FRuleCoverage> Uncovered;
	bool EvaluateImpl(bool AllowMissing,AssetEdit::FIssue& Issue,TConstArrayView<int32> PlaybackTracks = {});
	TArray<FJointCoordinates> Pose;
	TArray<FTransform> Local, Component;
	TBitArray<> ValidLocal, PendingLocal, ValidFK, DirtyRules, DirtyDerived, ActiveGroups, ValidSignals;
	TArray<double> Signals;
	TArray<FConstraintValue> Values;
	TMap<FRuleScalar,FEffectiveInterval> Intervals;
	TSet<FRuleScalar> PendingIntervals;

	void MarkUsers(TConstArrayView<int32> Users);
	void PoseChanged(int32 Bone, bool Rotation, bool Slide, bool Scale);
	bool GetLocal(int32 Bone, AssetEdit::FIssue& Issue);
	bool GetComponent(int32 Bone, AssetEdit::FIssue& Issue);
	bool Expression(int32 Id, double& Value, AssetEdit::FIssue& Issue);
};
}
