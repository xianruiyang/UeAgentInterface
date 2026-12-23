#pragma once

#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentWindowDynamics.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactResponse.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
struct FMeasureStep
{
	double Tracking=0.,Rate=0.;
	TArray<int32,TInlineAllocator<8>> Saturated;
	int32 Observations=0;
	double Clearance=0.;
	TArray<int32,TInlineAllocator<8>> Axes;
	void Add(const FObserved& O);
};

struct FSeam
{
	double Position=0.,Rotation=0.,Linear=0.,Angular=0.,Material=0.;
	double GainChange=0.,DepthChange=0.,ForceChange=0.,ContactSlip=0.;
	int32 Changed=0,ModeChanges=0,ColdChanges=0,DomainChanges=0,GainsChanged=0;
	int32 GainCount=0,SurfaceTransitions=0;
	double FirstStep=0.,LastStep=0.;
	TSharedPtr<FJsonObject> Describe() const;
};

struct FWindowMeasure
{
	TArray<double> Residual,Previous,Delta;
	TArray<int32> Branch;
	TArray<FLoadPatch> First;
	int32 LastBranch=INDEX_NONE;
	TArray<FLoadPatch> InitialContact;
	struct FControllerEdge
	{
		int32 Owner=INDEX_NONE;
		TArray<FResponseSample> Response;
		TArray<FIntPoint> Active;
	};
	TArray<FControllerEdge> FirstDrives;
	TMap<int32,FQuat> Periodic;
	void Observe(int32 Id,const FDrive& Driver,bool Initial);
	void BeginCycle(const TMap<int32,FTransform>& Cycles,const FContactMemory& Memory);
	FSeam Seam;
	int32 Steps=0,Probes=0;
	double Tracking=0.,Speed=0.,Variation=0.,Duration=0.,Peak=0.,GoalTime=0.;
	double PeakOverlap=0.,Overlap=0.,Clearance=0.,Crossing=0.,PeakSegment=0.,PeakShortfall=0.;
	TArray<int32> Axes;
	double Total=0.;
	double Penalty=0.,PeakEntry=0.,EntryNorm=0.;
	double ArrivalDistance=0.,ArrivalAngle=0.;
	double EntryRatio() const
	{
		// Unlabelled rows carry a scalar error, not a grouped rotation.
		return EntryKeys.IsEmpty()?PeakEntry/FMotionResolution::EntryPosition:
			FMotionResolution::EntryRatio(ArrivalDistance,ArrivalAngle);
	}
	bool Acquired() const { return EntryRatio()<=1.; }
	void ObserveArrival(TConstArrayView<FObservationRow> Rows,TConstArrayView<FIntVector> Keys,double Time);
	double LastImpactLead=0.;
	int32 Entries=0,TapeSteps=0;
	TArray<double> Incoming;
	TArray<FIntVector> EntryKeys;
	double FirstMiss=DBL_MAX;
	TSharedPtr<FWindowTape> Tape;
	TSharedPtr<FArrivalSweep> Sweep;
	int32 Unconfirmed=0;
	void Accept(const FScene& Scene,const FContactGeometry& Geo,const FContactMemory& Touch,
		const FMeasureStep& Control,double H,TConstArrayView<int32> AvoidOwners);
	void Finish(const FScene& Scene,const FState& Start,const FContactMemory& Touch,
		const TMap<int32,FTransform>& Cycles);
};
struct FWindowFit
{
	FWindowMeasure Before,Best;
	FCommandWindow BestControl;
	int32 Probes=0,Switched=0,Kept=0,Failed=0,Predictions=0;
	int32 StartedAt=0,PrefixSamples=0,Deferred=0,Expansions=0;
	int32 Products=0,OneSided=0;
	TArray<double> AcceptedScales;
	TArray<double> RootHistory;
	int SecantUpdates=0,GuideTrials=0;
	double InitialIncoming=0.;
	int64 SharedSteps=0;
	double BuildMS=0.,SolveMS=0.,ReplayMS=0.;
	double Elapsed=0.;
	FString Reason;
	bool Avoiding=false;
	using FReplay=TFunctionRef<bool(const FCommandWindow&,FWindowMeasure&)>;
	void Improve(FReplay Replay,TFunctionRef<void()> Keep);
	bool Acquire(FReplay Replay,TFunctionRef<void()> Keep,double Lead);
	void CorrectArrival(FReplay Replay,TFunctionRef<void()> Keep);
	TSharedPtr<FJsonObject> Describe() const;
};
}
