#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentEffortWindow.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Prediction changes the requested motor effort and is accepted only on
// the true forward trajectory. A miss must not spoil the shooting tangent.
bool FWindowFit::Acquire(FReplay Replay,TFunctionRef<void()> Keep,double Lead)
{
	if (Before.Incoming.IsEmpty() || Input::FNativePhase::Cancelled()) return false;
	auto Command=BestControl;
	Command.LookAhead=Lead;
	Command.GuideStart=Command.Begin;
	const auto Begin=FPlatformTime::Seconds();
	FWindowMeasure Measured;
	++Probes;++GuideTrials;
	const bool OK=Replay(Command,Measured);
	ReplayMS+=1000.*(FPlatformTime::Seconds()-Begin);
	if (!OK || Measured.Entries!=Before.Entries || !FMath::IsFinite(Measured.EntryNorm) ||
		!FMath::IsFinite(Measured.Total)) {++Failed;return false;}
	if (Measured.Tape) BuildMS+=1000.*Measured.Tape->Elapsed;
	if (RootHistory.Num()<48) RootHistory.Add(Measured.PeakEntry);
	// Preserve useful closed-loop progress only as a shooting seed.
	// The unrounded entry test is still made on the final replay.
	if (Measured.FirstMiss<Before.FirstMiss || (Measured.FirstMiss==Before.FirstMiss && !Measured.Acquired() &&
		(Measured.EntryNorm>=Before.EntryNorm || Measured.EntryRatio()>=Before.EntryRatio()))) return false;
	BestControl=MoveTemp(Command);
	Before=MoveTemp(Measured);
	++Kept;Keep();
	return Before.Acquired();
}

// Correct the error of J*dq at an actual endpoint by shooting again.
// A new lock changes the reactions for every later arrival, so that
// transition has precedence over the smooth residual on the old branch.
void FWindowFit::CorrectArrival(FReplay Replay,TFunctionRef<void()> Keep)
{
	if (BestControl.LookAhead<=0.) return;
	for (int Iter=0;Iter<5 && !Input::FNativePhase::Cancelled();++Iter)
	{
		if (Before.Acquired() || Before.EntryRatio()>2. || Before.EntryKeys.Num()!=Before.Incoming.Num()) break;
		auto Trial=BestControl;
		for (int I=0;I<Before.Incoming.Num();++I)
			Trial.ArrivalCorrection.FindOrAdd(Before.EntryKeys[I])-=Before.Incoming[I];
		FWindowMeasure Check;
		const double Start=FPlatformTime::Seconds();
		++Probes;++GuideTrials;
		const bool OK=Replay(Trial,Check);
		ReplayMS+=1000.*(FPlatformTime::Seconds()-Start);
		if (!OK || Check.EntryKeys!=Before.EntryKeys || !FMath::IsFinite(Check.Total) ||
			!FMath::IsFinite(Check.EntryNorm)) {++Failed;break;}
		if (Check.FirstMiss<Before.FirstMiss || (Check.FirstMiss==Before.FirstMiss &&
			(Check.EntryNorm>=Before.EntryNorm || Check.EntryRatio()>=Before.EntryRatio()))) break;
		BestControl=MoveTemp(Trial);
		Before=MoveTemp(Check);
		++Kept;Keep();
	}
}
}
