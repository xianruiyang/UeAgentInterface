#pragma once
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentActiveMotion.h"
namespace UE::UAI::BoneAuthoring::Motion
{
struct FSpeedBoundary
{
	int32 Key = 0;
	double Seconds = 0, Arc = 0, Speed = 0, Accel = 0;
	bool FixedSpeed = false, FixedAccel = false;
};
struct FEdgeBound
{
	int Segment = INDEX_NONE;
	double Left = 0., Right = 0., Lower = 0.;
};
bool FitBetaEdges(TArray<FSpeedBoundary> &Edges, double Up, double Down, double Ia, double Ib,
                  TOptional<double> RequestedPeak, int32 &BadSegment, FString &Why,
                  TConstArrayView<FEdgeBound> Bounds = {});
} // namespace UE::UAI::BoneAuthoring::Motion
