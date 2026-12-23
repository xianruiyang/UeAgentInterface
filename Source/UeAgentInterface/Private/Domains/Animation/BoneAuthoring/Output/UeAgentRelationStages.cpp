#include "Domains/Animation/BoneAuthoring/Output/UeAgentRelationStages.h"
#include "Domains/Animation/BoneAuthoring/Pose/UeAgentRelationPose.h"
#include "UeAgentAssetEdit.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentRelationPath.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneMotionModels.h"

namespace UE::UAI::BoneAuthoring::Output::Played
{
void FRelationStages::Begin(const Relations::FPoseProblem& J,const Relations::FRelationPath& Path)
{
	Program=J.Program;Groups=J.Actor.Groups;Signals=J.Actor.Signals;
	for (auto& Slot:Rules) Slot=MakeUnique<FRuleCandidate>(Program);
	for (const auto& R:J.Actor.Relations)
		for (const auto T:{R.Range.Begin,R.Range.End,R.Hold.Begin,R.Hold.End}) Events.AddUnique(T.AsDouble());
	TSet<int> Seen;
	for (const auto& G:J.Geometry)
	{
		for (const auto& Side:G.Sides)
			for (const auto& S:Side.Strands)
			{
				int Root=S.Bones.Last();
				auto& Tip=Probes.AddDefaulted_GetRef();
				Tip.Bone=Root;
				Tip.Offset=J.Ref[Root].InverseTransformPosition(S.Tip);Tip.Scale=FMath::Max(G.Thickness,Tip.Offset.Size());
				for (int B=Root;B>=0;B=J.Tree.Bones[B].Parent)
				{
					if (Seen.Contains(B)) break;
					Seen.Add(B);
					auto& P=Probes.AddDefaulted_GetRef();
					P.Bone=B;P.Scale=FMath::Max(G.Thickness,J.Tree.Bones[B].Frame.ReferenceLocal.GetLocation().Size());
				}
			}
	}
	// Capture the accepted double-precision solution before conversion to
	// native float tracks. Only components that have an actual observation
	// are compared. The same grid is used at each stage.
	TArray<FTransform> Poses;
	Poses.SetNum(J.Tree.Bones.Num());
	for (int i=0;i<Path.Curve.Num();++i)
	{
		FString Why;
		for (int B=0;B<Poses.Num();++B)
		{
			const auto& Node=J.Tree.Bones[B];
			if (!BuildLocalPose(Node.Frame,Path.Curve[i][B],Poses[B],Why)) return;
			if (Node.Parent>=0) Poses[B]=Poses[B]*Poses[Node.Parent];
		}
		CandidateTimes.Add(J.Actor.Times[i].AsDouble());
		for (auto& Item:Probes)
		{
			const auto& P=Poses[Item.Bone];
			Item.Candidate.Values.Add(P.TransformPosition(Item.Offset));
			Item.Candidate.Orientations.Add(P.GetRotation());
		}
	}
	for (auto* T:J.Actor.Tracks)
	{
		if (T->Goal.Channel==Solve::EGoalChannel::Scale) continue;
		auto& Goal=Intents.AddDefaulted_GetRef();
		Goal.Key=FString::Join(T->Goal.Source,TEXT("."));
		Goal.Bone=T->Goal.Bone;Goal.Angular=T->Goal.Channel==Solve::EGoalChannel::Orientation;
		Goal.Absolute=T->Goal.Spec.Mode==Input::EGoalMode::Exact;
		if (T->Timing) for (const auto& Key:T->Timing->Points)
		{
			Goal.Keys.Emplace(Key.Time.AsDouble(),Key.Key);
			if (Key.Stop) Goal.Stops.Add(Key.Time.AsDouble());
		}
		for (auto At:J.Actor.Times)
		{
			Solve::FGoalSample Sample;
			AssetEdit::FIssue Why;
			if (T->Sample(At,At==J.Actor.Times.Last(),Sample,Why)!=Motion::ETargetState::Active) continue;
			const auto V=Sample.Expected.Value;
			Goal.Times.Add(At);
			if (Goal.Angular) Goal.Series.Orientations.Add(FQuat(V.X,V.Y,V.Z,V.W));
			else Goal.Series.Values.Add(FVector(V.X,V.Y,V.Z));
		}
	}
}
void FRelationStages::Add(FRational At,bool Interior,bool OnGrid,TConstArrayView<int> Tracks,
	const TArray<FTransform>& Written,const TArray<FTransform>& Decoded,
	const TArray<FTransform>& WrittenFK,const TArray<FTransform>& DecodedFK)
{
	for (int i=0;i<2;++i)
	{
		auto& R=*Rules[i];
		for (const auto& Sig:Signals)
		{
			int j=Program.SignalNames.IndexOfByKey(Sig.Name);
			if (j>=0) R.SetSignal(j,Sig.Value(At));
		}
		for (int j=0;j<Groups.Num();++j) R.SetGroup(j,Groups[j].Contains(At));
		AssetEdit::FIssue Why;
		if (R.ReadPlayback(Tracks,i?Decoded:Written,Why))
			Limits[i][Interior?1:0].Observe(Program,R,At,Interior);
		else ++Lost[i];
		if (OnGrid) Turns[i].Observe(i?DecodedFK:WrittenFK,Tracks,At.AsDouble());
	}
	// A native half-step normally has nearly constant angular speed on
	// either side of its centre. Sampling those two chords as independent
	// accelerations would classify every smooth native key as a spike.
	// Keep half-step witnesses for FK, limits, transport, and peaks.
	if (!OnGrid || Interior) return;
	Clock.Add(At.AsDouble());
	for (auto& Item:Probes)
	{
		auto Record=[&](FSeries& S,const FTransform& T)
		{
			S.Values.Add(T.TransformPosition(Item.Offset));S.Orientations.Add(T.GetRotation());
		};
		Record(Item.Source,WrittenFK[Item.Bone]);
		Record(Item.Product,DecodedFK[Item.Bone]);
	}
}

namespace
{
struct FIrregular
{
	double At=0.,Left=0.,Right=0.,Cost=0.;
	int Index=-1;
	const TCHAR* Reason=TEXT("none");
	FString Part,Source,FromKey,ToKey;
	bool Angular=false;
	TSharedRef<FJsonObject> Describe() const
	{
		auto Row=MakeShared<FJsonObject>();
		Row->SetNumberField(TEXT("time_s"),At);
		Row->SetStringField(TEXT("candidate"),Reason);
		Row->SetStringField(TEXT("part"),Part);
		if (!FromKey.IsEmpty()) Row->SetStringField(TEXT("from_key"),FromKey);
		if (!ToKey.IsEmpty()) Row->SetStringField(TEXT("to_key"),ToKey);
		Row->SetStringField(TEXT("first_observed"),Source);
		Row->SetStringField(TEXT("unit"),Angular?TEXT("rad/s"):TEXT("cm/s"));
		Row->SetNumberField(TEXT("before"),Left);Row->SetNumberField(TEXT("after"),Right);
		Row->SetNumberField(TEXT("excess_travel"),Cost);
		return Row;
	}
};
struct FEvidence
{
	FIrregular First,Peak[2];
	int Unmarked=0,Events=0,Unsupported=0;
	TArray<FIrregular> Intent;
	// Comparisons use physical time in each window. Raw direction changes
	// are evidence, not a defect by themselves. An excursion must return to
	// the local travel direction, or a valley rejoin a continuing tangent.
	void Inspect(const FRelationStages::FSeries& S,TConstArrayView<double> Times,
		double Scale,const FString& Part,const FString& Layer,const TArray<double>& Protected,
		TArray<FIrregular>& Found) const
	{
		const int N=Times.Num();
		if (N<5) return;
		for (int Orientation=0;Orientation<2;++Orientation)
		{
			if ((Orientation?S.Orientations.Num():S.Values.Num())!=N) continue;
			auto Chord=[&](int i)
			{
				if (!Orientation) return S.Values[i+1]-S.Values[i];
				auto Q=S.Orientations[i+1]*S.Orientations[i].Inverse();
				Q.EnforceShortestArcWith(FQuat::Identity);
				return Q.ToRotationVector();
			};
			TArray<FVector> V;
			V.Reserve(N-1);
			for (int i=0;i<N-1;++i) V.Add(Chord(i)/FMath::Max(Times[i+1]-Times[i],1.e-12));
			const double E=Orientation?.0012:FMath::Max(.006,.0012*Scale);
			for (int i=2;i+2<N;++i)
			{
				const double H=Times[i]-Times[i-1],K=Times[i+1]-Times[i];
				if (FMath::Min(H,K)<=0. || FMath::Max(H,K)>FMath::Min(H,K)*2.01) continue;
				const FVector A=V[i-2],B=V[i-1],C=V[i],D=V[i+1];
				const double Before=B.Size(),After=C.Size();
				const auto Tangent=(A+D).GetSafeNormal();
				const double L=A|Tangent,R=D|Tangent;
				const double Travel=H*Before+K*After;
				const double Excess=Travel-(H*B+K*C).Size();
				const bool Through=(A|D)>.65*A.Size()*D.Size();
				const double Expected=FMath::Min(L,R);
				const bool Rebound=Through && (B|C)<0. && Excess>E && Excess>.12*Travel;
				const double Dip=FMath::Min(Before,After);
				const bool Valley=Through && Expected>0. && Dip<.28*Expected &&
					(Dip+.08*Expected)*FMath::Min(H,K)>.035*E && Expected*FMath::Min(H,K)>2.*E;
				const FVector AccL=(B-A)/(Times[i]-Times[i-2]),AccR=(D-C)/(Times[i+2]-Times[i]);
				const auto Kink=C-B-(AccL+AccR)*(.5*(H+K));
				const bool Spike=Through && Kink.Size()>FMath::Max(FMath::Max(After,Before)*.35,E/FMath::Min(H,K)*1.8)
					&& (C-B).Size()>2.4*FMath::Max((B-A).Size(),(D-C).Size());
				if (!Rebound && !Valley && !Spike) continue;
				FIrregular M;
				M.At=Times[i];M.Index=i;M.Part=Part;M.Left=Before;M.Right=After;M.Source=Layer;
				M.Angular=Orientation!=0;
				M.Reason=Rebound?TEXT("return"):Valley?TEXT("speed_valley"):TEXT("speed_step");
				M.Cost=Rebound?Excess:Valley?(Expected-Dip)*FMath::Min(H,K):Kink.Size()*FMath::Min(H,K);
				if (Protected.ContainsByPredicate([&](double T){return FMath::Abs(T-M.At)<=2.*FMath::Max(H,K)+1.e-8;}))
					M.Reason=TEXT("event_side");
				Found.Add(MoveTemp(M));
			}
		}
	}
	void Note(const FIrregular& P)
	{
		if (FCString::Strcmp(P.Reason,TEXT("event_side"))==0) {++Events;return;}
		if (First.Index<0 || P.At<First.At) First=P;
		auto& Most=Peak[P.Angular?1:0];
		if (Most.Index<0 || P.Cost>Most.Cost) Most=P;
		++Unmarked;
	}
};
}
TSharedRef<FJsonObject> FRelationStages::Finish() const
{
	auto Result=MakeShared<FJsonObject>();
	FEvidence E;
	for (const auto& A:Intents)
	{
		if (!A.Absolute) {++E.Unsupported;continue;}
		TArray<double> T;T.Reserve(A.Times.Num());
		for (auto At:A.Times) T.Add(At.AsDouble());
		const int Start=E.Intent.Num();
		E.Inspect(A.Series,T,1.,A.Key,TEXT("authored_curve"),A.Stops,E.Intent);
		for (int i=Start;i<E.Intent.Num();++i)
			for (const auto& Key:A.Keys)
			{
				auto& M=E.Intent[i];
				if (Key.Key<=M.At) M.FromKey=Key.Value;
				else {M.ToKey=Key.Value;break;}
			}
	}
	for (const auto& S:E.Intent) E.Note(S);
	int Coincident=0,Moved=0,Shared=0;double FirstMoving=0.,LastMoving=0.;
	for (const auto& Item:Probes)
	{
		if (Clock.IsEmpty()) break;
		const auto Key=Program.Skeleton.Bones[Item.Bone].Frame.Name.ToString()+
			(Item.Offset.IsZero()?TEXT(""):TEXT(".endpoint"));
		TArray<FIrregular> Candidate,Raw,Product;
		E.Inspect(Item.Candidate,CandidateTimes,Item.Scale,Key,TEXT("solved"),Events,Candidate);
		E.Inspect(Item.Source,Clock,Item.Scale,Key,TEXT("planned_native"),Events,Raw);
		E.Inspect(Item.Product,Clock,Item.Scale,Key,TEXT("decoded_only"),Events,Product);
		for (const auto& P:Candidate) E.Note(P);
		for (const auto& P:Raw)
		{
			if (Candidate.ContainsByPredicate([&](const auto& R){return R.Angular==P.Angular && FMath::Abs(R.At-P.At)<1.e-7;}))
				{++Shared;continue;}
			E.Note(P);
		}
		for (const auto& P:Product)
		{
			if (Raw.ContainsByPredicate([&](const auto& R){return R.Angular==P.Angular && FMath::Abs(R.Index-P.Index)<=1;}))
				{++Coincident;continue;}
			E.Note(P);
		}
		if (!Item.Offset.IsZero())
		{
			const auto& V=Item.Product.Values;
			for (int i=1;i<V.Num();++i)
				if (FVector::Distance(V[0],V[i])>Item.Scale*.01)
				{
					if (!Moved || Clock[i]<FirstMoving) FirstMoving=Clock[i];
					LastMoving=FMath::Max(LastMoving,Clock[i]);++Moved;break;
				}
		}
	}
	Result->SetNumberField(TEXT("regular_samples"),Turns[1].Count);
	Result->SetNumberField(TEXT("solved_keys"),CandidateTimes.Num());
	Result->SetNumberField(TEXT("compared_keys"),Clock.Num());
	Result->SetNumberField(TEXT("coincident_at_write"),Shared);
	Result->SetStringField(TEXT("event_policy"),TEXT("known hold transitions and authored stops labelled; untagged impulses require review"));
	Result->SetNumberField(TEXT("probes"),Probes.Num());
	Result->SetNumberField(TEXT("authored_channels"),Intents.Num());
	Result->SetNumberField(TEXT("noncartesian_unassessed"),E.Unsupported);
	Result->SetNumberField(TEXT("marked_event_sides"),E.Events);
	Result->SetNumberField(TEXT("coincident_after_decode"),Coincident);
	Result->SetNumberField(TEXT("review_sites"),E.Unmarked);
	Result->SetStringField(TEXT("scope"),TEXT("screening_only; component_chords; intent_in_own_frame; authored_events_excluded; no_force_inference"));
	if (E.Unmarked) Result->SetObjectField(TEXT("earliest"),E.First.Describe());
	for (int k=0;k<2;++k)
		if (E.Peak[k].Index>=0) Result->SetObjectField(k?TEXT("peak_angular"):TEXT("peak_translation"),E.Peak[k].Describe());
	if (Moved>1)
	{
		Result->SetNumberField(TEXT("moving_endpoints"),Moved);
		Result->SetNumberField(TEXT("onset_spread_s"),LastMoving-FirstMoving);
	}
	for (int i=0;i<2;++i)
	{
		auto Measures=Turns[i].Describe(Program,10.);
		Measures->SetNumberField(TEXT("missed_rules_at_times"),Lost[i]);
		Measures->SetObjectField(TEXT("keys"),Limits[i][0].Describe(Program));
		Measures->SetObjectField(TEXT("between"),Limits[i][1].Describe(Program));
		Result->SetObjectField(i?TEXT("reopened"):TEXT("planned_native"),Measures);
	}
	return Result;
}
}
