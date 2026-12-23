#pragma once
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneMotionAnalysis.h"

namespace UE::UAI::BoneAuthoring::Diagnostics
{
// Retain only values on the publication clock. Nothing in this structure
// owns a player, a trial trajectory, a native decoder or a live binding.
struct FGoalInputs
{
	struct FPoint
	{
		TOptional<FVector4d> Author, Sequence;
		int32 Key=INDEX_NONE;
	};
	struct FChange
	{
		Input::FRational At;
		int32 Version=0, Compared=0, ChangedTarget=0;
		bool Left=false;
		double Before=0., After=0.;
	};
	struct FAction
	{
		Input::FRational End;
		TMap<Input::FRational,FPoint> Samples;
		TArray<FChange> Changes;
	};
	struct FSetting
	{
		Input::FTimeWindow Range;
		FName Component;
		double Stiffness;
		bool Kept, Explicit;
	};
	struct FLimit { FName Bone; FString Path; };
	TMap<FString,FAction> Actions;
	TMap<FName,TArray<FSetting>> Settings;
	TMap<int32,FLimit> Limits;
	bool ReferenceBase=false;
	void Capture(const Preview::FNativeClip& Clip,const FConstraintProgram& Program,
	             TConstArrayView<FActionView> Views,const Input::FInputSnapshot& Frozen);
};

struct FGoalLoss
{
	using FSeries=Readback::FSeries;
	using FValues=Readback::FValues;
	struct FSample
	{
		const FSeries* Series=nullptr; // borrowed for the publication call only
		int32 Index=INDEX_NONE, Key=INDEX_NONE;
		TOptional<double> Sequence, Candidate, Native, Transfer, KeyPlan, KeyNative;
		struct FChord
		{
			double Seconds=0.;
			TOptional<double> Plan, Candidate, Native, VelocityError;
		};
		FChord Before, After;
	};
	FSample GridPeak, KeyPeak, MissingNative;
	const FSeries* Increased=nullptr;
	FGoalInputs::FChange Increase;
	int32 SeriesCount=0, Points=0, Sequences=0, Candidates=0, Transfers=0, NativePoints=0;
	int32 Keys=0, KeyPlans=0, KeyNative=0, Compared=0, ChangedTarget=0, Chords=0;
	double TargetTravel=0., CandidateTravel=0., NativeTravel=0., Seconds=0., Integrated=0.;
	void Observe(const FSeries& S,const FValues& Plan,const FValues& Candidate,const FValues& Native,
	             const FGoalInputs& Inputs);
	TSharedPtr<FJsonObject> Describe(const Preview::FNativeClip& Clip,const FGoalInputs& Inputs,
	                                const TMap<const FSeries*,FValues>& Contacts,double Fps,bool Held) const;
};
} // namespace UE::UAI::BoneAuthoring::Diagnostics
