#pragma once
#include "Domains/Animation/BoneAuthoring/Output/UeAgentPlaybackMeasures.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalPlayback.h"

namespace UE::UAI::BoneAuthoring::Relations { struct FPoseProblem; struct FRelationPath; }
namespace UE::UAI::BoneAuthoring::Output::Played
{
// Ephemeral evidence for a single transaction. Never retains an actor,
// target track, mesh, or pointer to the planning snapshot.
struct FRelationStages
{
	struct FSeries
	{
		TArray<FVector> Values;
		TArray<FQuat> Orientations;
	};
	struct FProbe
	{
		int Bone=-1;
		FVector Offset=FVector::ZeroVector;
		double Scale=1.;
		FSeries Candidate,Source,Product;
	};
	struct FAuthored
	{
		FString Key;
		int Bone=-1;
		bool Angular=false,Absolute=false;
		TArray<FRational> Times;
		TArray<TPair<double,FString>> Keys;
		TArray<double> Stops;
		FSeries Series;
	};
	TArray<FAuthored> Intents;
	TArray<FProbe> Probes;
	TArray<Input::FTimeWindow> Groups;
	TArray<Dynamics::FRatioSignal> Signals;
	TArray<double> Events,Clock,CandidateTimes;
	FConstraintProgram Program;
	TUniquePtr<FRuleCandidate> Rules[2];
	FPeaks Limits[2][2];
	FTurns Turns[2];
	int Lost[2]={};
	void Begin(const Relations::FPoseProblem& J,const Relations::FRelationPath& Path);
	void Add(FRational At,bool Interior,bool OnGrid,TConstArrayView<int> Tracks,
		const TArray<FTransform>& Written,const TArray<FTransform>& Decoded,
		const TArray<FTransform>& WrittenFK,const TArray<FTransform>& DecodedFK);
	TSharedRef<FJsonObject> Finish() const;
};
}
