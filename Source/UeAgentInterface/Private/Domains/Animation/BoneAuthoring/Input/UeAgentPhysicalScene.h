#pragma once
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMaterialMotion.h"

class UWorld;
namespace UE::UAI::BoneAuthoring::Dynamics
{
// Captured once on the editor thread. No UObject is retained by the integrator.
struct FSceneSources
{
	struct FBoundary
	{
		FString Component,Instance;
		FTransform Frame;
		FBody Body;
	};
	TArray<FBoundary> Environment;
	TSet<FString> Bound,Observed;
	TArray<FString> Uncovered;
	bool UseWorld=true,Surveyed=false;
	double RestitutionAcceleration=0.;
	FSceneSources();
	void Survey(UWorld& World);
	TMap<FString,FBody> Objects;
	TMap<FString,FString> Problems;
	TMap<FString,TSharedPtr<FJsonObject>> Requested;
	void Capture(const FString& Alias,UObject& Object,UObject* Live);
};

enum class EBase : uint8 { Fixed, Prescribed, Free };

struct FSite
{
	FString Alias, PoseSource, SpeedSource=TEXT("rest"), Output;
	FGuid Id;
	TOptional<Input::FRational> Incoming;
	int32 Base=INDEX_NONE;
	EBase Mode=EBase::Free;
	bool Skeleton=false;
	FCentroid Initial;
	FTransform Original=FTransform::Identity,Component=FTransform::Identity;
	TMap<FName,int32> Nodes;
	TMap<FString,int32> BodyIds;
	TArray<Input::FRational> Times;
	TArray<FTransform> Frames;
	FVector StartLinear=FVector::ZeroVector, StartAngular=FVector::ZeroVector;
	void Sample(Input::FRational At,FTransform& Out,FTwist& Speed) const;
};

struct FScene
{
	const Input::FInputSnapshot& Snap;
	AssetEdit::FIssue& Issue;
	TSharedPtr<FJsonObject> Settings,Events;
	FModel Model;
	FState State;
	FStep Step;
	TArray<FLoad> Loads;
	TArray<FRow> Rows;
	TArray<double> Tau;
	TArray<FSite> Sites;
	TMap<FString,int32> Index;
	TArray<FMaterialMotion> Surfaces;
	TArray<Input::FRational> Clock;
	TArray<int32> Owners;
	int Scenery=0;
	double RestitutionAcceleration=0.;
	double RestitutionSpeed=0.,DiscoverySpeed=0.,LegacyStep=1./240.;
	TArray<FString> Uncovered;
	FVector Gravity=FVector(0.,0.,-9.80665);
	FScene(const Input::FInputSnapshot& Source,AssetEdit::FIssue& InIssue,const FJsonObject& Document);
	bool Bad(const FString& Alias,const TCHAR* Field,FString Reason);
	int32 Bind(const FString& Alias,bool Skeleton,TConstArrayView<Input::FRational> Times);
	void AddBody(int32 Owner,FBody B);
	bool Finish(const FSceneSources& Sources);
	void Locate(Input::FRational At);
	bool ReadTime(const TSharedPtr<FJsonValue>& Value,Input::FRational& At);
	TSharedPtr<FJsonObject> DescribeSources() const;
	int32 Resolve(const FString& Alias,FName Bone=NAME_None) const;
};
}
