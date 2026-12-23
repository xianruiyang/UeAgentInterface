#pragma once
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneGoalTracking.h"

namespace UE::UAI::BoneAuthoring::Solve::Velocity
{
enum class EStatus : uint8
{
	Feasible,
	HardConflict,
	SearchExhausted,
	MissingDerivative,
	Invalid
};
double ChannelUnits(EGoalChannel Channel, double LengthCm);
double ChannelTolerance(EGoalChannel Channel, const FVector &Desired, double Peak);
struct FTarget
{
	int32 Goal = INDEX_NONE;
	TArray<FString> Source;
	TStaticArray<Hard::FSparse, 3> K;
	FVector Desired = FVector::ZeroVector, Drift = FVector::ZeroVector;
	double Weight = 1., Units = 1., Tolerance = .5;
	bool Covered = true;
};
struct FChannel
{
	int32 Goal = INDEX_NONE;
	TArray<FString> Source;
	FVector Actual = FVector::ZeroVector, Desired = FVector::ZeroVector;
	double Error = 0., AlongError = 0., Lateral = 0., Tolerance = 0.;
	TOptional<double> AlongMaximum;
	bool Covered = true;
};
struct FResult
{
	EStatus Status = EStatus::Invalid;
	TArray<double> HardVelocity, Velocity;
	TArray<FChannel> Channels;
	TArray<Hard::FEvidence> Issues;
	int32 Columns = 0, Equalities = 0, Boundaries = 0, Rank = 0, Factors = 0, Changes = 0;
	double Milliseconds = 0.;
};
/** Normalized coordinate rates per second, physical motion Jacobians, positive original units per normalized unit. */
bool Project(TConstArrayView<double> Metric, TConstArrayView<double> Incoming,
             TConstArrayView<Hard::FLinearRow> Equations, TConstArrayView<Hard::FLinearRow> Bounds,
             TConstArrayView<FTarget> Targets, int32 MaxChanges, FResult &Result, bool CarryThrough = false);
struct FTemporal
{
	TArray<TOptional<double>> HardTime;  // raw hard-row units/s; diff at fixed writable coordinates
	TArray<TOptional<FVector>> GoalTime; // normalized physical channel rate per second, indexed by graph goal
	TArray<uint8> VerifiedInterior;
};
struct FState
{
	TMap<FRuleScalar, FVector> Rates; // rotation radians/sec, slides cm/sec, scale log/sec
	TArray<FResult> Groups;
	TArray<Hard::FEvidence> Issues;
};
bool Evaluate(const Hard::FPlan &Plan, FGoalPose &Candidate, TConstArrayView<FGoalSample> Goals,
              const Hard::FEvaluation &Hard, const FGoalEvaluation &Actual, const FTemporal &Time,
              const TMap<FRuleScalar, FVector> &Incoming, const Tracking::FSettings &Settings,
              TConstArrayView<double> PeakSpeeds, TArray<Tracking::FGroupMetric> &Metrics, FState &Out,
              AssetEdit::FIssue &Issue, bool CarryThrough = false);
} // namespace UE::UAI::BoneAuthoring::Solve::Velocity
