#pragma once
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneModelSource.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneFollow.h"
namespace UE::UAI::BoneAuthoring::Models
{
struct FFollowSpan
{
	FRuleScalar Field;
	FTimeWindow Window;
	TOptional<double> Stiffness, Gravity;
	TOptional<Source::FResponse> Response;
	FName Segment;
	TOptional<FJointCoordinates> Rest;
	TOptional<FJointCoordinates> CapturedRest;
	TOptional<FVector> DriveRate;
	TArray<TPair<FTimeWindow, double>> Segments;
	FOperation Operation;
	FObject Local, Binding;
	TOptional<FCandidate> Custom;
	bool External = false, Authored = false, CaptureEntry = false;
	bool Drives(FRational At) const { return DriveRate && !DriveRate->IsZero() && Window.Contains(At); }
};
struct FFollowProfile
{
	double DefaultStiffness = .5, Gravity = 0.;
	TMap<FRuleScalar, double> Stiffness;
	TMap<FRuleScalar, FJointCoordinates> Rest;
	TArray<FFollowSpan> Spans;
	Solve::Follow::FResponseCache ResponseCache;

	bool Compile(Source::FSourceValidator &V, const Source::FNode &Role, const FJsonObject &Definition,
	             const FConstraintProgram &Program);
	bool Sample(FBatch &Batch, FRational Begin, FRational End, const Solve::Follow::FHistory &History,
	            Solve::Tracking::FSettings &S, Solve::Follow::FParameters &Params, TArray<int32> &Moving,
	            AssetEdit::FIssue &Issue);
	bool HasDrive(FRational At) const;
	bool SampleDrives(const Solve::Follow::FAccepted& Entry, FRational End, Solve::Follow::FParameters& Params,
	                  AssetEdit::FIssue& Issue) const;
};
} // namespace UE::UAI::BoneAuthoring::Models
