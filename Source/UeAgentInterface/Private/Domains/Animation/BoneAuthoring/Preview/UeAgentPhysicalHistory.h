#pragma once
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentPhysicalResponse.h"
#include "Domains/Animation/BoneAuthoring/Drive/UeAgentAssistedMotion.h"
#include "Domains/Animation/BoneAuthoring/Drive/UeAgentJointEffort.h"

#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalVersion.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalAttachments.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalLoads.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactResponse.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSweepHistory.h"

#include "Domains/Animation/BoneAuthoring/Physics/UeAgentIslandFrontier.h"
namespace UE::UAI::BoneAuthoring::Dynamics::Playback
{
struct FDriveTotals
{
	int32 Steps=0, Clipped=0, Stops=0, Replays=0;
	double PeakImpulseError=0., PeakViolation=0., PeakEffort=0., PeakTracking=0., PeakReplay=0.;
	double Derivative=0., Power=0., Lever=0.;
	double Unserved=0.,MaxFraction=0.;
	int32 NoLeverage=0, Missing=0, Checks=0;
	bool operator==(const FDriveTotals&) const = default;
};
struct FLog : public FDriveTotals
{
	// Attempts, including a repeated integration at a shorter time step.
	// Key by bone rather than track index so checkpoints do not depend on
	// the ordering or number of later (possibly re-edited) spans.
	TMap<FName,FIntPoint> Unpowered;
	double ElapsedMS=0., DriveMS=0., PhysicsMS=0.;
	TSharedPtr<FJsonObject> First;
	void DescribeDrive(FJsonObject& O) const
	{
		O.SetNumberField(TEXT("no_active_column"),NoLeverage);
		if (Unpowered.IsEmpty()) return;
		auto Counts=MakeShared<FJsonObject>();
		for (const auto& [Bone,N]:Unpowered)
		{
			if (N.X) Counts->SetNumberField(Bone.ToString()+TEXT(".position"),N.X);
			if (N.Y) Counts->SetNumberField(Bone.ToString()+TEXT(".orientation"),N.Y);
		}
		O.SetObjectField(TEXT("no_active_column_by_source"),Counts);
	}
	TSharedPtr<FJsonObject> Write() const
	{
		auto O=MakeShared<FJsonObject>();
		O->SetStringField(TEXT("solver"),TEXT("joint_effort"));
		O->SetNumberField(TEXT("steps"),Steps);
		O->SetNumberField(TEXT("saturated_steps"),Clipped);
		O->SetNumberField(TEXT("limit_steps"),Stops);
		O->SetNumberField(TEXT("peak_applied"),PeakEffort);
		O->SetNumberField(TEXT("max_tracking_si"),PeakTracking);
		O->SetNumberField(TEXT("max_impulse_residual"),PeakImpulseError);
		O->SetNumberField(TEXT("max_row_residual"),PeakViolation);
		O->SetNumberField(TEXT("replayed_steps"),Replays);
		O->SetNumberField(TEXT("max_replay_error"),PeakReplay);
		O->SetNumberField(TEXT("drive_ms"),DriveMS);
		O->SetNumberField(TEXT("step_ms"),PhysicsMS);
		O->SetNumberField(TEXT("total_ms"),ElapsedMS);
		O->SetNumberField(TEXT("max_lever"),Lever);
		O->SetNumberField(TEXT("peak_unserved"),Unserved);
		O->SetNumberField(TEXT("peak_capacity_fraction"),MaxFraction);
		DescribeDrive(*O);
		O->SetNumberField(TEXT("unavailable_observations"),Missing);
		if (Checks)
		{
			O->SetNumberField(TEXT("checked_columns"),Checks);
			O->SetField(TEXT("max_differential_error"),MakeShared<FJsonValueNumberString>(FString::Printf(TEXT("%.10g"),Derivative)));
			O->SetField(TEXT("max_virtual_work_error"),MakeShared<FJsonValueNumberString>(FString::Printf(TEXT("%.10g"),Power)));
		}
		if (First) O->SetObjectField(TEXT("first"),First);
		return O;
	}
};

struct FStopReaction
{
	int32 Row,Axis;
	double Magnitude,Sign;
	int32 Dimension;
	bool Curved;
	bool operator==(const FStopReaction&) const = default;
};
struct FPassStats
{
	// Only an initial guess for currently touching scalar or analytic
	// stops. Indices and signs guard against changing temporary rules.
	double PreviousStep=0.;
	// This controller is part of the accepted state, not a profiling hint.
	double ErrorCap=0.,LastEta=0.,MeasuredH=0.,PeakEta=0.;
	int32 EstimateAge=0,Estimates=0,InterruptedEstimates=0;
	TArray<FIntVector> ErrorBranch;
	// Acceleration uses the owning generalized column order. Changing
	// the physical layout invalidates this snapshot with its state.
	TArray<double> Acceleration;
	double Calibration[4]={1.,1.,1.,1.};
	int32 CalibrationIndex=0,Rewinds=0;
	TArray<FStopReaction> HeldStops;
	int32 ImpactSteps=0,Refinements=0,Substeps=0,LockRows=0,Evaluated=0,Dormant=0;
	double MaxMiss=0.,BoundaryWork=0.;
	// Accepted rows only. Checkpoints and restored candidates carry the
	// same signed impulse, total variation and work as the physical state.
	struct FReaction
	{
		double Net=0.,Absolute=0.,Work=0.;
		bool operator==(const FReaction&) const = default;
	};
	TArray<FReaction> Reactions;
	bool operator==(const FPassStats&) const = default;
};

struct FDriveMemory
{
	TSharedPtr<const TArray<FString>> Actions;
	Guidance::FMemory Help;
	struct FCaptured
	{
		int32 Index=0;
		Input::FRational Start;
		FJointCoordinates Value;
		bool operator==(const FCaptured&) const = default;
	};
	FLog Stats;
	FGuideStats Guide;
	int64 Predicted=0,RateResponses=0;
	TArray<FCaptured> Entries;
	TArray<FResponseSample> Gains;
	TArray<TPair<int32,FTransform>> Latches;
};

// No solver pointers, graph, temporary rows or editor objects cross evaluations.
// Material identities and previous impulses stay with their common island state.
struct FAccepted
{
	int32 Index=0;
	FPassStats Stats;
	// Cost of retained work within this invocation; never part of state equivalence.
	uint64 CostEpoch = 0;
	int64 Integrated = 0;
	double IntegratedMS = 0.;
	FContactMemory Contacts;
	FSurfaceStats Geometry;
	FIslandStats IslandStats;
	TArray<FIntPoint> Swept;
	TArray<int32> Islands;
	FState Playback;
	Diagnostics::FPhysicalTrace::FTrial FirstTrial;
	FStep::FPressureChange Pressure[FStep::NumStages];
	TMap<FString,FSourceTotals> Totals;
	TArray<FDriveMemory> Drives;
	int64 Bytes() const;
};

struct FFrameState : FState
{
	TArray<FLoadPatch> Patches;
	TArray<FLoadTransition> Events;
	TArray<FIslandFrontier::FSpan> SweptPath;
	TSharedPtr<const Diagnostics::FPhysicalReading> Response;
	bool Observed=false;
	void Set(const FState& In,const TArray<FLoadPatch>& From,const TArray<FLoadTransition>& Edges,const TSharedPtr<const Diagnostics::FPhysicalReading>& Sample)
	{
		static_cast<FState&>(*this)=In;
		Patches=From;
		Events=Edges;
		Response=Sample;
	}
};

struct FRecording
{
	FPhysicalVersion Version;
	TArray<FString> Cast;
	int64 RetainedBytes() const {return Memory+(Clearances?Clearances->Bytes():0);}
	TArray<FFrameState> States;
	// Bounded, disposable samples of the accepted drift. Never restart
	// integration at one of these interior observations.
	TArray<Input::FRational> ExtraTimes;
	TArray<FFrameState> Extras;
	int64 ExtraBytes=0;
	TArray<TSharedPtr<const FAccepted>> Marks;
	TSharedPtr<FSweepArchive> Clearances;
	int64 Memory=0;
};

struct FHistory
{
	void Begin(FScene& Scene,TConstArrayView<FParticipant> Parts,FContactGeometry& G,FIslandFrontier* Path,double MaterialStep,double Discovery,TConstArrayView<Input::FRational> Steps={});
	bool Cover(int32 At,const FFrameState* Recorded);
	const FFrameState* Prior(int32 At);
	void Collect(Input::FRational At,Input::FRational End,const TArray<FLoadPatch>& Loads,
		TFunctionRef<void(Input::FRational,FState&)> Observe);
	const FAccepted* Restore(int32 At) const;
	bool Record(int32 At,const FState& State,const TArray<FLoadPatch>& Contacts,const TArray<FLoadTransition>& Edges,const TSharedPtr<const Diagnostics::FPhysicalReading>& Sample);
	void MatchTrace(const Diagnostics::FPhysicalTrace& Trace);
	void Keep(TSharedPtr<const FAccepted> Mark);
	void Publish();
	TSharedPtr<FJsonObject> Describe(int32 Steps) const;
private:
	FIslandFrontier* Frontier=nullptr;
	FIslandFrontier::FTime SavedUntil{};
	TArray<TArray<const FLoadTransition*>> EventBins;
	TArray<int32> SourceIndices;
	FFrameState Scratch;
	bool SelectGrid(const FRecording& Source);
	const FFrameState* Regrid(int32 At);
	void ScheduleExtras(TConstArrayView<FParticipant> Parts);
	// Transient map over ExtraTimes, discarded once the recording is frozen.
	TBitArray<> SecondaryGrid;
	void DropFineGrid();
	void ReleaseExtras();
	TArray<FIslandFrontier::FSpan> Batch;
	int32 Considered=0;
	TSharedPtr<const FRecording> Previous;
	TSharedPtr<FRecording> Next;
	TSharedPtr<FSweepHistory> Sweeps;
	TSharedPtr<const FAccepted> Resume;
	FString Why;
	int64 DroppedTrace=0;
	int32 Thinned=0;
	bool Room(int64 Extra);
	int32 Stride=1;
	int32 SharedThrough=INDEX_NONE;
	int32 PossibleTail=INDEX_NONE,Tail=INDEX_NONE,SavedTailSteps=0;
	int32 Compared=0;
	void TryRejoin(const FAccepted& Mark);
	bool Same=false;
};
}
