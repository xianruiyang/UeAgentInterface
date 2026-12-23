#include "Domains/Animation/BoneAuthoring/Pose/UeAgentRelationLayout.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneRelations.h"

namespace UE::UAI::BoneAuthoring::Relations
{
namespace
{
double SignOf(const FBundle& S){return ((S.Forward^S.Across)|S.Inward)<0.?-1.:1.;}
void Neighborhood(const FBundle& S,TArray<TPair<int,int>>& Edges)
{
	// Relative neighborhood graph for a fan, loop, or uncalibrated ordering.
	for (int i=0;i<S.Strands.Num();++i) for (int j=0;j<i;++j)
	{
		const FVector A=S.Strands[i].Tip,B=S.Strands[j].Tip;
		const double Dist=FVector::DistSquared(A,B);
		bool Blocked=false;
		for (int k=0;k<S.Strands.Num();++k) if (k!=i && k!=j)
		{
			const FVector X=S.Strands[k].Tip;
			if (FMath::Max(FVector::DistSquared(A,X),FVector::DistSquared(B,X))<Dist) {Blocked=true;break;}
		}
		if (!Blocked) Edges.Emplace(j,i);
	}
}
}
void FLayout::Build(const FRequest& Request,const FBundle (&S)[2])
{
	*this=FLayout{};
	Linear=S[0].Ordered && S[1].Ordered;
	// Outward normals oppose one another in the meeting frame. Reversing a strand
	// list depends on chirality, never on mesh index, bone spelling or camera.
	Sign[0]=SignOf(S[0]); Sign[1]=-SignOf(S[1]);
	TArray<FSlot> Rows[2];
	for (int k=0;k<2;++k)
	{
		if (!Linear) Neighborhood(S[k],Links[k]);
		for (int j=0;j<S[k].Strands.Num();++j)
		{
			const auto& B=S[k].Strands[j];
			if (B.Offset && S[k].Ordered) continue;
			Rows[k].Add({k,j,B.Station*Sign[k],B.HalfWidth,0.});
			Scale+=B.HalfWidth;
		}
		Rows[k].StableSort([](const FSlot& A,const FSlot& B){return A.Center<B.Center;});
		if (Linear) for (int j=1;j<Rows[k].Num();++j) Links[k].Emplace(Rows[k][j-1].Strand,Rows[k][j].Strand);
	}
	const int N=Rows[0].Num()+Rows[1].Num();
	if (!N) return;
	Scale/=N;
	if (Scale<UE_SMALL_NUMBER) Scale=FMath::Max(UE_SMALL_NUMBER,(S[0].Length+S[1].Length)/N);
	if (Request.Pattern!=EPattern::Interleave) return;
	struct FState {FPermutation Choice;int End[2]={};};
	TArray<FState> States;
	States.AddDefaulted();
	for (int i=0;i<N;++i)
	{
		TArray<FState> Next;
		for (const auto& Previous:States) for (int k=0;k<2;++k)
		{
			if (!Rows[k].IsValidIndex(Previous.End[k])) continue;
			FState State=Previous;
			auto& P=State.Choice;
			auto Current=Rows[k][State.End[k]++];
			const auto& Strand=S[k].Strands[Current.Strand];
			const int Required=Request.Order.IndexOfByPredicate([&](const auto& V){return V.Key==k && V.Value==Strand.Id;});
			if (Required!=INDEX_NONE)
				for (const auto& Old:P.Slots)
					if (Request.Order.IndexOfByPredicate([&](const auto& V){return V.Key==Old.Side && V.Value==S[Old.Side].Strands[Old.Strand].Id;})>Required)
						++P.Reversed;
			if (!P.Slots.IsEmpty())
			{
				if (P.Slots.Last().Side!=k) ++P.Alternations;
				else P.Score+=3.;
			}
			// Centre shifts approximate the amount of opening needed at the
			// crossing. Exact oblique sections are re-evaluated on the moving skin.
			Current.Lateral=(i-.5*(N-1))*Scale;
			P.Score+=FMath::Square((Current.Center-Current.Lateral)/Scale)/N;
			P.Slots.Add(Current);
			Next.Add(MoveTemp(State));
		}
		Next.StableSort([](const FState& A,const FState& B){
			return A.Choice.Reversed!=B.Choice.Reversed?A.Choice.Reversed<B.Choice.Reversed:A.Choice.Score<B.Choice.Score;
		});
		// Only a search budget. Retain competing prefixes, even with identical
		// counts. Failure to find a preferred order never proves infeasibility.
		if (Next.Num()>64) Next.SetNum(64,EAllowShrinking::No);
		States=MoveTemp(Next);
	}
	for (auto& State:States)
	{
		auto& P=State.Choice;
		for (int i=1;i+1<N;++i)
		{
			const auto& L=P.Slots[i-1];const auto& M=P.Slots[i];const auto& R=P.Slots[i+1];
			if (L.Side==M.Side || R.Side==M.Side || L.Radius<=0. || R.Radius<=0. || M.Radius<=0.) continue;
			auto& Gap=P.Narrow.AddDefaulted_GetRef();
			Gap.Side=M.Side; Gap.Strand=M.Strand; Gap.Left=L.Strand; Gap.Right=R.Strand;
			Gap.Clear[0]=M.Center-M.Radius-L.Center-L.Radius;
			Gap.Clear[1]=R.Center-R.Radius-M.Center-M.Radius;
			P.Score+=.015*(FMath::Square(FMath::Min(Gap.Clear[0],0.))+FMath::Square(FMath::Min(Gap.Clear[1],0.)))/FMath::Square(Scale);
		}
		Options.Add(MoveTemp(P));
	}
	Options.StableSort([](const FPermutation& A,const FPermutation& B){
		return A.Reversed!=B.Reversed?A.Reversed<B.Reversed:A.Score<B.Score;
	});
}

TSharedPtr<FJsonObject> FLayout::Describe(const FBundle (&S)[2]) const
{
	auto R=MakeShared<FJsonObject>();
	R->SetStringField(TEXT("basis"),Linear?TEXT("reference_sections"):TEXT("neighborhood_proposal"));
	R->SetNumberField(TEXT("adjacencies"),Links[0].Num()+Links[1].Num());
	R->SetNumberField(TEXT("evaluated"),Options.Num());
	TArray<TSharedPtr<FJsonValue>> A;
	for (int i=0;i<FMath::Min(2,Options.Num());++i)
	{
		const auto& P=Options[i];
		auto Item=MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> Order;
		for (const auto& V:P.Slots) Order.Add(MakeShared<FJsonValueString>((V.Side?FString(TEXT("to.")):FString(TEXT("from.")))+S[V.Side].Strands[V.Strand].Id));
		Item->SetArrayField(TEXT("order"),MoveTemp(Order));
		Item->SetNumberField(TEXT("alternations"),P.Alternations);
		Item->SetNumberField(TEXT("preference_inversions"),P.Reversed);
		Item->SetNumberField(TEXT("score"),P.Score);
		for (const auto& G:P.Narrow)
		{
			if (G.Clear[0]>=0. && G.Clear[1]>=0.) continue;
			auto Block=MakeShared<FJsonObject>();
			Block->SetStringField(TEXT("entering"),S[G.Side].Strands[G.Strand].Id);
			Block->SetStringField(TEXT("lower"),S[1-G.Side].Strands[G.Left].Id);
			Block->SetStringField(TEXT("upper"),S[1-G.Side].Strands[G.Right].Id);
			Block->SetNumberField(TEXT("lower_gap_cm"),G.Clear[0]);
			Block->SetNumberField(TEXT("upper_gap_cm"),G.Clear[1]);
			Item->SetObjectField(TEXT("first_projected_obstruction"),Block);
			break;
		}
		A.Add(MakeShared<FJsonValueObject>(Item));
	}
	R->SetArrayField(TEXT("proposals"),MoveTemp(A));
	return R;
}
}
