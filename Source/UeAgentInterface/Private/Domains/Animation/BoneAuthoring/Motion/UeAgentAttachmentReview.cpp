#include "Domains/Animation/BoneAuthoring/Motion/UeAgentAttachmentReview.h"

namespace UE::UAI::BoneAuthoring::Relations
{
namespace
{
FVector Centroid(const FRelationSkin& S,FIntVector I)
{
	return (S.Positions[I.X]+S.Positions[I.Y]+S.Positions[I.Z])/3.;
}

FVector Chart(const FRelationSkin& S,const FRelationSkin::FFace& Source,const FVector& Offset)
{
	const auto I=Source.Index;
	const auto X=(S.Positions[I.Y]-S.Positions[I.X]).GetSafeNormal();
	const auto Z=Source.Normal;
	return {Offset|X,Offset|(Z^X),Offset|Z};
}
}

void FAttachmentReview::Begin(const FRelationSkin& Skin,TConstArrayView<FRelationSkin::FArea> Regions,double From,double To)
{
	Start=From;End=To;Scale=Skin.Scale;
	for (const auto& Area:Regions)
	{
		if (Area.Marker.Peer<0) continue;
		auto& Item=Sites.AddDefaulted_GetRef();
		Item.Site=Area.Marker;Item.LastFace=Area.Marker.Other;
	}
}

void FAttachmentReview::Sample(const FRelationSkin& S,double At)
{
	++Observations;
	const double Band=.11*Scale;
	for (auto& H:Sites)
	{
		const auto& M=H.Site;
		const auto& A=S.Parts[M.Source].Faces[M.Face];
		const auto& B=S.Parts[M.Peer];
		const auto& F=B.Faces[M.Other];
		const auto I=F.Index;
		const FVector C=Centroid(S,A.Index);
		const FVector Q=S.Positions[I.X]*M.Bary.X+S.Positions[I.Y]*M.Bary.Y+S.Positions[I.Z]*M.Bary.Z;
		const FVector X=Chart(S,A,Q-C);
		const double D=X.Size();
		const double Time=At-H.Time;
		if (H.Time<0.) {H.Local=X;H.First=At;}
		const double Speed=(H.Time>=0. && Time>0.)?(D-H.Gap)/Time:0.;
		const double Slide=FVector2D(X.X-H.Local.X,X.Y-H.Local.Y).Size();
		bool Held=At<=End+1.e-8;
		if (Held)
		{
			H.MaxGap=FMath::Max(H.MaxGap,D);
			H.MaxSlip=FMath::Max(H.MaxSlip,Slide);
			H.Before=Speed;
		}
		else if (H.Time<=End+1.e-8) H.After=Speed;
		const auto Old=H.LastFace;
		int Match=INDEX_NONE;
		double Best=FMath::Square(Band*(H.On?1.1:1.));
		if (B.Box.ComputeSquaredDistanceToPoint(C)<=Best)
		{
			auto Nearby=[&](auto&& Self,int Node)->void
			{
				if (!B.Nodes[Node].IsValid || B.Nodes[Node].ComputeSquaredDistanceToPoint(C)>Best) return;
				const int Root=B.Nodes.Num()/2;
				if (Node<Root) {Self(Self,2*Node);Self(Self,2*Node+1);return;}
				const auto& Face=B.Faces[Node-Root];
				if ((Face.Normal|A.Normal)>-.35) return;
				const auto V=Face.Index;
				const auto P=FMath::ClosestPointOnTriangleToPoint(C,S.Positions[V.X],S.Positions[V.Y],S.Positions[V.Z]);
				const FVector T=P-C;
				if ((T|Face.Normal)>0. || (T|A.Normal)<0. || T.SizeSquared()>Best) return;
				Match=Node-Root;Best=T.SizeSquared();
			};
			Nearby(Nearby,1);
		}
		if (Match!=INDEX_NONE)
		{
			if (H.On && Old!=Match)
			{
				const auto U=B.Faces[Old].Index,V=B.Faces[Match].Index;
				bool Adjacent=false;
				for (int j=0;j<3;++j) for (int k=0;k<3;++k) Adjacent|=U[j]==V[k];
				if (Adjacent) ++H.Switches;
				else {++H.Changed;++Exchanges;}
			}
			if (!H.On && H.Detached>=0.) {++H.Returned;++Reentered;}
			H.Last=At;H.LastFace=Match;H.On=true;
		}
		else
		{
			if (Held) ++Lost;
			if (H.On && H.Detached<0.) H.Detached=At;
			H.On=false;
		}
		if (!Held && H.Time>=0.)
		{
			H.Travel+=FMath::Abs(D-H.Gap);
			H.Closing+=FMath::Max(0.,H.Gap-D);
		}
		++H.Observed;H.Time=At;H.Speed=Speed;H.Gap=D;
	}
}

TSharedPtr<FJsonObject> FAttachmentReview::Describe(const FRelationSkin& S,TConstArrayView<FName> Names) const
{
	auto Out=MakeShared<FJsonObject>();
	Out->SetStringField(TEXT("source"),TEXT("reopened_lod0_material_samples"));
	Out->SetNumberField(TEXT("samples"),Observations);
	Out->SetNumberField(TEXT("markers"),Sites.Num());
	Out->SetNumberField(TEXT("lost_hold_samples"),Lost);
	Out->SetNumberField(TEXT("neighborhood_changes"),Exchanges);
	Out->SetNumberField(TEXT("reentered"),Reentered);
	double Slip=0.,Gap=0.,Backtrack=0.,Before=0.,After=0.;
	int Remaining=0,Local=0;
	FString Worst;
	auto Detail=MakeShared<FJsonObject>();
	for (const auto& H:Sites)
	{
		const auto& P=S.Parts[H.Site.Source]; const auto& Q=S.Parts[H.Site.Peer];
		if (H.MaxSlip>Slip) {Slip=H.MaxSlip;Worst=Names[P.Bone].ToString();}
		Gap=FMath::Max(Gap,H.MaxGap);
		Remaining+=H.On?1:0;
		Local+=H.Switches;
		Backtrack=FMath::Max(Backtrack,H.Closing);
		Before=FMath::Max(Before,FMath::Abs(H.Before));
		After=FMath::Max(After,FMath::Abs(H.After));
		if (!P.Terminal && P.Strand>=0 && H.MaxSlip<.1*Scale && !H.Returned && !H.Changed) continue;
		auto Mark=MakeShared<FJsonObject>();
		Mark->SetStringField(TEXT("peer"),Names[Q.Bone].ToString());
		Mark->SetNumberField(TEXT("gap_cm"),H.MaxGap);
		Mark->SetNumberField(TEXT("slip_cm"),H.MaxSlip);
		if (H.Detached>=0.) Mark->SetNumberField(TEXT("departed_s"),H.Detached);
		if (H.Changed || H.Returned || H.Switches)
		{
			Mark->SetNumberField(TEXT("adjacent"),H.Switches);
			Mark->SetNumberField(TEXT("changed"),H.Changed);
			Mark->SetNumberField(TEXT("returns"),H.Returned);
		}
		Detail->SetObjectField(Names[P.Bone].ToString(),Mark);
	}
	Out->SetNumberField(TEXT("adjacent_updates"),Local);
	Out->SetNumberField(TEXT("still_near_at_end"),Remaining);
	Out->SetNumberField(TEXT("max_hold_gap_cm"),Gap);
	Out->SetNumberField(TEXT("max_slip_cm"),Slip);
	Out->SetNumberField(TEXT("peak_before_cm_s"),Before);
	Out->SetNumberField(TEXT("peak_after_cm_s"),After);
	Out->SetNumberField(TEXT("closing_path_after_cm"),Backtrack);
	if (!Worst.IsEmpty()) Out->SetStringField(TEXT("largest_slip"),Worst);
	Out->SetObjectField(TEXT("parts"),Detail);
	return Out;
}
}
