#pragma once
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneWindowCurve.h"
namespace UE::UAI::BoneAuthoring::Trajectory
{
struct FWindowGoal
{
	int32 Source = INDEX_NONE;
	FVector4d DesiredValue = FVector4d(0, 0, 0, 0), ActualValue = FVector4d(0, 0, 0, 0);
	FVector DesiredVelocity = FVector::ZeroVector, ActualVelocity = FVector::ZeroVector;
	struct FPlayback
	{
		FVector Velocity = FVector::ZeroVector;
		double PositionError = 0, SpeedError = 0, PositionDifference = 0, SpeedDifference = 0, SampleSeconds = 0;
	};
	TOptional<FPlayback> Playback;
	FString PlaybackIssue;
	double Position = 0., PositionTolerance = 1., Speed = 0., SpeedTolerance = 1., Weight = 1.;
	bool HasSpeed = false;
	TOptional<double> SupportDisplacement;
	double TrackingError() const { return SupportDisplacement.Get(Position); }
	double InitialPosition = 0., InitialSpeed = 0.;
};
struct FWindowHardObservation
{
	TArray<FString> Source;
	FString Unit;
	double Value = 0., Tolerance = 0.;
	int32 Rule = INDEX_NONE;
};
struct FWindowRateObservation
{
	TArray<FString> Source;
	FString Unit;
	double Speed = 0., ReferenceSpeed = 0.;
	TOptional<double> NativeDrive;
};
struct FWindowMeasurement
{
	struct FContactProof
	{
		TArray<FString> Source;
		FVector4d Target, Measured;
		double Tolerance;
		uint8 Axes;
		bool Orientation;
	};
	TArray<FContactProof> CompressedContacts;
	TArray<int32> NearLimits; // numeric rule indices within the accepted side's hard tolerance
	bool LimitsObserved = false;
	// Baseline and committed-curve reads can survive refinement. Private trial failures do not.
	const TCHAR* EvidenceStage = nullptr;
	TArray<FWindowGoal> Goals;
	double Hard = 0., Preference = 0.;
	// A position-derived speed reference is a diagnostic. Only pose observations can set Violation.
	double RateRatio = 0.;
	int32 MeasuredRates = 0, UnmeasuredRates = 0;
	bool RatesEvaluated = false;
	TOptional<FWindowRateObservation> RateWarning;
	// Per-surface-pair measured defect. Empty for ordinary windows without active geometry.
	TMap<FString,double> Penetration;
	FString CollisionCoverage;
	bool Covered = true;
	bool HardPassed() const { return Covered && Hard <= 1. && !Violation; }
	FString Issue;
	FString SoftIssue;
	TOptional<FWindowHardObservation> Violation;
	void ObserveRate(const TArray<FString>& Source, FStringView Side, FStringView Unit,
	                 double Speed, double ReferenceSpeed, bool Equality, TOptional<double> NativeDrive = {});
};
struct FWindowWitness
{
	FRational At;
	bool Left = false;
	FWindowMeasurement Actual;
	bool Exact = false, PlaybackKey = true;
};
struct FWindowResult
{
	FRational Begin, End;
	TArray<FWindowWitness> Witnesses;
	TSet<FRuleScalar> Edited;
	TMap<FRational,TSet<FRuleScalar>> ChangedAt;
	int32 InitialHardIndex = INDEX_NONE;
	int32 NativeContactTrials = 0, NativeContactEdits = 0;
	TOptional<FWindowHardObservation> InitialViolation;
	int32 Evaluations = 0, TangentPasses = 0, PosePoints = 0, PreferencePasses = 0, RejectedEarly=0;
	int32 ChartBacktracks = 0;
	int32 RestoredPlaybacks = 0, SearchProbes = 0;
	double Milliseconds = 0.;
	bool Selected = false;
	bool RegionChordTried = false, RegionChordAccepted = false;
	bool RestoredOriginalWitnesses = false;
	struct FRevision
	{
		FRational At;
		const TCHAR* Method;
		double Fraction;
		int32 Fields;
	};
	TArray<FRevision> AcceptedRevisions;
	int32 RevertedPosePasses = 0, RevertedTangentPasses = 0, RevertedPreferencePasses = 0;
	int32 MeasuredCorrectionRequests = 0;
	FString Issue;
	FString SoftIssue;
};
} // namespace UE::UAI::BoneAuthoring::Trajectory
