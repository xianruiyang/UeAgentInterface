#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMaterialMotion.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSkinContact.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
bool FMaterialMotion::Bind(FScene& Scene,int Site,int Root,const FDefinition& Definition,const FSurfaceLayer& Spec)
{
	Id=Spec.Id;
	Owner=Site;
	Bones=Root;
	Mode=Spec.Mode;
	const auto& Source=Scene.Sites[Owner];
	const auto& Surface=Definition.Regions.FindChecked(Spec.Surface);
	const auto* Proxy=Source.BodyIds.Find(Surface.Body);
	if (!Proxy) {Problem=TEXT("missing_layer_body");return true;}
	Body=*Proxy;
	if (Mode==FSurfaceLayer::EMode::Attached || Mode==FSurfaceLayer::EMode::Cover)
	{
		// Existing joint coordinates, real inertia and attachment windows
		// remain the only mechanical owners. A region label does not add
		// a second mass or an implicit hard lock at its centre.
		if (!Surface.Surface) Problem=TEXT("missing_bound_region");
		else Problem=Surface.Surface->Problem;
		return true;
	}
	Mesh.Build(Definition,Spec);
	Problem=Mesh.Problem;
	if (!Problem.IsEmpty()) return true;
	const TSharedPtr<FJsonObject>* Names=nullptr;
	const TSharedPtr<FJsonObject>* Part=nullptr;
	const TSharedPtr<FJsonObject>* Group=nullptr;
	const TSharedPtr<FJsonObject>* SourceData=nullptr;
	if (Scene.Settings && Scene.Settings->TryGetObjectField(TEXT("participants"),Names) &&
		(*Names)->TryGetObjectField(Source.Alias,Part) &&
		(*Part)->TryGetObjectField(TEXT("surface_samples"),Group))
		(*Group)->TryGetObjectField(Id,SourceData);
	if (Mode==FSurfaceLayer::EMode::Deformable)
	{
		if (SourceData) Problem=TEXT("duplicate_material_motion");
		Material=Spec.Sheet;
		return true;
	}
	if (!SourceData) {Problem=TEXT("missing_material_motion");return true;}
	if (!Read(Scene,**SourceData)) return true;
	First=Scene.Model.Links.Num();
	for (int I=0;I<Mesh.Nodes.Num();++I)
		Scene.Model.AddLink(INDEX_NONE,FTransform(Samples[I]));
	Sample(Scene.Model,Scene.Clock[0]);
	return true;
}

void FMaterialMotion::Append(const FScene& Scene,FContactGeometry& Geometry) const
{
	if (!Provided() || !Geometry.Skins || !Mesh.Faces.Num()) return;
	auto& Skins=*Geometry.Skins;
	auto Surface=MakeShared<Collision::FRegion>();
	Surface->Id.Instance=Scene.Sites[Owner].Alias;
	Surface->Id.Region=FName(*Id);
	FSkinPatch Patch;
	Patch.Region=Surface;
	Patch.Pivot=First;
	TArray<FVector3f> Positions;
	for (int I=0;I<Mesh.Nodes.Num();++I)
	{
		auto& V=Surface->Vertices.AddDefaulted_GetRef();
		V.Reference=Mesh.Nodes[I].RestCM;
		Positions.Add(FVector3f(V.Reference));
		// Synthetic material vertices have no render-vertex identity.
		// Connectivity comes from their own topology, not proximity.
		auto& Terms=Patch.Skin.AddDefaulted_GetRef();
		if (SheetIndex>=0)
		{
			const auto& Node=Mesh.Nodes[I];
			for (int K=0;K<3;++K) if (Node.Bary[K]>0.)
				Terms.Add({First+Node.Parents[K],FVector::ZeroVector,Node.Bary[K]});
		}
		else Terms.Add({First+I,FVector::ZeroVector,1.});
	}
	for (const auto& T:Mesh.Faces)
	{
		auto& F=Surface->Faces.AddDefaulted_GetRef();
		F.RenderTriangle=T.Original;
		F.Vertices=T.Nodes;
		Patch.Source.Add(T.Pullback);
		Patch.Outward.Add(T.Side);
	}
	Surface->SpatialOrder=AnimationSurface::SpatialFaceOrder(Surface->Faces,Positions);
	Patch.Build();
	FProxy P;
	P.Node=First;P.Body=Body;P.Site=Owner;
	P.Layer=int(this-Scene.Surfaces.GetData());
	P.Skin=Skins.Patches.Add(MoveTemp(Patch));
	Geometry.Proxies.Add(P);
	Skins.VisibleFaces+=Mesh.Faces.Num();
}
void FMaterialMotion::Feedback(const FScene& Scene,FJsonObject& O) const
{
	if (SheetIndex<0) return;
	const auto& S=Scene.Model.Sheets[SheetIndex];
	const auto& K=Scene.Step;
	auto Point=[&](int I){return K.World[I].GetTranslation();};
	FVector F=FVector::ZeroVector;
	double Total=0.,Stretch=0.,Bend=0.,Slip=0.;
	for (const auto& E:S.Edges)
		Stretch=FMath::Max(Stretch,FMath::Abs((Point(E.A)-Point(E.B)).Size()/E.Rest-1.));
	for (const auto& B:S.Hinges)
	{
		double Theta=0.;
		const FVector Points[]={Point(B.A),Point(B.B),Point(B.C),Point(B.D)};
		FVector G[4];
		if (FSheet::Angle(Points,Theta,G)) Bend=FMath::Max(Bend,FMath::Abs(FMath::UnwindRadians(Theta-B.Rest)));
	}
	for (int I=0;I<Mesh.Nodes.Num();++I)
	{
		FVector Y=FVector::ZeroVector;
		const auto& V=Mesh.Nodes[I];
		for (const auto& W:V.Weights) Y+=W.Weight*K.World[Bones+W.Bone].TransformPosition(W.PointM);
		FVector X=FVector::ZeroVector,Speed=FVector::ZeroVector;
		for (int J=0;J<3;++J)
		{
			X+=V.Bary[J]*Point(First+V.Parents[J]);
			Speed+=V.Bary[J]*K.Velocity[First+V.Parents[J]].Linear;
		}
		const FVector R=X-Y;
		Slip=FMath::Max(Slip,R.Size());
		if (!V.Supported) continue;
		for (const auto& W:V.Weights)
			Speed-=W.Weight*K.Velocity[Bones+W.Bone].At(K.World[Bones+W.Bone].TransformPosition(W.PointM)+R);
		const FVector Load=Material.Anchor*(R+Material.RelaxSeconds*Speed);
		Total+=Load.Size();
		F+=Load;
	}
	O.SetNumberField(TEXT("edges"),S.Edges.Num());
	O.SetNumberField(TEXT("hinges"),S.Hinges.Num());
	O.SetNumberField(TEXT("end_support_sum_n"),Total);
	O.SetNumberField(TEXT("end_support_net_n"),F.Size());
	O.SetNumberField(TEXT("end_max_strain"),Stretch);
	O.SetNumberField(TEXT("end_max_bend_rad"),Bend);
	O.SetNumberField(TEXT("end_max_skin_offset_mm"),Slip*1000.);
	O.SetNumberField(TEXT("last_interface_axes"),K.Sheet.Interface.Num());
	O.SetNumberField(TEXT("last_cg_iterations"),K.Sheet.Iterations);
	O.SetNumberField(TEXT("last_cg_residual"),K.Sheet.WorstResidual);
}
void FMaterialMotion::Describe(FJsonObject& Object) const
{
	using EMode=FSurfaceLayer::EMode;
	const bool Existing=Mode==EMode::Attached || Mode==EMode::Cover;
	Object.SetStringField(TEXT("motion"),Existing?TEXT("body"):Mode==EMode::Boundary?TEXT("prescribed"):TEXT("inertial"));
	Object.SetBoolField(TEXT("force_feedback"),Problem.IsEmpty() && Mode!=EMode::Boundary);
	if (Existing) Object.SetBoolField(TEXT("existing_inertia"),true);
	else
	{
		Mesh.Describe(Object,false);
		Object.SetBoolField(TEXT("native_surface_written"),false);
		Object.SetNumberField(TEXT("extra_mass_kg"),Mass);
		if (Times.Num())
		{
			Object.SetNumberField(TEXT("boundaries"),Times.Num());
			Object.SetNumberField(TEXT("speed_bound_m_s"),MaxSpeed);
			Object.SetNumberField(TEXT("from_s"),Times[0].AsDouble());
			Object.SetNumberField(TEXT("until_s"),Times.Last().AsDouble());
		}
	}
	if (!Problem.IsEmpty()) Object.SetStringField(TEXT("uncovered"),Problem);
}
}
