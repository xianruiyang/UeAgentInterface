#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalSchedule.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalPlayback.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalLoads.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneTargetInputs.h"
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentActiveMotion.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
void FPhysicalSchedule::Bind(FScene& Scene,TConstArrayView<FParticipant> Parts,const FLoadProgram& Loads)
{
	auto& Reads=Scene.Clock;
	TSet<FTime> Cuts;
	const auto A=Reads[0],B=Reads.Last();
	auto Add=[&](FTime T){if (T>=A && T<=B) Cuts.Add(T);};
	Add(A);Add(B);
	for (const auto& P:Parts)
	{
		Add(P.Times[0]);Add(P.Times.Last());
		for (const FTime T:P.Edges) Add(T);
		for (const auto& K:P.Groups) {Add(K.Begin); Add(K.End);}
		for (const auto& K:P.Effort) {Add(K.Window.Begin); Add(K.Window.End);}
		for (const auto& Signal:P.Signals) for (const auto& K:Signal.Keys) Add(K.Key);
		// Frozen native components and unversioned predictors may actually
		// change input at a sample; their knots are real dependencies.
		if (!P.Retained.IsEmpty() || P.Unversioned) for (const FTime T:P.Times) Add(T);
		for (const auto* Track:P.Tracks)
		{
			const auto& Range=Track->Path->Use.Range;
			Add(Range.Begin); Add(Range.End);
			if (Track->Timing->Timing)
			{
				const auto& Law=*Track->Timing->Timing;
				for (const auto& K:Law.LockedTimes) if (K.IsSet()) Add(K.GetValue());
				// A short acceleration lobe can be completely missed by
				// endpoint sampling. Preserve its own shoulders, even between
				// display ticks. Constant-speed passage keys need no restart.
				for (const auto& Span:Law.Pieces)
				{
					auto Inside=[&](double X)
					{
						if (X<=Span.Begin+1.e-9 || X>=Span.End-1.e-9) return;
						const double T=Law.Window.Begin.AsDouble()+X;
						if (FMath::Abs(T)>9.e9) return;
						FTime Mark;
						if (FTime{FMath::RoundToInt64(T*1.e9),1}.Scale(1,1000000000,Mark))
							Add(Mark);
					};
					if (Span.AccelTime>0. && Span.AccelTime<1./60.) Inside(Span.Begin+Span.AccelTime);
					if (Span.BrakeTime>0. && Span.BrakeTime<1./60.) Inside(Span.End-Span.BrakeTime);
				}
			}
		}
	}
	for (const auto& S:Scene.Sites)
		if (S.Mode==EBase::Prescribed) for (auto T:S.Times) Add(T);
	for (const auto& Surface:Scene.Surfaces) for (auto T:Surface.Times) Add(T);
	for (const auto& F:Loads.Sources)
	{
		Add(F.Begin);
		if (F.Kind!=ELoadType::Impulse) Add(F.End);
		for (const auto& K:F.Values) Add(K.Key);
	}
	// Native Seek has already finished. No generated timing mark will
	// ask the editor for a new pose.
	Merge(Reads,MoveTemp(Cuts));
}

void FPhysicalSchedule::Merge(TArray<FTime>& Reads,TSet<FTime> Breaks)
{
	const auto Begin=Reads[0],End=Reads.Last();
	// Bound uncommitted readback storage to a single 1/60 s tile.
	// The error controller is free to choose all its inner steps.
	const double Scale=60.;
	const double L=Begin.AsDouble()*Scale,R=End.AsDouble()*Scale;
	if (FMath::Abs(L)<9.e18 && FMath::Abs(R)<9.e18 && R-L<MAX_int32)
		for (int64 K=FMath::FloorToInt64(L)+1,Last=FMath::CeilToInt64(R);K<Last;++K)
		{
			FTime T;
			if (FTime{K,1}.Scale(1,60,T) && T>Begin && T<End) Breaks.Add(T);
		}
	Breaks.Add(Begin); Breaks.Add(End);
	Steps=Breaks.Array();
	Steps.Sort();
	Reads.Append(Steps);
	Reads.Sort();
	Boundary.Reset();
	StepFor.Reset();
	int32 K=0;
	for (int I=0;I<Reads.Num();++I)
	{
		const auto T=Reads[I];
		if (K && T==Reads[K-1]) continue;
		Reads[K]=T;
		if (Boundary.Num()<Steps.Num() && T==Steps[Boundary.Num()])
		{
			StepFor.Add(Boundary.Num());
			Boundary.Add(K);
		}
		else StepFor.Add(INDEX_NONE);
		++K;
	}
	Reads.SetNum(K,EAllowShrinking::No);
	Interior=K-Boundary.Num();
}
}
