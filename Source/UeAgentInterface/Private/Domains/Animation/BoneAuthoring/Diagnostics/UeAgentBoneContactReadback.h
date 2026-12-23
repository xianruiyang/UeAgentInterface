#pragma once
#include "Domains/Animation/Analysis/UeAgentMotionReadback.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentHardDomain.h"

namespace UE::UAI::BoneAuthoring::Diagnostics
{
void PublishMeshReviews(const Readback::FContext& Context,const Readback::FReader& Saved,USkeletalMesh* Mesh,FJsonObject& Result);
/** Marker samples in the instantaneous target reference. No second native pose evaluation. */
struct FContactReadback
{
	Readback::FValues CandidateRotation, NativeRotation;
	// One representative native sample, shared in time by all points
	// with the same engaged window. Never use a different best tick per point.
	struct FCapture
	{
		double Time=0., SignedCm=0.;
		int32 Face=INDEX_NONE;
		FVector From=FVector::ZeroVector, Target=FVector::ZeroVector, Direction=FVector::ZeroVector;
		double TangentCm=0.;
	};
	TOptional<FCapture> Capture;
	bool Representative(const Solve::Hard::FContact& C, double Time) const;
	void ObservePair(const Solve::Hard::FContact& C, double Time, FVector From, FVector Target, FVector Point);
	struct FSlip
	{
		double At=0.;
		FVector P, Scale, Normal;
		Solve::FMaterialPose Pose;
	};
	TOptional<FSlip> Previous;
	FVector Integrated=FVector::ZeroVector;
	int32 Intervals=0, Switches=0;
	double PeakDrift=0., PeakStep=0., SlipPath=0.;
	void ObserveSurface(const Solve::Hard::FContact& C,double Time,FVector Local,FVector P,
		const FTransform& Ref,const Solve::Hard::FSurfaceHit& Hit,int Choice,TConstArrayView<FTransform> Bodies);
	static TOptional<double> GapError(const Solve::Hard::FContact& C,const FVector4d& Point);
	bool NeedsRotation(const Readback::FSeries& S) const;
	bool SoftOnly(const Readback::FSeries& S) const;
	TSharedRef<FJsonObject> Describe(const Readback::FSeries& S, const Readback::FValues& Candidate,
	                                 const Readback::FValues& Saved) const;
};
// One sample records two actual material positions from the same
// decoded pose. A normal comparison requires consistent correspondences.
struct FPatchSample
{
	FVector From = FVector::ZeroVector;
	FVector Target = FVector::ZeroVector;
};
class FPatchReadback
{
	struct FTick
	{
		TArray<FPatchSample> Points;
		int32 Expected = 0;
	};
	struct FGroup
	{
		int32 Pairs = 0;
		TMap<Input::FRational,FTick> Ticks;
	};
	TMap<FString,FGroup> Groups;
public:
	void Observe(const Readback::FSeries& S, int32 Index, const FPatchSample* Sample);
	void Publish(FJsonObject& Result,Input::FRational Origin,FFrameRate Rate) const;
};
const TCHAR* ContactMode(Solve::Hard::EContactMode Mode);
} // namespace UE::UAI::BoneAuthoring::Diagnostics
