#pragma once
#include "Algo/BinarySearch.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentHardDomain.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentMotionAssistance.h"

#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneTargetInputs.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneFollowProfile.h"

namespace UE::UAI::AnimationSurface { class FReferenceFoldShapes; }
namespace UE::UAI::BoneAuthoring::Collision { struct FMeshLOD; }
namespace UE::UAI::BoneAuthoring::Relations {struct FRequest;}
namespace UE::UAI::BoneAuthoring::Dynamics
{
struct FRatioSignal
{
	FName Name;
	TArray<TPair<Input::FRational, double>> Keys;
	double Value(Input::FRational At) const
	{
		int32 I = Algo::LowerBoundBy(Keys, At, [](const auto &K) { return K.Key; });
		if (!I)
			return Keys[0].Value;
		if (I == Keys.Num())
			return Keys.Last().Value;
		const auto &A = Keys[I - 1];
		const auto &B = Keys[I];
		return FMath::Lerp(A.Value, B.Value,
		                   (At.AsDouble() - A.Key.AsDouble()) / (B.Key.AsDouble() - A.Key.AsDouble()));
	}
};

struct FEffortRange
{
	FString Receiver;
	Input::FTimeWindow Window;
	FName Signal;
	double Usage=1.;
};

struct FParticipant
{
	FString Producer;
	TSharedPtr<const Collision::FMeshLOD> Mesh;
	TSharedPtr<const AnimationSurface::FReferenceFoldShapes> FoldShapes;
	const FConstraintProgram* Program = nullptr;
	Models::FFollowProfile* Follow = nullptr;
	Models::FBatch* Batch=nullptr;
	const FJsonObject* Source = nullptr;
	TConstArrayView<Relations::FRequest> Relations;
	const FJsonObject* Definition = nullptr;
	bool Unversioned = false;
	bool ReferenceOnly = false;
	bool Preview = false;
	TArray<Solve::Hard::FFixed> NativeTranslations;
	TOptional<FTransform> Loop;
	bool Periodic=false;
	Preview::FNativeClip* Clip = nullptr;
	TConstArrayView<int32> ToTrack;
	TConstArrayView<Input::FRational> Times;
	TArray<const Trajectory::FTargetTrack*> Tracks;
	TArray<Input::FRational> Edges;
	TArray<FString> DriveGroups;
	TArray<Solve::Hard::FContact> Contacts;
	TArray<Input::FRetainedComponent> Retained;
	TArray<FEffortRange> Effort;
	Input::FAssistance Assistance;
	TArray<FRatioSignal> Signals;
	TArray<Input::FTimeWindow> Groups;
	double Gravity = 0.;
};

struct FSceneSources;
bool GenerateReference(const FJsonObject& Document,TArray<FParticipant>& Participants,
	const Input::FInputSnapshot& Snap,const FSceneSources& Sources,Preview::FReferenceView& View,AssetEdit::FIssue& Issue);
bool Generate(const FJsonObject& Document,TArray<FParticipant>& Participants,
	const Input::FInputSnapshot& Snap,const FSceneSources& Sources,AssetEdit::FIssue& Issue);
}
