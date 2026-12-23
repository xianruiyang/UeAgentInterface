#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
void FStep::Couple(const FModel& Model,int A,int B)
{
	if (A<0 || B<0 || Model.Blocks.Num()<2) return;
	const auto& X=Model.Links[A].Path;
	const auto& Y=Model.Links[B].Path;
	if (X.IsEmpty() || Y.IsEmpty()) return;
	const int Left=Model.Axes[X[0]].Block,Right=Model.Axes[Y[0]].Block;
	if (Left!=Right) Connections.Emplace(Left,Right);
}

// Collapse only reciprocal dependencies. A read from a free body does
// not confer authority to actuate it. Components are rebuilt from the
// current rows and signals so that removal and release can split a group.
namespace IslandOrder
{
using FList=TArray<int32,TInlineAllocator<3>>;
static void Collapse(TArray<int32>& Ids,TConstArrayView<FIntPoint> Reads,TArray<int32>& Order,
	TArray<FIntPoint>& Consumers,int32& Cycles)
{
	Order.Reset();
	Consumers.Reset();
	const int N=Ids.Num();
	if (Reads.IsEmpty())
	{
		for (int I=0;I<N;++I) if (Ids[I]==I) Order.Add(I);
		return;
	}
	TArray<FList,TInlineAllocator<8>> Out,In;
	Out.SetNum(N);In.SetNum(N);
	for (FIntPoint Edge:Reads)
	{
		const int L=Ids[Edge.X],R=Ids[Edge.Y];
		if (L==R) continue;
		Out[L].Add(R); In[R].Add(L);
	}
	// Iterative two-pass DFS: large custom skeletons do not use the
	// process call stack. First pass orders components by finish time.
	TBitArray<> Seen(false,N);
	TArray<FIntPoint,TInlineAllocator<16>> Path;
	TArray<int32,TInlineAllocator<16>> Finish;
	for (int Root=0;Root<N;++Root)
	{
		if (Seen[Root] || Ids[Root]!=Root) continue;
		Seen[Root]=true;Path.Emplace(Root,0);
		while (!Path.IsEmpty())
		{
			auto& P=Path.Last();
			if (P.Y>=Out[P.X].Num())
			{
				Finish.Add(P.X);Path.Pop(EAllowShrinking::No);
				continue;
			}
			const int Next=Out[P.X][P.Y++];
			if (!Seen[Next]) { Seen[Next]=true;Path.Emplace(Next,0); }
		}
	}
	TArray<int32,TInlineAllocator<16>> Group,Owner;
	Owner.Init(INDEX_NONE,N);
	for (int K=Finish.Num()-1;K>=0;--K)
	{
		const int Root=Finish[K];
		if (Owner[Root]>=0) continue;
		Group.Reset();Group.Add(Root);
		Owner[Root]=Root;
		int Min=Root;
		for (int J=0;J<Group.Num();++J)
			for (int A:In[Group[J]]) if (Owner[A]<0)
			{
				Owner[A]=Root;
				Min=FMath::Min(Min,A);
				Group.Add(A);
			}
		if (Group.Num()>1) ++Cycles;
		for (int A:Group) Owner[A]=Min;
		Order.Add(Min);
	}
	for (int& Id:Ids) Id=Owner[Id];
	for (FIntPoint Edge:Reads)
		if (Ids[Edge.X]!=Ids[Edge.Y]) Consumers.Emplace(Ids[Edge.X],Ids[Edge.Y]);
}
}

// Potential crossings are checked on the swept clock. Only actual
// coupling rows enter impulse batches. Stable row identities do not
// depend on their processing order.
void FStep::Partition(const FModel& Model,const TArray<FRow>& Rows)
{
	const int N=Model.Blocks.Num();
	Swap(Islands,PreviousIslands);
	Islands.SetNumUninitialized(N,EAllowShrinking::No);
	for (int I=0;I<N;++I) Islands[I]=I;
	auto Find=[&](int I)
	{
		while (Islands[I]!=I)
		{
			Islands[I]=Islands[Islands[I]];
			I=Islands[I];
		}
		return I;
	};
	auto Merge=[&](int I,int J)
	{
		const int L=Find(I),R=Find(J);
		Islands[FMath::Max(L,R)]=FMath::Min(L,R);
	};
	auto Block=[&](const FEntry& E){return Model.Axes[E.Column].Block;};
	if (N>1)
	{
		for (const auto E:Connections) Merge(E.X,E.Y);
		int Group=INDEX_NONE;
		for (const auto& Row:Rows)
		{
			if (Row.Category!=FRow::ECategory::Friction) Group=INDEX_NONE;
			for (const auto& J:Row.J)
			{
				const int Index=Block(J);
				if (Group<0) Group=Index;
				else if (Index!=Group) Merge(Group,Index);
			}
		}
	}
	for (int I=0;I<N;++I) Islands[I]=Find(I);
	int Cycles=0;
	IslandOrder::Collapse(Islands,Reads,Order,Consumers,Cycles);
	const int Count=Order.Num();
	if (!N) Order.Add(0);
	DirectedPeak=FMath::Max(DirectedPeak,Consumers.Num());
	CyclicPeak=FMath::Max(CyclicPeak,Cycles);
	PeakIslands=FMath::Max(PeakIslands,Count);
	SmallestIslands=FMath::Min(SmallestIslands,Count);
	if (PreviousIslands.Num() && PreviousIslands!=Islands) ++Changes;
	Batches.SetNum(FMath::Max(1,N),EAllowShrinking::No);
	for (auto& B:Batches) B.Reset();
	for (int I=0;I<Rows.Num();)
	{
		const int First=I++;
		if (Rows[First].Category==FRow::ECategory::Retained || Rows[First].Category==FRow::ECategory::Lock) continue;
		while (I<Rows.Num() && Rows[I].Category==FRow::ECategory::Friction) ++I;
		int Destination=0;
		for (int K=First;K<I;++K) if (Rows[K].J.Num())
		{
			Destination=Islands[Block(Rows[K].J[0])];
			break;
		}
		for (int K=First;K<I;++K) Batches[Destination].Add(K);
	}
}
}
