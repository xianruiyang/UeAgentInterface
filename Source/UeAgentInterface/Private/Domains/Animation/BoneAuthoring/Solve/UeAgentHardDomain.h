#pragma once
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneGoalSystem.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentHardLinear.h"

namespace UE::UAI::BoneAuthoring::Source
{
struct FSourceValidator;
struct FInputSelection;
} // namespace UE::UAI::BoneAuthoring::Source
namespace UE::UAI::DomainAdapters::Sequence::Animation
{
struct FNode;
}
namespace UE::UAI::BoneAuthoring::Solve::Hard
{
using FSource = TArray<FString>;
inline constexpr double AngularContactToleranceDegrees = .10;
inline double PositionContactToleranceCm(double LengthCm)
{
	return FMath::Clamp(.002 * LengthCm, .01, .10);
}
// Target and actual are in the same reference. Angular components are in
// the target basis. At pi the sign of the lift is immaterial to feasibility.
FVector ContactError(bool Angular, uint8 Axes, const FVector4d& Target, const FVector4d& Actual);
enum class EStatus : uint8
{
	Feasible,
	ProvenConflict,
	UnknownCoverage,
	SearchExhausted,
	InvalidInput
};
struct FEvidence
{
	FSource Source, OtherSource;
	FString Detail;
};
struct FFixed
{
	FRuleScalar Field;
	FJointCoordinates Value;
	FSource Source;
	bool MeshReferenceTranslation = false;
};
enum class EContactMode : uint8 { Fixed, Touch, Slide, Roll, Avoid, Release };
/** An immutable correspondence, attached once in reference space. A skin
 * point is the barycentric sum of its triangle's skinned vertices. */
struct FMaterialTerm
{
	FName Bone;
	FVector Local = FVector::ZeroVector;
	double Coefficient = 1.;
};
// Positions are in the rotating target frame in physical cm. Geometry
// lives in unscaled asset space and is immutable after capture.
struct FSurfaceHit
{
	FVector Normal = FVector::ZeroVector;
	double SignedCm = 0.;
	int32 Face = INDEX_NONE;
};
struct IMaterialSurface
{
	virtual ~IMaterialSurface() = default;
	virtual FSurfaceHit Nearest(FVector Point, FVector Scale) const = 0;
	virtual int32 MinimumSigned(TConstArrayView<FVector> Points,FVector Scale) const;
};
// Optional finite footprint for a normal contact. A vertex carries
// all its influences. Slot indexes the immutable union of source and
// target skin bones, never the current winning vertex.
struct FSupportRegion
{
	struct FTerm { int32 Slot; FVector Local; double Weight; };
	struct FPoint { TArray<FTerm,TInlineAllocator<4>> Terms; FVector BindLocal=FVector::ZeroVector; };
	TArray<FPoint> Points;
	int32 First=0, Past=0;
};
struct FMaterialFootprint
{
	FSupportRegion From, Target;
	FVector Normal=FVector::ZeroVector;
};
struct FMaterialRegion
{
	double Fraction=-1.;
	bool Secondary=false;
};
struct FMaterialPair
{
	int32 FromLOD = INDEX_NONE, TargetLOD = INDEX_NONE;
	// Selectors restrict the skin region, leaving the frames of a
	// distributed articulated patch unchanged.
	FName FromSupport = NAME_None, TargetSupport = NAME_None;
	FMaterialRegion FromRegion, TargetRegion;
	int32 FromFace = INDEX_NONE, TargetFace = INDEX_NONE;
	double FromSnapCm = 0., TargetSnapCm = 0.;
	// Local centimetres before composing the optional contact frames.
	FTransform FromFrame=FTransform::Identity, TargetFrame=FTransform::Identity;
	FVector FromLocal=FVector::ZeroVector, TargetLocal=FVector::ZeroVector;
	// RMS lever arm of the authored contact footprint in source centimetres.
	double RadiusCm = 0.;
	bool HasNormal = false;
	double ClearanceCm = 0.;
	bool Closest = false, ReviewMesh = false;
	// A whole region is delimited by skin ownership, independently of
	// the number and orientation of articulated branches.
	bool Whole = false, Grasp = false, GeneratedGuard = false;
	double GuardCm = -1., GuardStrength = 0.;
	TSharedPtr<const IMaterialSurface> Surface;
	// Positive coefficients for A, negative for B. A rigid B is the
	// reference origin itself and has no extra articulated terms.
	TArray<FMaterialTerm> Terms;
	double SupportCm = 0.;
	TSharedPtr<const FMaterialFootprint> Footprint;
	// Movement of the same material, averaged over the two endpoint
	// witnesses, in physical axes of the moving target.
	FVector MaterialStep(const FMaterialPose& A,const FMaterialPose& B,FVector ScaleA,FVector ScaleB,FVector PA,FVector PB) const;
	void SelectSupport(TConstArrayView<FTransform> Bodies,const FTransform& Ref,TArray<FMaterialTerm>& Chosen, FVector* FromLocalOut=nullptr, FVector* TargetLocalOut=nullptr,
	                   FIntPoint* Choice=nullptr) const;
};
struct FContact
{
	FName Bone;
	FTransform From = FTransform::Identity;
	Input::FReference Reference;
	Input::FTimeWindow Window;
	uint8 Axes = 0;
	bool Orientation = false, Keep = false, Impact = false;
	bool ExplicitLock = false;
	EContactMode Mode = EContactMode::Fixed;
	TOptional<double> GapCm;
	FVector Direction = FVector::UpVector;
	double RadiusCm = 0.;
	// Radius on the reference side. RadiusCm remains the rolling source's radius.
	double TargetRadiusCm = 0.;
	double Strength = 1., Grip = 1., FadeInSeconds = 0., FadeOutSeconds = 0.;
	double SoftGain(double Seconds) const;
	FVector TargetNormal(const FVector& Separation) const
	{
		return TargetRadiusCm > 0. && !Separation.IsNearlyZero() ? Separation.GetSafeNormal() : Normal();
	}
	// Surface coordinates in the moving reference, not in the world frame.
	FVector SurfaceVelocity(const FVector& UnitNormal) const
	{
		return TangentialVelocity - UnitNormal * UnitNormal.Dot(TangentialVelocity);
	}
	bool HasReleaseVelocity = false, HasAngularVelocity = false;
	FVector Normal() const { return Direction.GetSafeNormal(); }
	double Gap() const { return GapCm.Get(0.); }
	FVector SlideVelocity() const
	{
		return SurfaceVelocity(Normal());
	}
	FVector TangentialVelocity = FVector::ZeroVector;
	FVector AngularVelocity = FVector::ZeroVector;
	FVector ReleaseVelocity = FVector::ZeroVector;
	FTransform Offset = FTransform::Identity;
	TOptional<FTransform> AcceptedEntryOffset;
	FSource Source;
	TSharedPtr<const FMaterialPair> Material;
	// The normal points out of the target. Give the moving contact a
	// smooth approach and departure while the anchor itself stays put.
	double Clearance(double Blend) const
	{
		if (!Material || !Material->HasNormal) return 0.;
		return Material->ClearanceCm*(4.*Blend*(1.-Blend));
	}
	double PathGap(double Time) const
	{
		if (!Material || Material->ClearanceCm==0. || !(Strength>0.)) return Gap();
		return Gap()+Clearance(FMath::Clamp(SoftGain(Time)/Strength,0.,1.));
	}
	double PointUnit(double GroupLength) const
	{
		if (!Material) return GroupLength;
		// Grip uses the lever arm of the complete constellation. A normal
		// load acts over its own footprint: adding a distant pad must not
		// make the same local overlap cheaper merely by enlarging the span.
		const double Radius=Material->SupportCm>0. ? Material->SupportCm : Material->RadiusCm;
		return FMath::Clamp(2.*Radius,.05*GroupLength,GroupLength);
	}
	static bool ReadSet(Source::FSourceValidator &Validator, const DomainAdapters::Sequence::Animation::FNode &Contact,
	                    const Source::FInputSelection &Selection, const Input::FTimeWindow &Owner, TArray<FContact> &Out);
	static bool Read(Source::FSourceValidator &Validator, const DomainAdapters::Sequence::Animation::FNode &Contact,
	                 const Source::FInputSelection &Selection, const Input::FTimeWindow &Owner, FContact &Out);
};
// The contact model may linearise its immediately preceding trial.
// The caller owns one index pair per footprint for that exact pose.
// No transformed point, distance or derivative is carried forward.
struct FContactProbe
{
	TConstArrayView<FContact> Guides;
	TArrayView<FIntPoint> Choices;
};
struct FFrame
{
	const Input::FInputSnapshot *Snapshot = nullptr;
	Input::FRational At;
	bool Left = false;
	FTransform ComponentWorld = FTransform::Identity;
	TArray<FContact> Contacts;
	TArray<FFixed> Fixed;
	FInfluenceInputs Influence;
	TMap<FName, double> Signals;
	TArray<FRuleScalar> RequiredCalibration;
	/** Confirmed external reference frames from a preceding binding solve, keyed by the original contact index. */
	TMap<int32, FTransform> ConfirmedReferences;
	/** Bindings authored in this solve batch must supply their accepted reference before sampling contacts. */
	TSet<FString> EditedExternalBindings;
	TFunction<bool()> StopRequested;
	// A control knot has one position even when a retained coordinate starts on its outgoing side.
	bool IncludeRetainedStartsInPose = false;
};
struct FRow
{
	TSharedPtr<const FSource> Path;
	const FSource& Source() const
	{
		static const FSource Empty;
		return Path ? *Path : Empty;
	}
	// Static rule vocabulary. Never borrow a label from a transient plan
	// or construct a separate pair of strings at each observation.
	FStringView Side, Unit;
	int32 Rule = INDEX_NONE, Goal = INDEX_NONE, Group = INDEX_NONE;
	int32 Fixed = INDEX_NONE;
	bool Equality = false, StructurallyFixed = false, BlockFirst = true;
	double Raw = 0., Tolerance = 1.;
	// Most hard faces have one independent scalar. Keep that derivative
	// with the measurement, spilling only coupled or geometric rows.
	using FTerms = TArray<FCoefficient,TInlineAllocator<1>>;
	FTerms Jacobian; // raw field units per normalized pose increment
	// Keep component residuals and their sparse derivatives for velocity and
	// linearization. The block has one radius and contributes once to merit.
	double BlockNorm = -1.;
	double Measured() const { return BlockNorm >= 0. ? BlockNorm : Raw; }
	FString MeasuredSide() const
	{
		return FString(BlockNorm >= 0. ? Side.LeftChop(2) : Side);
	}
	double Normalized() const
	{
		return Raw / Tolerance;
	}
	double Violation() const
	{
		return Equality ? FMath::Abs(Measured()) / Tolerance : FMath::Max(0., -Normalized());
	}
	FString FixedViolationDetail() const
	{
		return FString::Printf(TEXT("All influencing variables are fixed; %s residual %.9g %s (tolerance %.9g)."),
		                       *MeasuredSide(), Measured(), *FString(Unit), Tolerance);
	}
};
struct FEvaluation
{
	TArray<FRow> Rows;
	// Incoming trajectories release one hard face. Its differential still belongs to the stiffness objective.
	TArray<FRow> ReleasedMarginRows;
	TArray<FEvidence> Uncovered, Proofs;
	double Merit = 0., MaxViolation = 0.;
	int32 FK = 0, RulesRead = 0, DerivedRead = 0, ReusedLabels = 0;
	// A value-only knot may already carry the complete analytic
	// differential of these same rows for the endpoint force.
	bool AnalyticEndpoint = false;
	bool NumericFeasible() const
	{
		return MaxViolation <= 1.;
	}
};
struct FContactRow
{
	int32 Contact = INDEX_NONE, Support = INDEX_NONE;
	bool Impact = false;
	// Keep the contact identity and the current reference for soft observations.
	bool Soft = false;
	// A complete point is assembled before assigning a residual or slip.
	double Coefficient = 1.;
	int32 PointTerms = 1;
};
struct FReachShell
{
	FVector Origin = FVector::ZeroVector;
	double MinCm = 0., MaxCm = 0., FirstCm = 0., SecondCm = 0.;
	FSource Source, UpperSource;
};
struct FPlan
{
	const FConstraintProgram *Program = nullptr;
	FInfluenceGraph Graph;
	Input::FRational At;
	bool Left = false;
	FTransform ComponentWorld = FTransform::Identity;
	TArray<FGoalSample> Samples;
	TArray<FContactRow> ContactRows;
	bool HasMaterialBlend = false;
	TArray<TPair<int32,TSharedPtr<const FMaterialPair>>> Footprints;
	bool EvaluateFootprints(FGoalPose& Pose, bool D, FGoalEvaluation& Out,TArray<double>& Weights, AssetEdit::FIssue& I,
	                        FContactProbe Guides={}) const;
	void AssembleMaterialPoints(FGoalEvaluation& Values,TConstArrayView<double> Weights) const;
	/** Rigid tip to absolute endpoint goals eligible for a two-segment distance certificate. */
	TMap<int32, TArray<int32>> FixedReachGoals;
	TArray<FFixed> Fixed;
	TArray<int32> Rules;
	TMap<int32, double> Signals;
	TBitArray<> MovableExpression;
	int32 ProbeRule=INDEX_NONE;
	FString ProbeSide; // a private incoming trial releases only its single detected face
	TArray<FRuleScalar> RequiredCalibration;
	TArray<FEvidence> Missing, Proofs;
	TOptional<FEvidence> CertifiedLockConflict; // position reach or mutually exclusive angular prescriptions
	TMap<int32, FTransform>
	    CapturedKeep; // input contact index; caller retains only with matching accepted entry and reference
	TFunction<bool()> StopRequested;
	bool CheckCancelled(AssetEdit::FIssue &Issue) const;
	/** Active supports and contacts occupy the goal prefix. The following goals can be consumed by the next solve tier.
	 */
	static bool Compile(const FConstraintProgram &Program, const FFrame &Frame, FGoalPose &AcceptedEntry,
	                    TArray<FGoal> OtherGoals, FPlan &Out, AssetEdit::FIssue &Issue);
	bool SetFixed(FGoalPose &Candidate, AssetEdit::FIssue &Issue) const;
	void ApplyRuleInputs(FRuleCandidate& Candidate) const;
	bool ReachShell(int32 Tip, FGoalPose &Candidate, FReachShell &Out, AssetEdit::FIssue &Issue) const;
	bool Evaluate(FGoalPose &Candidate, bool Derivatives, FEvaluation &Out, AssetEdit::FIssue &Issue,
	              int32 OnlyGroup = INDEX_NONE,FGoalEvaluation* ContactEvaluation=nullptr,
	              TArray<FRow>* SamePlanScratch=nullptr,bool Endpoint=false,bool DeferSoftPoints=false,
	              FContactProbe Guides={}) const;
};
/** The caller supplies a measured single-plane bend mapping and two fixed segment lengths.
 * Endpoints and their one-sided velocities must be known in the same physical frame. */
struct FTwoLinkRate
{
	double Distance = 0., DistanceRate = 0., BendDegrees = 0.;
	TOptional<double> BendRateDegrees;
	bool OutsideDistance = false, ExitsBoundary = false;
};
TOptional<FTwoLinkRate> FixedPlanarRate(double FirstCm, double SecondCm, FVector Hip, FVector Foot, FVector HipVelocity,
                                        FVector FootVelocity, double MinBendDeg, double MaxBendDeg, double ToleranceCm,
                                        double VelocityTolerance);
struct FVelocitySystem
{
	TArray<FLinearRow> Equations, Boundaries;
	FRowSpace EqualitySpace;
	TArray<int32> Columns;
	TArray<FEvidence> Missing;
};
/** Raw time derivatives are units per second at fixed free pose; an absent derivative remains unknown. */
FVelocitySystem VelocityRows(const FEvaluation &Evaluation, TConstArrayView<TOptional<double>> TimeDerivative,
                             int32 NumVariables, double StepSeconds, bool RevealEqualities = true);
struct FBudget
{
	int32 Iterations = 12, ActiveChanges = 20, Halvings = 6, MaxProbeDirections = MAX_int32;
	double Trust = .25;
	int32 OnlyGroup = INDEX_NONE; // local normal correction after a previously certified full pose
};
struct FRecovery
{
	EStatus Status = EStatus::InvalidInput;
	FEvaluation Final;
	int32 Iterations = 0, QRRank = 0, QRRedundant = 0, ActiveChanges = 0, FK = 0, RuleEvaluations = 0, Trials = 0,
	      ContactCorrections = 0;
	FString Reason;
};
/** Leaves the best actually evaluated candidate installed, with every fixed coordinate in the frame preserved. */
FRecovery Recover(const FPlan &Plan, FGoalPose &Candidate, const FBudget &Budget, AssetEdit::FIssue &Issue,
                  TConstArrayView<TArray<FJointCoordinates>> AdditionalSeeds = {});
} // namespace UE::UAI::BoneAuthoring::Solve::Hard
