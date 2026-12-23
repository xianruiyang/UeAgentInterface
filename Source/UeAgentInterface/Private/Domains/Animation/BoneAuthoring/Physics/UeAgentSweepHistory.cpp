#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSweepHistory.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSkinContact.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactGeometry.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
void FSweepHistory::Begin(Input::FRational From,Input::FRational To)
{
	Active.Reset();
	Current.From=From;Current.To=To;
	Previous=nullptr;
	if (!Old) return;
	// Estimates can retry at an earlier time; never assume a monotone cursor.
	while (Cursor>0 && Old->Slices[Cursor-1].From>=From) --Cursor;
	while (Old->Slices.IsValidIndex(Cursor) && Old->Slices[Cursor].From<From) ++Cursor;
	if (!Old->Slices.IsValidIndex(Cursor)) return;
	const auto& Slice=Old->Slices[Cursor];
	if (Slice.From==From && Slice.To==To) Previous=&Slice;
}

void FSweepHistory::Prepare(const FScene& S,const FContactGeometry& G)
{
	const int32 N=S.Model.Axes.Num();
	Store=Next && Next->Bytes()<6*1024*1024;
	if (S.Step.Predicted.Num()!=N || G.Path.Initial.Num()!=N)
	{
		Store=false;
		Previous=nullptr;
	}
	if (!Previous && !Store) return;
	Values.SetNumUninitialized(N,EAllowShrinking::No);
	// Same version and exact rational times fix scale, static transforms,
	// joint bases, slide axes and prescribed root poses. Dynamic paths also
	// depend on the integrated tangent, even for equal endpoint orientations.
	for (int I=0;I<N;++I)
		Values[I]={G.Path.Initial[I],S.State.Q[I],S.Step.Predicted[I]};
	if (!Previous) return;
	Matches.Init(false,S.Model.Links.Num());
	const auto* Batch=Old->Signals.GetData()+Previous->Start;
	for (int I=0;I<S.Model.Links.Num();++I)
	{
		const auto& Link=S.Model.Links[I];
		bool Same=Link.Parent==INDEX_NONE || Matches[Link.Parent];
		if (Same) for (int A:Link.Axes) if (Values[A]!=Batch[A]) {Same=false;break;}
		Matches[I]=Same;
	}
}

bool FSweepHistory::Reuse(int I,int J,const FContactGeometry& G)
{
	const FIntPoint Pair(I,J);
	if (Store) Active.Add(Pair);
	if (!Previous) return false;
	const auto Clear=[&](int Id)
	{
		const auto& P=G.Proxies[Id];
		if (P.Skin<0) return Matches.IsValidIndex(P.Node) && Matches[P.Node];
		const auto& Patch=G.Skins->Patches[P.Skin];
		const auto& Root=Patch.BVH[0];
		for (int K=Root.Offset;K<Root.Offset+Root.Count;++K)
			if (!Matches[Patch.Spans[K].Node]) return false;
		return true;
	};
	if (!Clear(I) || !Clear(J)) {++Changed;return false;}
	const auto Pairs=MakeArrayView(Old->Pairs).Slice(Previous->FirstPair,Previous->Count);
	if (!Pairs.Contains(Pair)) {++NewPair;return false;}
	++Reused;
	return true;
}

void FSweepHistory::Accept()
{
	if (!Store || !Next || Active.IsEmpty()) return;
	Current.Start=Next->Signals.Num();
	Current.FirstPair=Next->Pairs.Num();
	Current.Count=Active.Num();
	Next->Signals.Append(Values);
	Next->Pairs.Append(Active);
	Next->Slices.Add(Current);
}
}
