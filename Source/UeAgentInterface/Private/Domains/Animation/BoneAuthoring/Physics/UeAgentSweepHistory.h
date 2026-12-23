#pragma once

#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"
#include "CoreMinimal.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
struct FScene;
class FContactGeometry;

// Geometry-only certificates. A checkpoint with a different definition,
// reference mesh, prescribed boundary or model never supplies a prior tape.
struct FSweepArchive
{
	struct FSlice
	{
		Input::FRational From,To;
		int32 Start=0,FirstPair=0,Count=0;
	};
	struct FSignal
	{
		double Start,Finish,Tangent;
		bool operator==(const FSignal&) const = default;
	};
	TArray<FSlice> Slices;
	TArray<FSignal> Signals;
	TArray<FIntPoint> Pairs;
	int64 Bytes() const {return Slices.GetAllocatedSize()+Signals.GetAllocatedSize()+Pairs.GetAllocatedSize();}
};

// Compare the arguments of FTrialMotion::Build on both actual support trees.
// The cached verdict is only "no new event". Gather, constraint projection,
// sustained contacts, current pair discovery and accepted-state replay stay live.
struct FSweepHistory
{
	TSharedPtr<const FSweepArchive> Old;
	TSharedPtr<FSweepArchive> Next;
	void Begin(Input::FRational From,Input::FRational To);
	void Prepare(const FScene& Scene,const FContactGeometry& Geometry);
	bool Reuse(int I,int J,const FContactGeometry& Geometry);
	void Accept();
	int64 Reused=0,Changed=0,NewPair=0;
private:
	FSweepArchive::FSlice Current;
	const FSweepArchive::FSlice* Previous=nullptr;
	TArray<FSweepArchive::FSignal> Values;
	TArray<FIntPoint> Active;
	TBitArray<> Matches;
	int32 Cursor=0;
	bool Store=false;
};
}
