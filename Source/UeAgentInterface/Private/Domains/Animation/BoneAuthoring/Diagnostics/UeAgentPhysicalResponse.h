#pragma once

#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"

class FJsonObject;
namespace UE::UAI::AssetEdit {struct FIssue;}
namespace UE::UAI::BoneAuthoring::Diagnostics
{
// SI throughout. All samples refer to an accepted physical clock edge. No
// model, UE object, solver pointers or source JSON are retained per sample.
struct FAxisResponse
{
	double Requested=0.,Hold=0.,Output=0.;
	double Stop=0.,Lock=0.,Contact=0.;
	double PassiveEffort=0.,Stiffness=0.;
	bool HasHold=false;
	enum EInput { Bias,Passive,External,Motor,Limit,Fixed,Touch,Remainder,Total,Count };
	double RateChange[Count]={};
};
struct FMotorResponse
{
	double Request=0.,Actual=0.,Low=0.,High=0.;
};
struct FGoalResponse
{
	int Index=INDEX_NONE,Columns=0;
	FVector Error,RateError;
	double Lever=0.;
	bool Missing=false,Band=false;
	FVector4d Target=FVector4d(0.,0.,0.,0.),Observed=FVector4d(0.,0.,0.,0.);
	FVector Rate=FVector::ZeroVector;
	bool HasReading=false;
	int32 Start=0,Count=0;
	double Weight=0.;
	struct FGain
	{
		double Settle,Blend,Free,Loaded,Acceleration,Compliance;
		int Rank,Blocked,Supports;
	};
	TOptional<FGain> Gain;
	// The sensor can be scalar or offset. Keep the physical reference origin
	// separately, expressed in the driven node's rigid frame, in metres.
	int32 Node=INDEX_NONE,Reference=INDEX_NONE;
	FVector Relative=FVector::ZeroVector;
	bool HasRelative=false;
	int32 NearestTriangle=INDEX_NONE;
	double SurfaceGap=0.;
	FVector SkinPoint=FVector::ZeroVector,RigidPoint=FVector::ZeroVector;
};
struct FContactNode
{
	int32 Id=INDEX_NONE;
	double Weight=0.;
	FVector Local=FVector::ZeroVector,Arm=FVector::ZeroVector;
};
struct FContactSide
{
	int32 Face=INDEX_NONE,Triangle=INDEX_NONE;
	FVector Bary=FVector::ZeroVector;
	TArray<FContactNode> Nodes;
	TArray<FString> Regions;
};
struct FContactResponse
{
	int A=INDEX_NONE,B=INDEX_NONE;
	FVector PositionA,PositionB,Normal,Shear,Relative;
	double Load=0.,Travel=0.,EntryGap=0.,Separation=0.;
	double MuStatic=0.,Mu=0.;
	bool Kinetic=false;
	FContactSide Material[2];
	int64 Patch=0,Incident=0;
	double Dt=0.,IncomingDt=0.,Age=0.,Impact=0.;
	double Area=0.,Elastic=0.,Stop=0.,Depth=0.,Stored=0.;
	TSharedPtr<FJsonObject> Fold=nullptr;
};
struct FPhysicalReading
{
	TSharedPtr<FJsonObject> Assistance;
	// Slots are local to the set of actions visible to a given preview.
	// The immutable dictionary is shared by all readings in that trace.
	TSharedPtr<const TArray<FString>> GoalLayout;
	double Time=0.,Step=0.,Residual=0.;
	Dynamics::FState State;
	TArray<FAxisResponse> Axes;
	TArray<FMotorResponse> Motors;
	TArray<FGoalResponse> Goals;
	TArray<FContactResponse> Contacts;
	TArray<TPair<int32,FVector>> Sensitivity;
	bool Decomposed=false;
	void Decompose(const Dynamics::FStep& Left,const Dynamics::FModel& Model,
		const Dynamics::FState& Before,TConstArrayView<double> Effort);
	TSharedPtr<const FPhysicalReading> Peak;
	int64 Bytes() const;
};
struct FResponseIndex
{
	struct FBone
	{
		FString Alias,Name;
		bool Linear=false;
		FString Bone;
		TArray<int32> Transmission;
	};
	struct FTarget
	{
		FString Alias;
		TArray<FString> Path;
		bool Angular=false;
		FString Bone,Member,Unit;
		uint8 Axes=7;
		bool Aim=false;
	};
	TArray<FBone> Axes,Motors;
	TArray<FTarget> Goals;
	TSharedPtr<const TArray<FString>> GoalLayout;
	TMap<FString,int32> GoalSlots;
	int32 Resolve(const FPhysicalReading& Reading,int32 Slot) const
	{
		if (Reading.GoalLayout==GoalLayout) return Slot;
		if (!Reading.GoalLayout || !Reading.GoalLayout->IsValidIndex(Slot)) return INDEX_NONE;
		return GoalSlots.FindRef((*Reading.GoalLayout)[Slot],INDEX_NONE);
	}
	TArray<FString> Shapes;
	TArray<FString> Nodes;
};
struct FPhysicalTrace
{
	struct FTrial
	{
		TSharedPtr<const FPhysicalReading> Before,After;
		FString Stage;
		double Error=0.;
	};
	FResponseIndex Index;
	FTrial First,Last;
	FString Producer,Status;
	double DisplayHz=0.,WallMs=0.;
	int64 Bytes=0;
	int Missed=0;
	uint64 Number=0;
	TArray<TSharedPtr<const FPhysicalReading>> Points;
	TMap<FString,TSharedPtr<FJsonObject>> Reports,Intent;
	void Add(TSharedPtr<const FPhysicalReading> Point);
	void Store(const AssetEdit::FIssue& Failure);
};
// Called with the publication's own stable source identity, including for
// selected products whose keys did not change and have no write callback.
void UpdatePhysicalReport(const FString& Package,const FString& Alias,const FJsonObject& Details,const FString& Phase);
TSharedRef<FJsonObject> PhysicalSummary(const FJsonObject& Details);
TSharedRef<FJsonObject> LastPhysicalResponse(const FString& Package,const TArray<FString>& Key,
	const FJsonObject& Request,const TSharedPtr<FJsonObject>& Selected,bool Replay);
}
