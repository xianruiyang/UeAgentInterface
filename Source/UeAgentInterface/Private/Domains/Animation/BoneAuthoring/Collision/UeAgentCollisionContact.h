#pragma once
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionScene.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneFollow.h"

namespace UE::UAI::BoneAuthoring::Collision
{
// Keep the observed material and its pressure state at the accepted sample.
struct FContactFaces
{
	FRegionRef Surface[2];
	int Face[2] = {INDEX_NONE, INDEX_NONE};
	FVector Normal = FVector::ZeroVector;
	double Error = 0.;
	FIntPoint Pair{INDEX_NONE, INDEX_NONE};
	double PressureWeight = 0., RestGap = 0.;
	bool AimsForGap = false;
	void SeedInfluence(const FConstraintProgram& Program, Solve::FInfluenceInputs& Influence) const;
};

// An optional extra closure attempt can be reused only for the same seated pose,
// contact features, intent, environment and active joint chart in this solve.
struct FSeatedAttempt
{
	TArray<double> State;
	TArray<FRegionRef> Bodies;
	bool operator==(const FSeatedAttempt& Other) const { return State == Other.State && Bodies == Other.Bodies; }
};

class FContactFrame
{
public:
	FContactFrame(const Solve::Hard::FPlan& Plan, const FSceneObservation& Scene,
	              const Solve::Follow::FAccepted& Previous, TConstArrayView<Solve::FGoalSample> Goals = {},
	              TOptional<double> TargetGapCm = {},
	              const TMap<FRuleScalar, FJointCoordinates>* DriveTargets = nullptr);
	void Seed(TConstArrayView<FContactFaces> Accepted, Solve::FGoalPose& Pose);
	bool Discover(TConstArrayView<FObservedPair> Pairs, Solve::FGoalPose& Pose);
	bool SeedNearest(TConstArrayView<FObservedPair> Pairs, Solve::FGoalPose& Pose, AssetEdit::FIssue& Issue);
	void SetIterationBase(Solve::FGoalPose& Pose);
	void SetNativeSpan(const Solve::Follow::FAccepted& Start, TConstArrayView<FContactFaces> Faces);
	bool CollectArcCuts = false;
	int RejectedArc = 0, RejectedEnd = 0;
	mutable int ReleaseArcChecks = 0, ReleaseArcBlocked = 0;
	int CutVersion() const { return ArcCuts.Num(); }
	using FMiddleLocal = TFunction<bool(int,const FJointCoordinates&,FJointCoordinates&)>;
	void RecordBlockingFace(const FObservedPair& Pair, Solve::FGoalPose& Measured, Solve::FGoalPose& End,
		const FTransform& World, FRational Time, const FMiddleLocal& Blend = {});
	bool HasContacts() const { return !Contacts.IsEmpty(); }
	bool HasDrive() const { return DriveTargets && !DriveTargets->IsEmpty(); }
	const FJointCoordinates* DriveTarget(FRuleScalar Field) const { return DriveTargets ? DriveTargets->Find(Field) : nullptr; }
	TConstArrayView<FJointCoordinates> IncomingPose() const { return Previous.Local; }
	TConstArrayView<Solve::FGoalSample> Goals;
	TArray<FVector> AuthoredAdvance;
	bool bHoldStationaryTargets = false;
	const FSeatedAttempt* LastStall = nullptr;
	TOptional<FSeatedAttempt> Stall;
	TSet<int> SeatedDrivers;
	// Prepared at the actual incoming pose, before tracking or extrapolating these material bones.
	bool PrepareTracking(Solve::FGoalPose& Incoming, Solve::FGoalPose* Predicted,
	                     Solve::Tracking::FSettings& Settings, FCharacterScene& Surfaces, AssetEdit::FIssue& Issue);
	bool TracksLoadedContact() const { return !PressureGroups.IsEmpty() && PressureGroups.Num() == Pressure.Num(); }
	FString RollingProgress(Solve::FGoalPose& Pose) const;
	void ReadSeatedState(Solve::FGoalPose& Pose, FSeatedAttempt& Out) const;
	double DriverError(Solve::FGoalPose& Pose, AssetEdit::FIssue& Issue) const;
	void TrackingRows(Solve::FGoalPose& Pose, const Solve::Tracking::FGroupMetric& Group,
	                  TArray<Solve::Hard::FLinearRow>& Out) const;
	bool Allows(Solve::FGoalPose& Pose) const;
	TFunction<bool(Solve::FGoalPose&, TConstArrayView<FIntPoint>)> CheckMidpoint;
	TFunction<bool(Solve::FGoalPose&, TConstArrayView<FIntPoint>)> CheckRollSurfaces;
	mutable FString LastBlocked;
	mutable int TraceRejections = 0;
	bool PreservesApproach(Solve::FGoalPose& Pose) const;
	struct FConstraint
	{
		TArray<FColumn> Columns;
		FVector Normal;
		double Gap = 0., Error = 0., Radius = 0.;
		int Patch = INDEX_NONE;
		FIntPoint PressureFaces{INDEX_NONE, INDEX_NONE};
		FContactFaces Feature;
		FWitness Material;
		TOptional<double> TargetGapCm;
		double GapResidual() const
		{
			if (!TargetGapCm)
				return FMath::Max(0., Gap - Feature.RestGap - Error) / Radius;
			const double Difference = Gap - *TargetGapCm;
			if (*TargetGapCm > 0.)
				return FMath::Min(0., Difference + Error) / Radius;
			return FMath::Sign(Difference) * FMath::Max(0., FMath::Abs(Difference) - Error) / Radius;
		}
		bool HasGapDerivative() const { return !TargetGapCm || GapResidual() != 0.; }
		double OpeningLimit() const { return FMath::Max(Feature.RestGap, TargetGapCm.Get(0.)) + Radius; }
		double ClearanceFloor() const { return FMath::Max(0., FMath::Min(Feature.RestGap, TargetGapCm.Get(0.))); }
	};
	void Linearize(Solve::FGoalPose& Pose, TArray<FConstraint>& Out, bool Approaching = false) const;
	void Arm(int Patch, double Gap, double Weight, bool Inward = false);
	bool Classify(Solve::FGoalPose& Pose, TConstArrayView<FConstraint> Rows, Solve::FGoalEvaluation& Measured,
	              TSet<int>& Closing, TSet<int>& Support, AssetEdit::FIssue& Issue, bool Refresh = false);
	void PressureRows(Solve::FGoalPose& Pose, TArray<FConstraint>& Rows, bool Derivatives = false,
	                  bool MaterialOnly = false, const FIntPoint* OnlyPair = nullptr) const;
	bool PreservesPressure(Solve::FGoalPose& Pose) const;
	double PressureCost(Solve::FGoalPose& Pose) const;
	void ReadTargetGaps(Solve::FGoalPose& Pose, TArray<FContactGap>& Out) const;
	bool HasPressure() const { return !Pressure.IsEmpty(); }
	void Accept(Solve::FGoalPose& Pose, TArray<FContactFaces>& Out) const;

private:
	struct FPatch
	{
		FContactFaces Id;
		FVector Before[2][3], Fixed[2][3];
		double Radius = 0.;
		int RoundSide = INDEX_NONE;
	};
	const Solve::Hard::FPlan& Plan;
	const FSceneObservation& Scene;
	const Solve::Follow::FAccepted& Previous;
	TOptional<double> TargetGapCm;
	const TMap<FRuleScalar, FJointCoordinates>* DriveTargets;
	TUniquePtr<Solve::FGoalPose> IterationBase;
	TMap<FRegionRef, FRegionPose> RigidBefore, RigidNow;
	TArray<FPatch> Contacts;
	struct FNativePatch
	{
		FPatch Patch;
		FVector Weights[2], Normal;
		double Gap;
		FVector RoundAxisStart = FVector::ZeroVector;
		double RoundAxisFraction = 0., RoundRadiusStart = 0.;
	};
	TArray<FNativePatch> NativePatches;
	struct FArcCut
	{
		FIntPoint Pair, Faces;
		FVector Normal;
		int Group;
		bool Middle;
		TArray<TPair<int,double>> Gradient;
	};
	TArray<FArcCut> ArcCuts;
	mutable int CutGroup = INDEX_NONE;
	mutable int CutRows = 0;
	TMap<int,FTransform> NativeStartWorld;
	FRational NativeStartTime;
	struct FPressure
	{
		FPatch Patch;
		TArray<int, TInlineAllocator<4>> Faces[2];
	};
	TMap<FIntPoint, TArray<FPressure, TInlineAllocator<2>>> Pressure;
	TOptional<double> NormalIntent(const FConstraint& Constraint) const;
	bool ReleaseSeparating(Solve::FGoalPose& Pose, const FIntPoint* OnlyPair = nullptr);
	int ReleasedMaterials = 0;
	void FindNeighbours(FPressure& Hold, int Side) const;
	TMap<FIntPoint, int> PressureGroups;
	struct FRoll
	{
		FConstraint Entry;
		FVector Step;
		double Travel = 0.;
		int Advances = 0, Transfers = 0;
	};
	TArray<FRoll> Rolls;
	struct FSpacing
	{
		FConstraint Entry;
		int Group = INDEX_NONE;
		double Step = 0.;
	};
	TArray<FSpacing> Spacing;
	void PrepareSpacing(Solve::FGoalPose& Incoming, FCharacterScene& Surfaces, TConstArrayView<FConstraint> Loaded);
	TUniquePtr<Solve::FGoalPose> MaterialTarget;
	TSet<int> LocalMaterialBones;
	TArray<FTransform> MaterialCorrections;
	int PlacedMarkers = 0;
	void ReadMaterialTarget(Solve::FGoalPose& Incoming);
	bool MaterialFrame(Solve::FGoalPose& Pose, int Bone, FTransform& World, AssetEdit::FIssue& Issue) const;
	bool MaterialDisplacement(const FConstraint& Entry, Solve::FGoalPose& Q, FVector& Delta, FWitness* Moved = nullptr) const;
	bool AdvanceRolling(Solve::FGoalPose& Q, int Group, bool& Advanced);
	bool CheckLoadedPairs(Solve::FGoalPose& Q, TConstArrayView<FIntPoint> Pairs, bool Middle) const;
	mutable TArray<FJointCoordinates> LastCheckedPose;
	mutable TSet<FIntPoint> CheckedEnd, CheckedMiddle;
	bool Vertices(const FPatch& Patch, int Side, int Face, Solve::FGoalPose& Pose, FVector (&Out)[3],
		const FTransform* World = nullptr) const;
	const FRegionPose* RigidAt(FRegionRef Shape, FRational Time, TMap<FRegionRef, FRegionPose>& Cache);
	bool MeasureRound(const FPatch& Patch, int Face, Solve::FGoalPose& Pose, FVector& Normal,
	                  double& Gap, FWitness* Support = nullptr) const;
	bool Prepare(FContactFaces Faces, FPatch& Patch);
	bool Points(const FPatch& Patch, Solve::FGoalPose& Pose, FVector (&Now)[2][3]) const;
	bool Measure(const FPatch& Patch, Solve::FGoalPose& Pose, FVector& Normal, double& Gap,
	             FWitness* Support = nullptr, bool Approaching = false, bool* IndeterminateSide = nullptr) const;
};
}
