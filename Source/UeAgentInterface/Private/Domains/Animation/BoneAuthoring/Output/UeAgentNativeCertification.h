#pragma once

#include "Domains/Animation/BoneAuthoring/Output/UeAgentNativeSpan.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentPlayedPhysics.h"

namespace UE::UAI::BoneAuthoring::Output::NativeSpan
{
// Per uniform raw-key interval. Never interpret a missing bound as a pass.
struct FEnvelope
{
	struct FRate
	{
		double Linear=0.,Spin=0.,Scale=1.,Stretch=0.;
		void Compose(const FTransform& A,const FTransform& B);
	};
	TArray<FArc> Arcs;
	TArray<FRate> Rates;
	TArray<FBand> Values,Signals;
	TBitArray<> Mapped;
	int64 Rows=0,Safe=0,Unknown=0,Exposed=0;
	int Spans=0,Unresolved=0;
	int Locks=0,BoundedLocks=0;
	double LockCm=0.,LockDeg=0.;
	int FirstLeft=INDEX_NONE,FirstRule=INDEX_NONE;
	void Check(const FPlayedPhysics& Read,const Preview::FNativeClip& Clip,const FRuleCandidate& Center,
		TConstArrayView<FTransform> CenterWorld,int Left,bool Step);
	TSharedRef<FJsonObject> Describe(const FPlayedPhysics& Read) const;
};

// Save only the coordinates whose branch depends on the previous
// observation. Midpoint refinements may visit an older interval again.
struct FBranches
{
	TArray<int> Hinges;
	TArray<double> Starts;
	TArray<FJointCoordinates> Nearest;
	explicit FBranches(const FConstraintProgram& Program,int KeyCount);
	TConstArrayView<FJointCoordinates> Before(int Left,int Right,const FRuleCandidate& Pose);
	void Observe(int Index,const FRuleCandidate& Pose);
};
}
