#pragma once

#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalPlayback.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentBoneOutput.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactResponse.h"

namespace UE::UAI::BoneAuthoring::Dynamics { struct FAttachments; }
namespace UE::UAI::BoneAuthoring::Output
{
// Measurement is owned by the short-lived selected product, never by the saved asset.
struct FPlayedPhysics
{
	struct FLock
	{
		Input::FTimeWindow Range;
		int32 From=INDEX_NONE,To=INDEX_NONE,Input=INDEX_NONE;
		FTransform OnA,OnB,Offset;
		uint8 Axes=0;
		bool Orientation=false,Keep=false,Ready=false;
		TArray<FTransform> External;
	};
	struct FMaterialPair
	{
		Dynamics::FMaterialSample Local[2];
		FVector Other[2]={FVector::ZeroVector,FVector::ZeroVector};
		FVector Normal;
		Input::FRational Time;
		int OtherSite[2]={INDEX_NONE,INDEX_NONE};
		FVector OtherLocal[2]={FVector::ZeroVector,FVector::ZeroVector};
		bool Edge=false,Release=false;
		double Separation=0.;
	};
	struct FPlacement
	{
		FTransform Base,Component;
	};
	TSharedPtr<const FObjectTracks> Objects;
	FConstraintProgram Program;
	TArray<Dynamics::FRatioSignal> Signals;
	TArray<Input::FTimeWindow> Groups;
	TArray<int32> Bones;
	TArray<Input::FRational> Keys,Checks,Events;
	TArray<FLock> Locks;
	TArray<FPlacement> Frames;
	TArray<FMaterialPair> Pairs;
	int32 Begin=INDEX_NONE,End=INDEX_NONE;
	struct FKeyError
	{
		double Metres=0.,Radians=0.;
		int Bone=INDEX_NONE;
		Input::FRational At;
	};
	struct FCompared
	{
		FKeyError KeyPosition,KeyAngle;
		int64 Count=0;
	};
	FCompared KeyTotals[3];
	TArray<Dynamics::FMaterialSample> AuxiliaryVertices;
	struct FSurfaceEffect
	{
		int64 Seen=0,Missing=0;
		double Metres=0.,Weight=0.;
		Input::FRational At;
	};
	FSurfaceEffect Surface,Loaded;
	int FirstLoad=0;
	TBitArray<> Used,Derived;
	TArray<FTransform> Composed;
	TBitArray<> Observed;
	void CompareSample(const Preview::FNativeClip& Clip,TConstArrayView<FTransform> World,Input::FRational At);
	void BeginClip(const Dynamics::FParticipant& Part,const Dynamics::FAttachments& Joints,int32 First);
	void Transitions(const Dynamics::FScene& Scene,const Dynamics::FAttachments& Joints,
		const Dynamics::FContactGeometry& Geometry,TConstArrayView<Dynamics::FLoadTransition> Edges);
	void Finish();
	void Capture(const Dynamics::FScene& Scene,const Dynamics::FAttachments& Joints,
		const Dynamics::FContactGeometry& Geometry,TConstArrayView<Dynamics::FLoadPatch> Loads,
		Input::FRational At,const FTransform& Component);
	void Remember(const Dynamics::FScene& Scene,const Dynamics::FAttachments& Joints,
		const Dynamics::FContactGeometry& Geometry,const Dynamics::FLoadPatch& Load,
		Input::FRational Time,const Dynamics::FLoadTransition* Event);
	bool Review(const Preview::FNativeClip& Clip,const FSampleGrid::FPlayedLocals& Playback,
		bool Reopened,bool StepInterpolation,AssetEdit::FIssue& Issue,
		TFunctionRef<bool(TConstArrayView<Input::FRational>)> DecodeMore) const;
};
}
