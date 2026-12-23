#pragma once
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Coverage of actual, accepted trial drifts. Each box includes all
// intermediate rotation/sag. No interpolation between output samples.
struct FIslandFrontier
{
	using FTime=Input::FRational;
	struct FSpan
	{
		FTime Begin,End;
		FBox Hull;
	};
	TArray<FSpan> Sweep;
	FTime Confirmed{},Through{};
	int64 Visits=0,Intervals=0,Discarded=0;
	int32 HighWater=0;
	static constexpr int MaxSegments=4096;
	void Begin(FTime At);
	bool Stage(FTime At,FTime Until,const FBox& Bounds);
	// false: no proof of separation. Join at a common accepted state
	// and let the ordinary contact solver localize the earliest root.
	bool Separate(const FIslandFrontier& Other,FTime Until,FTime& UnsafeFrom);
	void Confirm(FTime Until);
};
}
