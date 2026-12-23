#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalHistory.h"
#include "Misc/ScopeLock.h"
#include "Algo/Count.h"

namespace UE::UAI::BoneAuthoring::Dynamics::Playback
{
namespace Memo
{
static FCriticalSection Guard;
static TArray<TSharedPtr<const FRecording>> Recent;
static constexpr int64 Budget=64ll*1024*1024;
static int64 StateBytes(const FState& S)
{
	return S.Q.GetAllocatedSize()+S.V.GetAllocatedSize()+S.Unwrapped.GetAllocatedSize();
}
}

int64 FAccepted::Bytes() const
{
	int64 Sum=sizeof(FAccepted)+Stats.HeldStops.GetAllocatedSize()+Contacts.History.GetAllocatedSize()+Contacts.Totals.GetAllocatedSize()+Swept.GetAllocatedSize()+Islands.GetAllocatedSize()+
		Memo::StateBytes(Playback)+Totals.GetAllocatedSize()+Drives.GetAllocatedSize();
	Sum+=Stats.ErrorBranch.GetAllocatedSize()+Stats.Acceleration.GetAllocatedSize()+Contacts.Episodes.GetAllocatedSize();
	for (const auto& Item:Totals) Sum+=Item.Key.GetAllocatedSize();
	for (const auto& D:Drives) Sum+=D.Help.Bytes()+D.Guide.LockEntries.GetAllocatedSize();
	if (FirstTrial.Before) Sum+=FirstTrial.Before->Bytes();
	if (FirstTrial.After) Sum+=FirstTrial.After->Bytes();
	for (const auto& D:Drives) Sum+=D.Latches.GetAllocatedSize()+D.Entries.GetAllocatedSize()+D.Stats.Unpowered.GetAllocatedSize();
	for (const auto& P:Contacts.History)
		for (const auto& Skin:P.Skin) Sum+=Skin.Bones.GetAllocatedSize();
	return Sum;
}

// Compare public recurrence state, never padding, capacities, wall time or
// addresses of reconstructed acceleration structures. A conservative miss
// costs work. A false hit would change the motion or attribute stale reactions.
namespace Memo
{
template<class K,class V> static bool SameMap(const TMap<K,V>& A,const TMap<K,V>& B)
{
	if (A.Num()!=B.Num()) return false;
	for (const auto& E:A)
	{
		const auto* Other=B.Find(E.Key);
		if (!Other || !(*Other==E.Value)) return false;
	}
	return true;
}
static bool SameContact(const FContactMemory& A,const FContactMemory& B)
{
	return static_cast<const FContactState&>(A)==static_cast<const FContactState&>(B) && SameMap(A.Totals,B.Totals);
}
static bool SameDrive(const FDriveMemory& A,const FDriveMemory& B)
{
	if (A.Actions!=B.Actions && (!A.Actions || !B.Actions || *A.Actions!=*B.Actions)) return false;
	if (A.Help!=B.Help) return false;
	const auto& X=A.Stats;
	const auto& Y=B.Stats;
	if (A.Gains!=B.Gains || A.Predicted!=B.Predicted || A.RateResponses!=B.RateResponses || A.Entries!=B.Entries ||
		A.Guide.GuideAttempts!=B.Guide.GuideAttempts || A.Guide.GuideDriven!=B.Guide.GuideDriven ||
		A.Guide.GuideMissing!=B.Guide.GuideMissing || A.Guide.GuideError!=B.Guide.GuideError ||
		!SameMap(A.Guide.LockEntries,B.Guide.LockEntries) || A.Latches.Num()!=B.Latches.Num()) return false;
	for (int32 I=0;I<A.Latches.Num();++I)
	{
		const auto& P=A.Latches[I];
		const auto& Q=B.Latches[I];
		if (P.Key!=Q.Key || P.Value.GetTranslation()!=Q.Value.GetTranslation() ||
			P.Value.GetRotation()!=Q.Value.GetRotation() || P.Value.GetScale3D()!=Q.Value.GetScale3D()) return false;
	}
	return X.First==Y.First && SameMap(X.Unpowered,Y.Unpowered) &&
		static_cast<const FDriveTotals&>(X)==static_cast<const FDriveTotals&>(Y);
}
static bool SameStep(const FAccepted& A,const FAccepted& B)
{
	// Number of actual operations may differ when a clear sweep is reused.
	// All physical data, cut counts and accepted step decisions must agree.
	auto Comparable=A.Geometry;
	Comparable.DistanceCalls=B.Geometry.DistanceCalls;
	Comparable.SweepTests=B.Geometry.SweepTests;
	if (A.Playback!=B.Playback || A.Stats!=B.Stats || A.Islands!=B.Islands || A.Swept!=B.Swept ||
		Comparable!=B.Geometry || A.IslandStats!=B.IslandStats || !SameContact(A.Contacts,B.Contacts) ||
		!SameMap(A.Totals,B.Totals) || A.Drives.Num()!=B.Drives.Num()) return false;
	for (int32 I=0;I<A.Drives.Num();++I) if (!SameDrive(A.Drives[I],B.Drives[I])) return false;
	for (int32 K=0;K<FStep::NumStages;++K) if (A.Pressure[K]!=B.Pressure[K]) return false;
	return true;
}
}

void FHistory::Begin(FScene& Scene,TConstArrayView<FParticipant> Parts,FContactGeometry& G,FIslandFrontier* Path,double MaterialStep,double Discovery,TConstArrayView<Input::FRational> Steps)
{
	Frontier=Path;
	if (Frontier) SavedUntil=Frontier->Through;
	Next=MakeShared<FRecording>();
	if (!Next->Version.Capture(Scene,Parts,Frontier!=nullptr,MaterialStep,Discovery))
	{
		Why=Next->Version.Bypass;
		Next.Reset();
		return;
	}
	Next->Version.Steps.Append(Steps);
	for (const auto& P:Parts) Next->Cast.Add(P.Clip->Alias);
	TArray<TSharedPtr<const FRecording>> Candidates;
	{
		FScopeLock Scope(&Memo::Guard);
		for (const auto& C:Memo::Recent)
			if (C->Cast==Next->Cast) Candidates.Add(C);
	}
	// Exact bytes, not package identity. Select the latest equally useful
	// predecessor. Expensive comparisons do not hold the publisher lock.
	for (int I=Candidates.Num()-1;I>=0;--I)
	{
		const auto& C=Candidates[I];
		++Considered;
		FString Reason;
		int TailIndex=INDEX_NONE;
		const int Last=Next->Version.Common(C->Version,Reason,TailIndex);
		// Common already checked all constant inputs, folded surfaces
		// and the first instant. Require the same event cuts and the
		// complete compiled law, even past the first different read.
		if (!Frontier && Last>=0 && Next->Version.Clock!=C->Version.Clock && SelectGrid(*C))
		{
			Previous=C; Resume=C->Marks.Last(); Same=true;
			SharedThrough=C->Version.Clock.Num()-1;
			Why=TEXT("resampled_drift"); Next.Reset();return;
		}
		if (Previous && Last<=SharedThrough) continue;
		Previous=C;
		Why=MoveTemp(Reason);
		SharedThrough=Last;
		PossibleTail=TailIndex;
		if (Last+1==Scene.Clock.Num()) break;
	}
	if (Previous)
	{
		const int32 Last=SharedThrough;
		for (const auto& Mark:Previous->Marks)
		{
			if (Mark->Index>Last) break;
			Resume=Mark;
		}
		Same=Resume && Resume->Index==Scene.Clock.Num()-1;
		if (Same) {Next.Reset();return;}
	}
	else Why=TEXT("cold");
	const int N=Scene.Clock.Num();
	Next->Memory=Next->Version.Bytes()+sizeof(FRecording)+int64(N)*(sizeof(FFrameState)+Memo::StateBytes(Scene.State));
	Next->Memory+=Next->Cast.GetAllocatedSize();
	for (const auto& Name:Next->Cast) Next->Memory+=Name.GetAllocatedSize();
	if (Next->Memory>Memo::Budget)
	{
		Why=TEXT("uncached_size");
		Next.Reset();
		return;
	}
	Next->States.Reserve(N);
	if (!Frontier && !Resume && PossibleTail<0) ScheduleExtras(Parts);
	if (G.Enabled && G.Proxies.Num()>1 && Scene.Model.Axes.Num() && Next->Memory<Memo::Budget*3/4)
	{
		G.Reuse=Sweeps=MakeShared<FSweepHistory>();
		if (Previous && (SharedThrough>=0 || Why==TEXT("motion_edit") || Why==TEXT("contribution_order")))
			Sweeps->Old=Previous->Clearances;
		Next->Clearances=Sweeps->Next=MakeShared<FSweepArchive>();
	}
	Stride=FMath::Max(1,FMath::DivideAndRoundUp(N,96));
	if (Resume)
	{
		for (const auto& Mark:Previous->Marks)
		{
			if (Mark->Index>Resume->Index) break;
			Keep(Mark);
		}
	}
}
// Save accepted trajectories at macro boundaries. A reused state alone
// cannot prove that a changed neighbour never crossed this motion.
bool FHistory::Cover(int32 At,const FFrameState* Recorded)
{
	if (!Frontier) return true;
	if (Recorded)
		for (const auto& S:Recorded->SweptPath)
			if (!Frontier->Stage(S.Begin,S.End,S.Hull)) return false;
	if (Next)
	{
		Batch.Reset();
		for (const auto& S:Frontier->Sweep)
		{
			if (S.End<=SavedUntil) continue;
			if (S.Begin!=SavedUntil) return false;
			Batch.Add(S);
			SavedUntil=S.End;
		}
		if (SavedUntil!=Frontier->Through || SavedUntil<Next->Version.Clock[At]) return false;
	}
	return true;
}
const FFrameState* FHistory::Prior(int32 At)
{
	if (!SourceIndices.IsEmpty()) return Regrid(At);
	return ((Resume && At<=Resume->Index) || (Tail>=0 && At>Tail))?&Previous->States[At]:nullptr;
}
const FAccepted* FHistory::Restore(int32 At) const
{
	if (!SourceIndices.IsEmpty()) return At==SourceIndices.Num()-1?Resume.Get():nullptr;
	if (Tail>=0 && At==Previous->States.Num()-1) return Previous->Marks.Last().Get();
	return Resume && At==Resume->Index?Resume.Get():nullptr;
}
void FHistory::MatchTrace(const Diagnostics::FPhysicalTrace& Trace)
{
	if (!Next) return;
	// The diagnostic ring already discarded these readings. Do not keep
	// an extra strong reference from playback. Every actual state and
	// every native event stays available independently of the ring.
	int32 I=0;
	for (auto& Frame:Next->States) if (Frame.Response)
	{
		if (Trace.Points.IsValidIndex(I) && Frame.Response==Trace.Points[I]) ++I;
		else
		{
			const auto Amount=Frame.Response->Bytes();
			Next->Memory-=Amount;
			DroppedTrace+=Amount;
			Frame.Response.Reset();
		}
	}
}

bool FHistory::Room(int64 Extra)
{
	// Space dense restart states progressively further apart. Losing a
	// restart costs a longer simulation prefix, never a missing sample.
	// Keep the incoming and terminal state whenever both fit.
	// Drop speculative reads before any real restart if necessary.
	if (Next->Memory+Extra>Memo::Budget) DropFineGrid();
	if (Next->Memory+Extra>Memo::Budget && Next->ExtraBytes) ReleaseExtras();
	while (Next->Memory+Extra>Memo::Budget && Next->Marks.Num()>1)
	{
		int32 Kept=1;
		for (int I=1;I<Next->Marks.Num();++I)
		{
			auto& Mark=Next->Marks[I];
			if (I&1) { Next->Memory-=Mark->Bytes()+sizeof(Mark); ++Thinned; }
			else Next->Marks[Kept++]=MoveTemp(Mark);
		}
		Next->Marks.SetNum(Kept,EAllowShrinking::No);
		Stride=FMath::Min<int64>(int64(Stride)*2,MAX_int32);
	}
	if (Next->Memory+Extra>Memo::Budget) return false;
	if (Next->Clearances && Next->Memory+Extra+Next->Clearances->Bytes()>Memo::Budget)
	{
		Sweeps->Next.Reset();
		Next->Clearances.Reset();
	}
	return true;
}

bool FHistory::Record(int32 At,const FState& State,const TArray<FLoadPatch>& Contacts,const TArray<FLoadTransition>& Edges,const TSharedPtr<const Diagnostics::FPhysicalReading>& Sample)
{
	if (!Next) return false;
	auto& Saved=Next->States.AddDefaulted_GetRef();
	Saved.Set(State,Contacts,Edges,Sample);
	if (Frontier)
	{
		Saved.SweptPath=MoveTemp(Batch);
		Next->Memory+=Saved.SweptPath.GetAllocatedSize();
	}
	if (Sample) Next->Memory+=Sample->Bytes();
	// A copied TArray does not inherit the producer's high-water mark.
	Next->Memory+=Saved.Patches.GetAllocatedSize()+Saved.Events.GetAllocatedSize();
	for (const auto& E:Saved.Events) for (const auto& Side:E.Patch.Skin) Next->Memory+=Side.Bones.GetAllocatedSize();
	for (const auto& Load:Saved.Patches) for (const auto& Side:Load.Skin) Next->Memory+=Side.Bones.GetAllocatedSize();
	if (!Room(0)) {Next.Reset();Why=TEXT("uncached_contacts");return false;}
	if (Tail>=0)
	{
		for (const auto& M:Previous->Marks) if (M->Index==At) {Keep(M);break;}
		return false;
	}
	return (!Resume || At>Resume->Index) && (At%Stride==0 || At+1==Next->Version.Clock.Num());
}
void FHistory::TryRejoin(const FAccepted& Mark)
{
	if (PossibleTail<0 || Tail>=0 || !Resume || Resume->Index<=0 || Mark.Index<PossibleTail ||
		Mark.Index<=Resume->Index || Mark.Index+1>=Previous->States.Num() ||
		Previous->Marks.Last()->Index+1!=Previous->States.Num()) return;
	++Compared;
	// A shared clock/prefix is insufficient. Compare both the displayed
	// sample and the complete integrator state on the same event side.
	if (static_cast<const FState&>(Previous->States[Mark.Index])!=
		static_cast<const FState&>(Next->States[Mark.Index])) return;
	for (const auto& Old:Previous->Marks)
	{
		if (Old->Index<Mark.Index) continue;
		if (Old->Index==Mark.Index && Memo::SameStep(Mark,*Old))
		{
			Tail=Mark.Index;
			SavedTailSteps=Previous->Marks.Last()->Drives[0].Stats.Steps-Mark.Drives[0].Stats.Steps;
		}
		break;
	}
}
void FHistory::Keep(TSharedPtr<const FAccepted> Mark)
{
	if (!Next) return;
	TryRejoin(*Mark);
	const auto Size=Mark->Bytes()+sizeof(Mark);
	if (!Room(Size)) return;
	Next->Memory+=Size;
	Next->Marks.Add(MoveTemp(Mark));
}
void FHistory::Publish()
{
	if (Same || (Next && !Next->Marks.IsEmpty() && Next->States.Num()==Next->Version.Clock.Num()))
	{
		TSharedPtr<const FRecording> Saved=Same?Previous:TSharedPtr<const FRecording>(Next);
		// One bounded cache for single scenes AND all lanes. Readers keep
		// immutable snapshots during replacement. Release old storage after
		// dropping the lock; eviction only costs a recomputation.
		TArray<TSharedPtr<const FRecording>> Discard;
		{
			FScopeLock Scope(&Memo::Guard);
			auto& List=Memo::Recent;
			List.RemoveSingle(Saved);
			List.Add(Saved);
			int64 Bytes=0;
			for (int I=List.Num()-1;I>=0;--I)
			{
				Bytes+=List[I]->RetainedBytes();
				if (Bytes>Memo::Budget || List.Num()-I>12)
				{
					Discard.Append(List.GetData(),I+1);
					List.RemoveAt(0,I+1,EAllowShrinking::No);
					break;
				}
			}
		}
	}
}
TSharedPtr<FJsonObject> FHistory::Describe(int32 Steps) const
{
	auto R=MakeShared<FJsonObject>();
	const auto* Recording=Same?Previous.Get():Next.Get();
	R->SetStringField(TEXT("match"),Why);
	R->SetNumberField(TEXT("versions_considered"),Considered);
	const int32 Reused=Resume ? Resume->Drives[0].Stats.Steps:0;
	R->SetNumberField(TEXT("reused_steps"),Reused+SavedTailSteps);
	R->SetNumberField(TEXT("recomputed_steps"),Steps-Reused-SavedTailSteps);
	if (Compared) R->SetNumberField(TEXT("suffix_checks"),Compared);
	if (Tail>=0)
	{
		R->SetNumberField(TEXT("suffix_steps"),SavedTailSteps);
		R->SetNumberField(TEXT("suffix_after_s"),Previous->Version.Clock[Tail].AsDouble());
	}
	R->SetNumberField(TEXT("checkpoints"),Recording?Recording->Marks.Num():0);
	R->SetNumberField(TEXT("state_bytes"),Recording?double(Recording->Memory):0.);
	if (Recording && Recording->ExtraBytes)
	{
		R->SetNumberField(TEXT("resample_bytes"),double(Recording->ExtraBytes));
		R->SetNumberField(TEXT("resample_slots"),Recording->ExtraTimes.Num());
	}
	if (!SourceIndices.IsEmpty())
	{
		R->SetNumberField(TEXT("sampled_from_drifts"),Algo::CountIf(SourceIndices,[](int I){return I<0;}));
		R->SetNumberField(TEXT("requested_samples"),SourceIndices.Num());
	}
	if (DroppedTrace) R->SetNumberField(TEXT("released_trace_bytes"),double(DroppedTrace));
	if (Thinned) R->SetNumberField(TEXT("thinned_checkpoints"),Thinned);
	if (Recording && Recording->Clearances) R->SetNumberField(TEXT("sweep_bytes"),double(Recording->Clearances->Bytes()));
	if (Sweeps && Sweeps->Old)
	{
		R->SetNumberField(TEXT("reused_clear_sweeps"),double(Sweeps->Reused));
		R->SetNumberField(TEXT("changed_sweeps"),double(Sweeps->Changed));
		R->SetNumberField(TEXT("new_pairs"),double(Sweeps->NewPair));
	}
	if (SharedThrough>=0 && Previous)
		R->SetNumberField(TEXT("equivalent_through_s"),Previous->Version.Clock[SharedThrough].AsDouble());
	if (Resume && Recording)
		R->SetNumberField(TEXT("prefix_samples"),Resume->Index+1);
	if (Resume)
	{
		R->SetNumberField(TEXT("restored_s"),Previous->Version.Clock[Resume->Index].AsDouble());
		R->SetNumberField(TEXT("material_points"),Resume->Contacts.History.Num());
	}
	return R;
}
}
