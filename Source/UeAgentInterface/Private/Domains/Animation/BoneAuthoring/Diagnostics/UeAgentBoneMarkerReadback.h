#pragma once
#include "Domains/Animation/Analysis/UeAgentMotionReadback.h"

namespace UE::UAI::BoneAuthoring { struct FCompiledSkeletonDefinition; }
namespace UE::UAI::BoneAuthoring::Diagnostics
{
// Native observations of an individual output, indexed by exact rational
// time and channel. At a handoff each action supplies only its own side.
struct FMarkerReadback
{
	FMarkerReadback(const Readback::FContext& In, bool Native) : Context(In), NativeAvailable(Native) {}
	static void BindLinks(Readback::FContext& In, const FCompiledSkeletonDefinition& Tree);
	void Observe(const Readback::FSeries& Series, int Index, const TOptional<FVector4d>& Actual,
	             TOptional<double> Depth, const TCHAR* Missing);
	void Publish(FJsonObject& Motion) const;
private:
	struct FSample
	{
		double Error = 0.;
		TOptional<double> Depth;
		const TCHAR* Missing = nullptr;
		const Readback::FPoint* Position = nullptr; // immutable through publication
		FVector Native = FVector::ZeroVector;
	};
	const Readback::FContext& Context;
	bool NativeAvailable;
	TMap<FIntPoint,FSample> Incoming, Outgoing;
};
}
