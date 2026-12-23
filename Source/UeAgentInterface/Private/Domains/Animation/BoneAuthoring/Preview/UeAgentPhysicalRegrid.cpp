#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalHistory.h"
#include "Algo/BinarySearch.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
bool FPhysicalVersion::SameSections(const FPhysicalVersion& Other) const
{
	if (Steps.IsEmpty() || Steps!=Other.Steps || Sections.Num()!=Other.Sections.Num()) return false;
	for (const auto& Pair:Sections)
	{
		const auto* X=Other.Sections.Find(Pair.Key);
		const auto& Y=Pair.Value;
		if (!X || X->Begin!=Y.Begin || X->LastEffect!=Y.LastEffect || X->Order!=Y.Order ||
			X->TimingBegin!=Y.TimingBegin || X->Values!=Y.Values) return false;
	}
	return true;
}

namespace Playback
{
using Input::FRational;

void FHistory::ScheduleExtras(TConstArrayView<FParticipant> Parts)
{
	// Two successive output refinements are useful on a nonlinear
	// interval. Neither is a reason to rerun dynamics. Record only
	// the additional dyadic reads, and keep midpoints first if the
	// optional payload runs out of space.
	auto& R=*Next;
	TSet<FRational> Times,Quarters;
	constexpr int32 Limit=4096;
	auto Insert=[&](FRational A,FRational B,TSet<FRational>& Out,FRational& T)
	{
		FRational Sum;
		if (!A.Add(B,Sum) || !Sum.Scale(1,2,T)) return false;
		if (Algo::BinarySearch(R.Version.Clock,T)==INDEX_NONE) Out.Add(T);
		return true;
	};
	for (const auto& P:Parts)
	{
		if (!P.Retained.IsEmpty() || P.Unversioned || P.ReferenceOnly) return;
		for (int I=1;I<P.Times.Num();++I)
		{
			const auto A=P.Times[I-1],B=P.Times[I];
			FRational Mid,Q;
			if (!Insert(A,B,Times,Mid)) continue;
			if (Times.Num()>Limit) return;
			if (Quarters.Num()<=Limit)
			{
				Insert(A,Mid,Quarters,Q);
				Insert(Mid,B,Quarters,Q);
			}
		}
	}
	if (Times.IsEmpty() && Quarters.IsEmpty()) return;
	R.ExtraTimes=Times.Array();
	if (Quarters.Num()<=Limit)
	{
		const int32 Count=R.ExtraTimes.Num();
		for (auto T:Quarters) if (!Times.Contains(T)) R.ExtraTimes.Add(T);
		if (R.ExtraTimes.Num()>Limit) R.ExtraTimes.SetNum(Count);
	}
	R.ExtraTimes.Sort();
	if (R.ExtraTimes.Num()!=Times.Num())
	{
		SecondaryGrid.Init(false,R.ExtraTimes.Num());
		for (int32 I=0;I<R.ExtraTimes.Num();++I) SecondaryGrid[I]=!Times.Contains(R.ExtraTimes[I]);
	}
	R.Extras.SetNum(R.ExtraTimes.Num());
	R.ExtraBytes=R.Extras.GetAllocatedSize()+R.ExtraTimes.GetAllocatedSize();
	R.Memory+=R.ExtraBytes;
	Room(0);
}

void FHistory::ReleaseExtras()
{
	SecondaryGrid.Empty();
	Next->Memory-=Next->ExtraBytes;
	Next->ExtraBytes=0;
	Next->ExtraTimes.Empty();
	Next->Extras.Empty();
}

static int64 Payload(const FFrameState& F)
{
	int64 N=F.Q.GetAllocatedSize()+F.V.GetAllocatedSize()+F.Unwrapped.GetAllocatedSize()+F.Patches.GetAllocatedSize();
	for (const auto& P:F.Patches)
	for (const auto& Side:P.Skin) N+=Side.Bones.GetAllocatedSize();
	return N;
}

void FHistory::DropFineGrid()
{
	if (!SecondaryGrid.Num()) return;
	auto& R=*Next;
	int32 Out=0;
	R.Memory-=R.ExtraBytes;
	R.ExtraBytes=0;
	for (int I=0;I<R.Extras.Num();++I)
	{
		if (SecondaryGrid[I]) continue;
		if (Out!=I)
		{
			R.ExtraTimes[Out]=R.ExtraTimes[I];
			R.Extras[Out]=MoveTemp(R.Extras[I]);
		}
		R.ExtraBytes+=Payload(R.Extras[Out++]);
	}
	R.ExtraTimes.SetNum(Out);
	R.Extras.SetNum(Out);
	R.ExtraBytes+=R.ExtraTimes.GetAllocatedSize()+R.Extras.GetAllocatedSize();
	R.Memory+=R.ExtraBytes;
	SecondaryGrid.Empty();
}

void FHistory::Collect(FRational At,FRational End,const TArray<FLoadPatch>& Loads,
	TFunctionRef<void(FRational,FState&)> Observe)
{
	if (!Next || !Next->ExtraBytes) return;
	auto& R=*Next;
	for (int I=Algo::UpperBound(R.ExtraTimes,At);I<R.ExtraTimes.Num() && R.ExtraTimes[I]<=End;++I)
	{
		const int OldCount=R.ExtraTimes.Num();
		const auto Time=R.ExtraTimes[I];
		auto& Frame=R.Extras[I];
		const int64 Before=Payload(Frame);
		Observe(R.ExtraTimes[I],Frame);
		Frame.Patches=Loads;
		Frame.Observed=true;
		const int64 Delta=Payload(Frame)-Before;
		R.Memory+=Delta;R.ExtraBytes+=Delta;
		if (R.ExtraBytes>24ll*1024*1024) DropFineGrid();
		if (R.ExtraBytes>24ll*1024*1024) { ReleaseExtras();return; }
		// A repeated half step overwrites the coarse sample before publication.
		Room(0);
		// Dropping the finer level compacts both arrays. Resume at
		// the first surviving observation beyond this exact instant.
		if (OldCount!=R.ExtraTimes.Num()) I=Algo::UpperBound(R.ExtraTimes,Time)-1;
	}
}

bool FHistory::SelectGrid(const FRecording& Source)
{
	const auto& Law=Next->Version;
	const auto& Times=Source.Version.Clock;
	if (Source.Marks.IsEmpty() || Source.Marks.Last()->Index+1!=Times.Num() ||
		Source.States.Num()!=Times.Num() || !Law.SameSections(Source.Version) ||
		Law.Clock.Last()!=Times.Last()) return false;
	TArray<int32> Pick;
	Pick.Reserve(Law.Clock.Num());
	for (const auto Time:Law.Clock)
	{
		const int K=Algo::BinarySearch(Times,Time);
		if (K!=INDEX_NONE) { Pick.Add(K);continue; }
		const int J=Algo::BinarySearch(Source.ExtraTimes,Time);
		if (J==INDEX_NONE || !Source.Extras[J].Observed) return false;
		Pick.Add(-1-J);
	}
	// An entry at the LEFT end of an accepted drift is recorded by
	// its owning page, which may be the next page on the read clock.
	// Regroup the actual event stream once, independent of page ownership.
	EventBins.SetNum(Law.Clock.Num());
	for (const auto& Frame:Source.States)
	for (const auto& Event:Frame.Events)
	{
		const int I=Algo::LowerBound(Law.Clock,Event.Time);
		EventBins[FMath::Min(I,Law.Clock.Num()-1)].Add(&Event);
	}
	SourceIndices=MoveTemp(Pick);
	return true;
}

const FFrameState* FHistory::Regrid(int32 At)
{
	const int K=SourceIndices[At];
	const auto& Source=*Previous;
	const auto& Sample=K>=0?Source.States[K]:Source.Extras[-1-K];
	const auto& Edges=EventBins[At];
	if (Sample.Events.IsEmpty() && Edges.IsEmpty()) return &Sample;
	Scratch=Sample;
	Scratch.Events.Reset(Edges.Num());
	for (const auto* Event:Edges) Scratch.Events.Add(*Event);
	return &Scratch;
}
}
}
