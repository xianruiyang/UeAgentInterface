#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMaterialMotion.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Reference metric uses the actual component scale, not the current
// deformed pose. Build locally so an unsupported surface cannot leak
// mass, free coordinates or edges into the rest of the assembly.
void FMaterialMotion::Assemble(FScene& Scene,FVector Scale)
{
	if (Mode!=FSurfaceLayer::EMode::Deformable || !Problem.IsEmpty()) return;
	auto& Model=Scene.Model;
	const int Base=Model.Links.Num();
	FSheet S;
	S.FirstLink=Base;
	S.Count=Mesh.Controls.Num();
	auto X=[&](int I){return Mesh.Controls[I].ReferenceCM*Scale*.01;};
	TArray<double> Kg;
	Kg.Init(0.,S.Count);
	struct FEdge {int Opposite;double Area,Full;bool Joined=false;};
	TMap<FIntPoint,FEdge> Edges;
	for (const auto& F:Mesh.Cells)
	{
		if (Input::FNativePhase::Cancelled()) {Problem=TEXT("interrupted");return;}
		const auto& T=F.Nodes;
		const double Area=.5*((X(T.Y)-X(T.X))^(X(T.Z)-X(T.X))).Size();
		if (!(Area>0.) || !FMath::IsFinite(Area)) {Problem=TEXT("invalid_material_metric");return;}
		S.Triangles.Add(FIntVector(T.X+Base,T.Y+Base,T.Z+Base));
		S.Metric.Add({2.*Area,Material.Stretch*Area*(F.Integral.X+F.Integral.Y+F.Integral.Z),Material.RelaxSeconds});
		for (int K=0;K<3;++K)
		{
			const int I=T[K],J=T[(K+1)%3],O=T[(K+2)%3];
			Kg[I]+=Material.KgM2*Area*F.Integral[K];
			const double Covered=Area*(F.Integral.X+F.Integral.Y+F.Integral.Z);
			const FIntPoint Key(FMath::Min(I,J),FMath::Max(I,J));
			auto* E=Edges.Find(Key);
			if (!E) { Edges.Add(Key,{O,Covered,Area});continue; }
			if (E->Joined) {Problem=TEXT("nonmanifold_material_edge");return;}
			E->Joined=true;
			E->Area+=Covered;
			E->Full+=Area;
			if (Material.Bend==0.) continue;
			const FVector P[]={X(I),X(J),X(E->Opposite),X(O)};
			FVector G[4];
			double Rest=0.;
			if (!FSheet::Angle(P,Rest,G)) {Problem=TEXT("degenerate_material_hinge");return;}
			const double D=(P[1]-P[0]).SizeSquared();
			const double Kb=Material.Bend*1.5*D*E->Area/(E->Full*E->Full);
			S.Hinges.Add({Base+I,Base+J,Base+E->Opposite,Base+O,Rest,Kb,Material.RelaxSeconds*Kb});
		}
	}
	for (const auto& Entry:Edges)
	{
		const int I=Entry.Key.X,J=Entry.Key.Y;
		const double L=(X(I)-X(J)).Size();
		const double Ke=Material.Stretch*Entry.Value.Area/(3.*L*L);
		S.Edges.Add({I+Base,J+Base,L,Ke,Material.RelaxSeconds*Ke});
	}
	for (int I=0;I<S.Count;++I)
	{
		if (!(Kg[I]>0.) || !FMath::IsFinite(Kg[I])) {Problem=TEXT("invalid_material_mass");return;}
		const auto& V=Mesh.Controls[I];
		if (V.Weights.IsEmpty()) {Problem=TEXT("missing_material_binding");return;}
	}
	for (const auto& V:Mesh.Nodes)
	{
		if (!V.Supported) continue;
		auto& Pin=S.Pins.AddDefaulted_GetRef();
		for (int J=0;J<3;++J) if (V.Bary[J]>0.)
			Pin.Material.Add({Base+V.Parents[J],FVector::ZeroVector,V.Bary[J]});
		Pin.Node=Pin.Material[0].Link;
		Pin.K=Material.Anchor;Pin.D=Material.RelaxSeconds*Pin.K;
		for (const auto& W:V.Weights) Pin.Support.Add({Bones+W.Bone,W.PointM,W.Weight});
	}
	First=Base;
	SheetIndex=Model.Sheets.Add(MoveTemp(S));
	for (int I=0;I<Mesh.Controls.Num();++I)
	{
		const int Node=Model.AddLink(INDEX_NONE,FTransform::Identity);
		for (int J=0;J<3;++J) Model.AddAxis(Node,true,J);
		FBody Particle;
		Particle.Id=Id+TEXT(".")+FString::FromInt(I);
		Particle.Bone=Node;
		Particle.Mass=Kg[I];
		Particle.MaterialNode=true;
		Mass+=Kg[I];
		Model.Bodies.Add(MoveTemp(Particle));
		Scene.Owners.Add(Owner);
	}
}
void FMaterialMotion::Initialize(FScene& Scene) const
{
	if (SheetIndex<0) return;
	const auto& Step=Scene.Step;
	for (int I=0;I<Mesh.Controls.Num();++I)
	{
		FVector X=FVector::ZeroVector,V=FVector::ZeroVector;
		for (const auto& W:Mesh.Controls[I].Weights)
		{
			const int B=Bones+W.Bone;
			const FVector P=Step.World[B].TransformPosition(W.PointM);
			X+=W.Weight*P;
			V+=W.Weight*Step.Velocity[B].At(P);
		}
		const auto& Axes=Scene.Model.Links[First+I].Axes;
		for (int J=0;J<3;++J)
		{
			Scene.State.Q[Axes[J]]=X[J];
			Scene.State.V[Axes[J]]=V[J];
		}
	}
	for (const auto& B:Scene.Model.Sheets[SheetIndex].Hinges)
		Scene.State.Unwrapped.Add(B.Rest);
}
}
