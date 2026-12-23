#pragma once

#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalPlayback.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentWindowDynamics.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
struct FDrive;
struct FMeasureStep;
struct FAttachment
{
	Solve::Hard::FContact Input;
	int From=INDEX_NONE,To=INDEX_NONE,Group=INDEX_NONE,ComponentSite=INDEX_NONE;
	FTransform OnA,OnB,Rest;
	FSite ReferenceTrack;
	TArray<int32> Supports;
	bool Live=false,Captured=false;
	void Target(const FScene& Scene,Input::FRational Time,FTransform& Transform,FTwist& Motion) const;
};
struct FPrescribed
{
	int Joint=INDEX_NONE;
	Input::FTimeWindow Window;
	double EntryRate=0.;
	TArray<double> Values;
	TArray<FQuat> Angles;
};
// Entry is measured on the accepted configuration in the constraint frame.
struct FAnchorEntry
{
	FVector Offset=FVector::ZeroVector,Angle=FVector::ZeroVector;
	FVector Relative=FVector::ZeroVector,Spin=FVector::ZeroVector;
	double Start=0.,Step=0.;
	bool Reached=true;
	bool operator==(const FAnchorEntry&) const = default;
};
struct FGuideStats
{
	TMap<int,FAnchorEntry> LockEntries;
	int64 GuideAttempts=0,GuideDriven=0,GuideMissing=0;
	double GuideError=0.;
};
struct FAttachments : public FGuideStats
{
	TArray<FAttachment> Links;
	TArray<FPrescribed> Prescribed;
	TArray<FObservationRow> Incoming;
	TArray<FIntVector> IncomingKeys;
	bool PrepareApproach=false;
	int Base=INDEX_NONE,Owner=INDEX_NONE;
	double Error=0.,Work=0.;
	int32 WorstAxis=INDEX_NONE,WorstLink=INDEX_NONE,WorstChannel=INDEX_NONE;
	FString ErrorAt() const;
	bool NeedsProof=false,HasRows=false;
	void Suggest(FScene& Scene,Input::FRational At,FDrive& Drive,FMeasureStep* Avoidance);
	void Approach(const FParticipant& Part,const FScene& Scene,Input::FRational At,Input::FRational End,
		double H,double Horizon,const TMap<FIntVector,double>& Correction,TArray<FObservationRow>& Goals) const;
	bool Prepare(const FParticipant& Part,FScene& Scene,int Site);
	bool Certificates(const FParticipant& Part,FScene& Scene,Input::FRational At,TConstArrayView<FJointCoordinates> Pose);
	bool Rows(const FParticipant& Part,FScene& Scene,TConstArrayView<int32> Map,
		Input::FRational At,Input::FRational End,double H,bool Trial,TArray<FRow>& Out);
};
}
