#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSkinContact.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Async/ParallelFor.h"
#include "HAL/PlatformProcess.h"
#include <atomic>

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace Separation
{
// A frame is immutable while its proxy pairs are being queried.
// Populate a given vertex or node only once. Dependencies go down the
// tree and then to vertices, so a producer never waits on its parent.
template<class T>
static FORCEINLINE void Publish(uint32& Storage,uint32 Tick,T&& Compute)
{
	std::atomic_ref<uint32> Stamp(Storage);
	uint32 Old=Stamp.load(std::memory_order_acquire);
	if (Old==Tick) return;
	for (;;)
	{
		if (Old!=MAX_uint32 && Stamp.compare_exchange_strong(Old,MAX_uint32,std::memory_order_acquire,std::memory_order_acquire))
		{
			Compute();
			Stamp.store(Tick,std::memory_order_release);
			return;
		}
		if (Old==MAX_uint32)
		{
			do { FPlatformProcess::YieldThread(); Old=Stamp.load(std::memory_order_acquire); }
			while (Old==MAX_uint32);
		}
		if (Old==Tick) return;
	}
}
// The largest displacement of a vertex under an affine change is
// attained at a corner of its local box. Translation and rotation can
// cancel at an offset pivot; bounding them independently loses that
// cancellation, prematurely expiring a whole front of separated pairs.
static double Excursion(const FVector& Delta,const FVector& X,const FVector& Y,const FVector& Z)
{
	const auto Peak=[&](const FVector& U)
	{
		return U.SizeSquared()+2.*FMath::Abs(Delta|U);
	};
	const FVector A=X+Y,B=X-Y;
	return FMath::Sqrt(Delta.SizeSquared()+FMath::Max(FMath::Max(Peak(A+Z),Peak(A-Z)),FMath::Max(Peak(B+Z),Peak(B-Z))));
}
static FTransform RelativeTo(const FTransform& T,const FSkinPatch::FFrame& Basis)
{
	return FTransform(Basis.Q.Inverse()*T.GetRotation(),Basis.Q.UnrotateVector(T.GetTranslation()-Basis.P),T.GetScale3D());
}
}

// A reference-space surface-area split gives narrow groups at joints.
// Morton order alone can split two local patches into many interleaved
// leaves. The ordering is private to this tree, never a material identity.
void FSkinPatch::Build()
{
	struct FBuildFace { FBox Box{ForceInit}; FVector Mid; int Face; };
	TArray<FBuildFace> Faces;
	Faces.Reserve(Region->Faces.Num());
	for (int ID:Region->SpatialOrder)
	{
		auto& T=Faces.AddDefaulted_GetRef();
		T.Face=ID;
		for (int K=0;K<3;++K) T.Box+=Region->Vertices[Region->Faces[ID].Vertices[K]].Reference;
		T.Mid=T.Box.GetCenter();
	}
	auto Divide=[&](int First,int Last)
	{
		const int Count=Last-First;
		if (Count<=3) return First+Count/2;
		constexpr int Bins=10;
		FBox Range(ForceInit);
		for (int J=First;J<Last;++J) Range+=Faces[J].Mid;
		double Best=MAX_dbl,Plane=0.;
		int Axis=INDEX_NONE;
		auto Area=[](const FBox& B)
		{
			const auto H=B.GetSize();
			return H.X*H.Y+H.Y*H.Z+H.Z*H.X;
		};
		for (int D=0;D<3;++D)
		{
			if (Range.Max[D]-Range.Min[D]<1.e-10) continue;
			const double Scale=Bins/(Range.Max[D]-Range.Min[D]);
			struct FBin { FBox Box{ForceInit}; int Size=0; };
			FBin Parts[Bins];
			for (int J=First;J<Last;++J)
			{
				auto& P=Parts[FMath::Min(Bins-1,int((Faces[J].Mid[D]-Range.Min[D])*Scale))];
				P.Box+=Faces[J].Box; ++P.Size;
			}
			double Prefix[Bins]{};
			FBox Left(ForceInit),Right(ForceInit);
			int N=0;
			for (int K=0;K<Bins-1;++K)
			{
				if (Parts[K].Size) {Left+=Parts[K].Box;N+=Parts[K].Size;}
				if (N) Prefix[K]=Area(Left)*N;
			}
			N=0;
			for (int K=Bins-1;K>0;--K)
			{
				if (!Parts[K].Size) continue;
				Right+=Parts[K].Box;N+=Parts[K].Size;
				if (FMath::Min(N,Count-N)<FMath::Max(1,Count/16)) continue;
				const double Cost=Prefix[K-1]+Area(Right)*N;
				if (Cost<Best) { Best=Cost; Axis=D; Plane=Range.Min[D]+K/Scale; }
			}
		}
		if (Axis<0) return First+Count/2;
		int Mid=First;
		for (int J=First;J<Last;++J)
			if (Faces[J].Mid[Axis]<Plane)
			{
				if (J!=Mid) Swap(Faces[J],Faces[Mid]);
				++Mid;
			}
		return Mid==First || Mid==Last?First+Count/2:Mid;
	};
	auto Branch=[&](auto&& Self,int First,int Last)->int
	{
		const int I=BVH.AddDefaulted();
		auto& N=BVH[I]; // Full capacity reserved before recursion.
		if (First+1==Last) N.Face=Faces[First].Face;
		else
		{
			const int Mid=Divide(First,Last);
			N.Left=Self(Self,First,Mid);
			N.Right=Self(Self,Mid,Last);
		}
		// A source box can greatly overestimate a group of triangles
		// near a rotating joint. Store exact sparse vertex sets for
		// small clusters. Larger groups use the conservative skin hull.
		if (!I || Last-First>=96)
		{
			TArray<FSpan,TInlineAllocator<8>> Local;
			for (int J=First;J<Last;++J)
				for (int K=0;K<3;++K)
					for (const auto& Term:Skin[Region->Faces[Faces[J].Face].Vertices[K]])
					{
						auto* Item=Local.FindByPredicate([&](const FSpan& V){return V.Node==Term.Node;});
						if (!Item) { Item=&Local.AddDefaulted_GetRef();Item->Node=Term.Node; }
						Item->Local+=Term.Local;
						Item->Weight=FMath::Max(Item->Weight,Term.Weight);
					}
			N.Offset=Spans.Num();
			N.Count=Local.Num();
			Spans.Append(Local);
		}
		else if (Last-First>=12)
		{
			N.Offset=Cluster.Num();
			for (int J=First;J<Last;++J)
				for (int K=0;K<3;++K)
				{
					const int V=Region->Faces[Faces[J].Face].Vertices[K];
					if (From[V]==uint32(I+1)) continue;
					From[V]=uint32(I+1);
					Cluster.Add(V);
				}
			N.Count=N.Offset-Cluster.Num();
		}
		return I;
	};
	From.Init(0,Skin.Num());
	BVH.Reserve(Faces.Num()*2-1);
	Branch(Branch,0,Faces.Num());
	From.Init(0,Skin.Num());
	To.Init(0,Skin.Num());
	Prev.SetNumUninitialized(Skin.Num());
	Next.SetNumUninitialized(Skin.Num());
	Relative.SetNum(BVH[0].Count);
	TrialRelative.SetNum(BVH[0].Count);
}

void FSkinPatch::Update(const FScene& S,bool Swept,TConstArrayView<FSkinMap> Map,bool Carry)
{
	Sweep=Swept;
	if (++Tick==MAX_uint32)
	{
		for (auto& X:BVH) X.Stamp=X.FromStamp=X.FinishStamp=0;
		To.Init(0,Skin.Num()); From.Init(0,Skin.Num());
		Tick=Sweep?2:1;
		Carry=false;
		VertexTick=1;
	}
	Now=Map;
	if (!Sweep)
	{
		Prior=Map;
		VertexTick=Tick;
		if (Carry)
		{
			// The entire skin map matched exactly. Lazily promote only
			// vertices and bounds actually computed in that sweep.
			VertexTick=Tick-1;
			Swap(Prev,Next); Swap(From,To);
			Start=End;
			Swap(Relative,TrialRelative);
			Bound(0);
			return;
		}
	}
	++End.Sample;
	// Measure candidate deformation directly from the last committed
	// material chart. A discarded proposal is not part of that path.
	auto& Destination=Sweep?TrialRelative:Relative;
	const auto& Origin=S.Step.World[Pivot];
	End.Q=Origin.GetRotation();
	End.P=Origin.GetTranslation();
	const auto Parity=Origin.GetScale3D();
	Handedness=Parity.X*Parity.Y*Parity.Z<0. ? -1. : 1.;
	FBox Extent(ForceInit);
	struct FShare { double Limit,Distance; };
	TArray<FShare,TInlineAllocator<16>> Shares;
	const auto& Root=BVH[0];
	for (int K=0;K<Root.Count;++K)
	{
		const auto& Item=Spans[Root.Offset+K];
		const auto& Before=Relative[K];
		const auto T=Separation::RelativeTo(S.Step.World[Item.Node],End);
		const FVector C=Item.Local.GetCenter(),E=Item.Local.GetExtent();
		const auto P=T.TransformPosition(C);
		FSkinMap Basis;
		Basis.Set(T);
		const auto Radius=E.X*Basis.AbsX+E.Y*Basis.AbsY+E.Z*Basis.AbsZ;
		Extent+=P-Radius;
		Extent+=P+Radius;
		if (Tick>1)
		{
			const double D=Separation::Excursion(P-Before.TransformPosition(C),
				E.X*(Basis.X-Before.TransformVector(FVector::XAxisVector)),
				E.Y*(Basis.Y-Before.TransformVector(FVector::YAxisVector)),
				E.Z*(Basis.Z-Before.TransformVector(FVector::ZAxisVector)));
			Shares.Add({Item.Weight,D});
		}
		Destination[K]=T;
	}
	End.Center=Extent.GetCenter();
	End.Extent=Extent.GetExtent();
	// Real skin weights are nonnegative, sum to one and each has
	// a known maximum on this patch. Fill the largest excursions
	// first to bound every weighted sum, even on mixed vertices.
	Shares.Sort([](const FShare& A,const FShare& B){return A.Distance>B.Distance;});
	double Remaining=1.,Distance=0.;
	for (const auto& Item:Shares)
	{
		const double Weight=FMath::Min(Item.Limit,Remaining);
		Distance+=Item.Distance*Weight;
		Remaining-=Weight;
		if (Remaining<=0.) break;
	}
	End.Travel=Start.Travel+Distance+1.e-12;
	if (!Sweep) Start=End;
	Bound(0);
}

void FSkinPatch::Position(int Id)
{
	auto Compute=[&](TConstArrayView<FSkinMap> World)
	{
		FVector X(0.);
		for (const auto& T:Skin[Id]) X+=World[T.Node].Point(T.Local)*T.Weight;
		return X;
	};
	Separation::Publish(From[Id],VertexTick,[&]{ Prev[Id]=Compute(Prior); });
	if (Sweep) Separation::Publish(To[Id],Tick,[&]{ Next[Id]=Compute(Now); });
}

const FSkinPatch::FNode& FSkinPatch::PublishBounds(FNode& N)
{
	Separation::Publish(N.Stamp,Tick,[&]
	{
		bool Left=N.FromStamp!=VertexTick;
		if (Left && N.FinishStamp==VertexTick) { N.Begin=N.Finish; Left=false; }
		N.FromStamp=VertexTick;
		N.FinishStamp=Sweep?Tick:0;
		if (!Left && !Sweep) { N.Finish=N.Begin; return; }
		if (!N.Count && N.Face<0)
		{
			const auto& A=Bound(N.Left);
			const auto& B=Bound(N.Right);
			if (Left) N.Begin=A.Begin+B.Begin;
			if (Sweep) N.Finish=A.Finish+B.Finish;
			else N.Finish=N.Begin;
			return;
		}
		if (Left) N.Begin.Init();
		if (Sweep) N.Finish.Init();
		if (N.Count<0)
		{
			for (int K=N.Offset;K<N.Offset-N.Count;++K)
			{
				const int V=Cluster[K];
				Position(V);
				if (Left) N.Begin+=Prev[V];
				if (Sweep) N.Finish+=Next[V];
			}
		}
		else if (N.Face<0)
		{
			for (int K=N.Offset;K<N.Offset+N.Count;++K)
			{
				const auto& A=Spans[K];
				if (Left) N.Begin+=Prior[A.Node].Box(A.Local);
				if (Sweep) N.Finish+=Now[A.Node].Box(A.Local);
			}
		}
		else
		{
			const auto& F=Region->Faces[N.Face];
			for (int K=0;K<3;++K)
			{
				const int V=F.Vertices[K];
				Position(V);
				if (Left) N.Begin+=Prev[V];
				if (Sweep) N.Finish+=Next[V];
			}
		}
		if (Left) N.Begin=N.Begin.ExpandBy(FContactGeometry::DistanceEpsilon);
		N.Finish=Sweep?N.Finish.ExpandBy(FContactGeometry::DistanceEpsilon):N.Begin;
	});
	return N;
}

FSkinPair& FMeshContacts::Query(int I,int J)
{
	auto& Owner=Queries.FindOrAdd(FIntPoint(I,J));
	if (!Owner) Owner=MakeUnique<FSkinPair>();
	return *Owner;
}

void FMeshContacts::Narrow(const FScene& S,FContactGeometry& G,int I,int J,FCrossing* Crossing)
{
	if (G.Proxies[J].Skin<0) Swap(I,J);
	Query(I,J).Run(S,G,Patches,I,J,Crossing,Epoch);
}
void FMeshContacts::Queue(int I,int J,int RigidBefore)
{
	Work.Add({&Query(I,J),I,J,RigidBefore,{}});
}

void FMeshContacts::Dispatch(const FScene& Scene,const FContactGeometry& G,const FCrossing* Limit)
{
	// A job owns the moving front, witnesses and fold proof for just one
	// material pair. Neither the broad-phase order nor the source surfaces
	// change while these workers use them.
	auto Run=[&](FSweep& Item)
	{
		const auto BeforeArc=Item.Query->ArcProbes,BeforeFaces=Item.Query->ExactQueries,BeforeNodes=Item.Query->Visited;
		const double Before=Item.Query->JobSeconds;
		if (Limit) Item.Candidate.Fraction=Limit->Fraction;
		Item.Query->Run(Scene,G,Patches,Item.A,Item.B,Limit?&Item.Candidate:nullptr,Epoch);
		Item.Span=Item.Query->JobSeconds-Before;
		// Static overlap and time-of-impact traversal have quite different
		// working sets. Only the ordering of jobs depends on this estimate.
		Item.Query->LastCost[Limit?1:0]=Item.Query->Visited-BeforeNodes+
			4*(Item.Query->ExactQueries-BeforeFaces)+12*(Item.Query->ArcProbes-BeforeArc);
	};
	// A distant pair often has an empty front. Dispatching a separate
	// task for every one of these is more costly than checking the cut.
	const int Kind=Limit?1:0;
	int64 Visits=0,MaxCost=0;
	for (const auto& Item:Work)
	{
		const int64 Cost=Item.Query->LastCost[Kind];
		Visits+=Cost;
		MaxCost=FMath::Max(MaxCost,Cost);
	}
	// Estimate only work outside the most expensive pair. The static
	// pass has no path samples in its estimate, but still constructs
	// witnesses and proves local folds on the actual material triangles.
	if (Work.Num()<8 || Faces<4096 || Visits-MaxCost<192)
	{
		for (auto& Item:Work)
		{
			if (Input::FNativePhase::Cancelled()) return;
			Run(Item);
		}
		return;
	}
	if (Limit) ++Dispatches; else ++StaticDispatches;
	Schedule.Reset(Work.Num());
	for (int I=0;I<Work.Num();++I) Schedule.Add(I);
	Schedule.Sort([&](int A,int B){ return Work[A].Query->LastCost[Kind]>Work[B].Query->LastCost[Kind]; });
	const auto Stop=Input::FNativePhase::StopPredicate();
	// Retain a separate scheduling unit for every expensive query. At
	// the cheap end of the queue most pairs only validate a certificate;
	// several of them can share a task and its cancellation context.
	int Heavy=0;
	while (Heavy<Schedule.Num() && Work[Schedule[Heavy]].Query->LastCost[Kind]>=32) ++Heavy;
	constexpr int Chunk=8;
	const int DispatchCount=Heavy+FMath::DivideAndRoundUp(Schedule.Num()-Heavy,Chunk);
	ParallelFor(TEXT("UaiMaterialPairs"),DispatchCount,1,[&](int K)
	{
		Input::FNativePhase Phase(nullptr,nullptr,[&]{return Stop && Stop();});
		const int First=K<Heavy?K:Heavy+(K-Heavy)*Chunk;
		const int Last=K<Heavy?K+1:FMath::Min(First+Chunk,Schedule.Num());
		for (int Q=First;Q<Last;++Q)
		{
			if (Stop && Stop()) return;
			Run(Work[Schedule[Q]]);
		}
	},EParallelForFlags::Unbalanced);
	double Peak=0.;
	for (const auto& Item:Work) Peak=FMath::Max(Peak,Item.Span);
	Critical+=Peak;
}

void FMeshContacts::Collect(const FScene& Scene,FContactGeometry& G)
{
	if (Work.IsEmpty()) return;
	const double Start=FPlatformTime::Seconds();
	Dispatch(Scene,G,nullptr);
	if (Input::FNativePhase::Cancelled()) {Work.Reset();return;}
	// Interleave rigid witnesses at precisely their original positions.
	// Contact ordering is observable in the finite-iteration friction solve.
	int Total=0;
	for (const auto& Item:Work)
	{
		Total+=Item.Query->Witnesses.Num();
		G.Adjacent.Append(Item.Query->Adjacent);
		G.Arrival=FMath::Min(G.Arrival,Item.Query->Arrival);
		if (Item.Query->Nearest) G.Proximity.Add(*Item.Query->Nearest);
	}
	if (Total)
	{
		Swap(Rigid,G.Patches);
		G.Patches.Reset(Rigid.Num()+Total);
		int Next=0;
		for (const auto& Item:Work)
		{
			const auto& Found=Item.Query->Witnesses;
			if (Found.IsEmpty()) continue;
			while (Next<Item.RigidBefore) G.Patches.Add(MoveTemp(Rigid[Next++]));
			G.Patches.Append(Found);
			++G.InitialContacts;
			if (Found.Num()>G.MaxPatch) {G.MaxPatch=Found.Num();G.Largest={Item.A,Item.B};}
		}
		while (Next<Rigid.Num()) G.Patches.Add(MoveTemp(Rigid[Next++]));
		Rigid.Reset();
	}
	Work.Reset();
	StaticWork+=FPlatformTime::Seconds()-Start;
}

void FMeshContacts::Sweeps(const FScene& Scene,FContactGeometry& G,FCrossing& Earliest)
{
	if (Work.IsEmpty()) return;
	const double Start=FPlatformTime::Seconds();
	Jobs+=Work.Num();
	G.SweepTests+=Work.Num();
	Dispatch(Scene,G,&Earliest);
	double Entry=Earliest.AdditionalEntry;
	for (const auto& Item:Work)
	{
		const auto& Hit=Item.Candidate;
		Entry=FMath::Max(Entry,Hit.AdditionalEntry);
		if (Hit.A<0) continue;
		if (!Hit.Uncertain) { ++G.Hits; G.FirstCross=FMath::Min(G.FirstCross,Hit.Fraction); }
		if (Hit.Fraction<Earliest.Fraction) Earliest=Hit;
	}
	Earliest.AdditionalEntry=Entry;
	Work.Reset();
	SweepWork+=FPlatformTime::Seconds()-Start;
}

void FSkinFront::Advance(const FSkinPatch::FFrame& A,const FSkinPatch::FFrame& B,bool Trial)
{
	const FVector NewOffset=A.Q.UnrotateVector(B.P-A.P);
	const FQuat NewRotation=A.Q.Inverse()*B.Q;
	const double Travel=A.Travel+B.Travel;
	// A skin sample or a rigid left-state epoch proves the chart's
	// identity. An uncommitted rigid endpoint has no such ticket.
	const bool Returning=!Trial && LeftA && LeftB && A.Sample==LeftA && B.Sample==LeftB;
	if (Trial)
	{
		LeftA=SampleA;LeftB=SampleB;
		LeftMotion=Motion;
	}
	else
	{
		LeftA=LeftB=0;
		if (Returning)
		{
			// A new certificate was issued at Motion with margin m at the
			// proposed end. Back at LeftMotion only m - travel is proved.
			// The other certificates never left the same accepted pose.
			const double Cost=2.*(Motion-LeftMotion)+1.e-12;
			for (int I:Occupied)
			{
				auto& Bin=Bins[I];
				if (Bin.WrittenAt<=LeftMotion) continue;
				Bin.Until-=Cost;
				Bin.WrittenAt=LeftMotion;
				Earliest=FMath::Min(Earliest,Bin.Until);
			}
			Motion=LeftMotion;
		}
	}
	// A pair may have seen a discarded candidate, or it may have skipped
	// that entire pass. For different samples go back to its own anchor
	// and forward through the accepted path, then take the new trial.
	// Promotion of the exact same sample costs no material displacement.
	const double Deformation=A.Sample==SampleA && B.Sample==SampleB ? 0. :
		TrialExcursion+FMath::Abs(Travel-OriginTravel);
	if (!Returning && SampleB && (Deformation!=0. || NewOffset!=Offset || Rotation!=NewRotation))
	{
		// u' - u = (o'-o) + (R'-R)b' + R(b'-b). Only the
		// NEW patch needs to be inside this box. The last term is
		// bounded by material travel in B's chart.
		const auto Difference=[&](const FVector& P){return NewRotation.RotateVector(P)-Rotation.RotateVector(P);};
		auto Reach=[](const FSkinPatch::FFrame& Box,FVector Shift,auto&& Turn)
		{
			return Separation::Excursion(Shift+Turn(Box.Center),
				Box.Extent.X*Turn(FVector::XAxisVector),Box.Extent.Y*Turn(FVector::YAxisVector),
				Box.Extent.Z*Turn(FVector::ZAxisVector));
		};
		double D=Reach(B,NewOffset-Offset,Difference);
		// The same separation is a length in either material chart.
		// Inverting the relative transform gives another bound on its
		// change, using A's box instead. An external rigid primitive
		// has no material box here and must use its own chart only.
		if (!A.Extent.IsZero() && Count>96)
		{
			const auto Reverse=[&](const FVector& P){return NewRotation.UnrotateVector(P)-Rotation.UnrotateVector(P);};
			D=FMath::Min(D,Reach(A,Rotation.UnrotateVector(Offset)-NewRotation.UnrotateVector(NewOffset),Reverse));
		}
		Motion+=Deformation+D+1.e-12;
	}
	Offset=NewOffset;
	Rotation=NewRotation;
	SampleA=A.Sample;SampleB=B.Sample;
	if (Trial) TrialExcursion=FMath::Abs(Travel-OriginTravel);
	else { OriginTravel=Travel; TrialExcursion=0.; }
}

int FSkinFront::Begin(const FSkinPatch& A,const FSkinPatch& B,TArray<FIntPoint>& Pending,bool Sweep,double Band)
{
	Advance(A.Start,B.Start,false);
	if (Sweep) Advance(A.End,B.End,true);
	// In the moving chart, every material difference changes by at most
	// Motion since its certificate. On a world-linear sweep, interpolating
	// the two chart rotations preserves at least cos(theta/2) of its length.
	// For a larger turn inspect every entry, including on a rejected trial.
	const bool InspectAll=Sweep && (FMath::Abs(A.Start.Q|A.End.Q)<.9 || FMath::Abs(B.Start.Q|B.End.Q)<.9);
	return Restore(Pending,Band,InspectAll,0);
}

int FSkinFront::BeginRigid(const FTransform& First,const FTransform& Last,const FSkinPatch& B,
	TArray<FIntPoint>& Pending,bool Sweep,double Band,double Arc,uint64 Epoch,bool Invariant)
{
	// Transport the surface into the rigid body's chart. A support
	// certificate relies on invariant scale; mixing scale invalidates it.
	const bool Resize=Scale!=First.GetScale3D() || (Sweep && Scale!=Last.GetScale3D());
	Scale=Sweep?Last.GetScale3D():First.GetScale3D();
	FSkinPatch::FFrame Frame;
	Frame.P=First.GetTranslation();
	if (!Invariant) Frame.Q=First.GetRotation();
	Frame.Sample=Epoch;
	Advance(Frame,B.Start,false);
	if (Sweep)
	{
		Frame.P=Last.GetTranslation();
		if (!Invariant) Frame.Q=Last.GetRotation();
		Frame.Sample=0;
		Advance(Frame,B.End,true);
	}
	const bool Inspect=Resize || (Sweep && !Invariant && FMath::Abs(First.GetRotation()|Last.GetRotation())<.9);
	return Restore(Pending,Band+Arc,Inspect,INDEX_NONE);
}

int FSkinFront::Restore(TArray<FIntPoint>& Pending,double Band,bool InspectAll,int Root)
{
	// A moving front only splits. Rebuild from the roots when a new
	// contact region has made the inherited partition considerably finer
	// than its last complete traversal. This changes visit order only.
	if (RebuildAt==0) RebuildAt=FMath::Max(96,Count+Count/2);
	if (Bins.IsEmpty() || Count>RebuildAt)
	{
		RebuildAt=0;
		if (Bins.IsEmpty()) Bins.SetNum(1+8*23);
		else { ++Restarts; for (int I:Occupied) Bins[I].Pairs.Reset(); }
		Earliest=DBL_MAX;
		Occupied.Reset();
		Count=0;
		Pending.Emplace(Root,0);
		return 0;
	}
	const double Threshold=Motion+Band;
	if (!InspectAll && Earliest>Threshold) {++FastReturns;return Count;}
	Earliest=DBL_MAX;
	int Left=0;
	for (int I:Occupied)
	{
		auto& Bin=Bins[I];
		if (!InspectAll && Bin.Until>Threshold)
		{
			Earliest=FMath::Min(Earliest,Bin.Until);
			Occupied[Left++]=I;
			continue;
		}
		Pending.Append(Bin.Pairs);
		Count-=Bin.Pairs.Num();
		Expired+=Bin.Pairs.Num();
		Bin.Pairs.Reset();
	}
	Occupied.SetNum(Left,EAllowShrinking::No);
	return Count;
}
void FSkinFront::Retain(FIntPoint Pair,double Lower)
{
	// Restore inspects all entries if |dot(q0,q1)| < .9. Otherwise the
	// smallest singular value of the interpolated chart rotation is at
	// least sqrt((1+.9)/2) > .9746. Apply the same fixed margin to both
	// kinds of front. Relative material motion and arc are charged in full.
	const double Margin=FMath::Max(0.,.97*Lower-2.*FContactGeometry::DistanceEpsilon);
	// The old minimum over an entire octave expired freshly inserted
	// certificates whenever the oldest one ran out. Group by actual
	// expiry within the octave. Capacity affects work only: collisions
	// in a bucket still select the earlier certified distance.
	int K=0;
	if (Margin>=1.e-7)
	{
		const uint32 Level=FMath::Min(22u,FMath::FloorLog2(uint32(FMath::Min(Margin*1.e7,1.e7))));
		const double Cell=(1u<<Level)*.25e-7;
		const uint32 Slot=uint32(FMath::FloorToInt64((Motion+Margin)/Cell))&7u;
		K=1+int(Level*8u+Slot);
	}
	checkSlow(Bins.IsValidIndex(K));
	auto& Bin=Bins.GetData()[K];
	Bin.WrittenAt=Motion;
	if (Bin.Pairs.IsEmpty()) {Bin.Until=Motion+Margin; Occupied.Add(K);}
	else Bin.Until=FMath::Min(Bin.Until,Motion+Margin);
	Earliest=FMath::Min(Earliest,Bin.Until);
	Bin.Pairs.Add(Pair);
	++Count;
}
}
