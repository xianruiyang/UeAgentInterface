#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalDefinition.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentLayerTopology.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentCompiledSkeletonDefinition.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Dom/JsonObject.h"
#include "UeAgentAssetEdit.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace RegionInput
{
using FSurface=FRegionSurface;
using FPoly=TArray<FVector,TInlineAllocator<8>>;
static FVector Mix(const FVector (&X)[3],FVector B)
{
	return B.X*X[0]+B.Y*X[1]+B.Z*X[2];
}
template<class FDistance>
void Clip(FPoly& Polygon,FDistance&& Side)
{
	if (Polygon.IsEmpty()) return;
	FPoly Out;
	FVector P=Polygon.Last();
	double D=Side(P);
	for (FVector X:Polygon)
	{
		const double E=Side(X);
		if ((D>0.)!=(E>0.)) Out.Add(P+(X-P)*(D/(D-E)));
		if (E<=0.) Out.Add(X);
		P=X;D=E;
	}
	Polygon=MoveTemp(Out);
}
struct FBuilder
{
	const FCompiledSkeletonDefinition& Tree;
	const FDefinition& Def;
	const FNamedRegion& Region;
	FSurface& Out;
	FTransform Owner;
	TArray<FTransform> Ref;
	TMap<int,int> Indices;
	const Collision::FMeshLOD* Mesh=nullptr;

	bool Prepare()
	{
		TArray<FTransform> Local;
		for (const auto& Bone:Tree.Bones) Local.Add(Bone.Frame.ReferenceLocal);
		if (!Tree.BuildComponentPose(Local,Ref,Out.Problem)) return false;
		Owner=Ref[Region.Bone];
		return true;
	}
	int Corner(int Vertex,FVector X)
	{
		if (const int* Index=Indices.Find(Vertex)) return *Index;
		const int I=Out.Corners.AddDefaulted();
		auto& C=Out.Corners[I];
		Indices.Add(Vertex,I); C.ReferenceCM=X;
		if (!Mesh) C.Weights.Add({Region.Bone,Owner.InverseTransformPosition(X)*.01,1.});
		else
		{
			const auto& Skin=Mesh->Skin[Vertex];
			for (const auto& W:Skin.Influences)
			{
				if (W.Weight==0 || !Skin.Sum || !Mesh->Names.IsValidIndex(W.Bone) || !Mesh->InverseBind.IsValidIndex(W.Bone)) continue;
				const auto* Bone=Tree.IndexByName.Find(Mesh->Names[W.Bone]);
				if (!Bone) {Out.Problem=TEXT("A contributing skin bone is absent from the binding.");continue;}
				const FVector Local(Mesh->InverseBind[W.Bone].TransformPosition(Mesh->Reference[Vertex]));
				C.Weights.Add({*Bone,Local*.01,double(W.Weight)/double(Skin.Sum)});
			}
			double Sum=0.;
			for (const auto& W:C.Weights) Sum+=W.Weight;
			if (FMath::Abs(Sum-1.)>1.e-6) Out.Problem=TEXT("Material coordinates have incomplete skin weights.");
		}
		return I;
	}
	void Add(int Face,FIntVector V,const FVector (&X)[3],FPoly P,double Outward,int8 Side=2)
	{
		for (const FPlane& Plane:Region.Planes)
			Clip(P,[&](const FVector& W){return Plane.PlaneDot(Owner.InverseTransformPosition(Mix(X,W)));});
		if (P.Num()<3) return;
		FIntVector Id;
		for (int J=0;J<3;++J) Id[J]=Corner(V[J],X[J]);
		const FVector A=Mix(X,P[0]);
		for (int K=2;K<P.Num();++K)
		{
			const FVector B=Mix(X,P[K-1]),C=Mix(X,P[K]);
			const FVector Cross=(B-A)^(C-A);
			const double Area=.5*Cross.Size();
			if (!(Area>1.e-17)) continue;
			Out.Area+=Area;
			Out.Center+=(A+B+C)*(Area/3.);
			Out.Normal+=Cross*Outward;
			const int8 Known=Side==2?int8(Outward):Side;
			Out.Pieces.Add({Face,Id,{P[0],P[K-1],P[K]},Known});
		}
	}
	bool Shape()
	{
		const auto* B=Def.Bodies.FindByPredicate([&](const FBody& Item){return Item.Id==Region.Body;});
		const auto* S=B?B->Shapes.FindByPredicate([&](const FShape& P){return P.Id==Region.Shape;}):nullptr;
		if (!S) {Out.Problem=TEXT("Selected shape no longer exists.");return false;}
		if (S->Kind==EShape::Sphere || S->Kind==EShape::Capsule || S->Kind==EShape::Plane)
		{
			// Keep the true support surface. Never turn display tessellation
			// into extra contact geometry or an approximate body radius.
			Out.Analytic=true;
			Out.Center=Owner.TransformPosition(100.*S->Pose.GetTranslation());
			const FVector Scale=S->Pose.GetScale3D()*Owner.GetScale3D();
			if (Region.Planes.IsEmpty() && Scale.GetAbs().AllComponentsEqual(1.e-12) && S->Kind!=EShape::Plane)
				Out.Area=4.*UE_DOUBLE_PI*S->Radius*(S->Radius+S->HalfLength)*1.e4*Scale.X*Scale.X;
			return true;
		}
		TArray<FVector> Points;
		TArray<int32> Triangles;
		if (S->Kind==EShape::Box)
		{
			for (int I=0;I<8;++I) Points.Add(FVector((I&1)?1.:-1.,(I&2)?1.:-1.,(I&4)?1.:-1.)*S->Half);
			Triangles={0,2,3,0,3,1,4,5,7,4,7,6,0,1,5,0,5,4,2,6,7,2,7,3,0,4,6,0,6,2,1,3,7,1,7,5};
		}
		else { Points=S->Points; Triangles=S->Faces; }
		FVector Center(0.);
		for (auto& X:Points) {X=Owner.TransformPosition(100.*S->Pose.TransformPosition(X)); Center+=X;}
		Center/=FMath::Max(1,Points.Num());
		for (int I=0;I+2<Triangles.Num();I+=3)
		{
			FIntVector Id(Triangles[I],Triangles[I+1],Triangles[I+2]);
			if (!Points.IsValidIndex(Id.X)||!Points.IsValidIndex(Id.Y)||!Points.IsValidIndex(Id.Z)) return false;
			const FVector X[]={Points[Id.X],Points[Id.Y],Points[Id.Z]};
			Add(I/3,Id,X,{FVector::XAxisVector,FVector::YAxisVector,FVector::ZAxisVector},(((X[1]-X[0])^(X[2]-X[0]))|(X[0]-Center))<0.?-1.:1.);
		}
		return true;
	}
	bool Surface(const Collision::FMeshLOD& M,USkeletalMesh* Asset)
	{
		Mesh=&M;
		const auto& Site=Def.Sites.FindChecked(Region.Seed);
		auto Frame=Site.Local;Frame.ScaleTranslation(100.);Frame=Frame*Ref[Site.Bone];
		const FVector Seed=Frame.GetTranslation(),Normal=Frame.GetRotation().GetAxisZ();
		Out.Version=M.RenderVersion;
		struct FLinkEdge {int To; double Cost;};
		struct FQueue
		{
			double Distance; int Node;
			bool operator<(const FQueue& Other) const {return Distance==Other.Distance?Node<Other.Node:Distance<Other.Distance;}
		};
		TArray<TArray<FLinkEdge,TInlineAllocator<6>>> Edges;
		TArray<int> Candidates; TArray<int> Nodes;
		TArray<int> Part;
		Part.Init(INDEX_NONE,M.Names.Num());
		for (int I=0;I<Part.Num();++I)
		{
			const int* B=Tree.IndexByName.Find(M.Names[I]);
			if (!B) continue;
			int J=*B;
			while (J>=0 && Def.BodiesByBone[J].IsEmpty()) J=Tree.Bones[J].Parent;
			Part[I]=J;
		}
		const auto* Render=Asset?Asset->GetResourceForRendering():nullptr;
		auto Eligible=[&](int Section)
		{
			if (Region.Section.IsEmpty() || FString::FromInt(Section)==Region.Section) return true;
			if (!Render || !Render->LODRenderData.IsValidIndex(M.Lod)) return false;
			const auto& Data=Render->LODRenderData[M.Lod];
			if (!Data.RenderSections.IsValidIndex(Section)) return false;
			const int I=Data.RenderSections[Section].MaterialIndex;
			return Asset->GetMaterials().IsValidIndex(I) && Asset->GetMaterials()[I].MaterialSlotName.ToString()==Region.Section;
		};
		TMap<int,int> Weld;
		for (int I=0;I<M.Reference.Num();++I)
		{
			const int K=M.Topology.IsValidIndex(I)?M.Topology[I]:INDEX_NONE;
			const int* Existing=K>=0?Weld.Find(K):nullptr;
			int J=Existing?*Existing:INDEX_NONE;
			if (J<0) {J=Edges.AddDefaulted();if (K>=0) Weld.Add(K,J);}
			Nodes.Add(J);
		}
		double Best=DBL_MAX,Longest=0.;
		int Chosen=INDEX_NONE;
		auto Direction=[&](int I) {return M.Outward.IsValidIndex(I) && M.Outward[I]<0 ? -1. : 1.;};
		for (int I=0;I<M.Faces.Num();++I)
		{
			if (!(I&1023) && Input::FNativePhase::Cancelled()) return false;
			const auto& Face=M.Faces[I];
			if (!Part.IsValidIndex(Face.Bone) || Part[Face.Bone]!=Region.Bone || !Eligible(Face.Section)) continue;
			const auto V=Face.Vertices;
			const FVector X[]={FVector(M.Reference[V.X]),FVector(M.Reference[V.Y]),FVector(M.Reference[V.Z])};
			const auto N=((X[1]-X[0])^(X[2]-X[0])).GetSafeNormal(1.e-24);
			if (N.IsZero() || (N|Normal)*Direction(I)<Region.NormalCos-1.e-12) continue;
			Candidates.Add(I);
			const FVector Q=FMath::ClosestPointOnTriangleToPoint(Seed,X[0],X[1],X[2]);
			const double D=(Seed-Q).SizeSquared();
			if (D<Best-1.e-14 || FMath::Abs(D-Best)<=1.e-14)
			{
				const bool Tie=FMath::Abs(D-Best)<=1.e-14;
				Out.Alternatives=Tie?Out.Alternatives+1:0;
				if (!Tie || Chosen<0 || Face.Section<M.Faces[Chosen].Section ||
					(Face.Section==M.Faces[Chosen].Section && Face.RenderTriangle<M.Faces[Chosen].RenderTriangle))
				{
					Chosen=I; Best=D; Out.Seed=Q;Out.Nearest=Face.RenderTriangle;
				}
			}
			for (int J=0;J<3;++J)
			{
				const int A=Nodes[V[J]],B=Nodes[V[(J+1)%3]];
				if (A==B) continue;
				const double Len=(X[J]-X[(J+1)%3]).Size();
				Longest=FMath::Max(Longest,Len);
				Edges[A].Add({B,Len}); Edges[B].Add({A,Len});
			}
		}
		if (Chosen<0) {Out.Problem=TEXT("No eligible triangles for the selected body, section and normal.");return false;}
		Out.Distance=FMath::Sqrt(Best);
		TArray<FQueue> Queue;TArray<double> Cost;Cost.Init(DBL_MAX,Edges.Num());
		auto Relax=[&](int K,double D)
		{
			if (D>=Cost[K] || D>Region.Radius+Longest+1.e-10) return;
			Cost[K]=D;Queue.HeapPush(FQueue{D,K});
		};
		const auto Src=M.Faces[Chosen].Vertices;
		for (int K=0;K<3;++K) Relax(Nodes[Src[K]],(FVector(M.Reference[Src[K]])-Out.Seed).Size());
		int Pops=0;
		while (!Queue.IsEmpty())
		{
			if (!(++Pops&1023) && Input::FNativePhase::Cancelled()) return false;
			FQueue Q;Queue.HeapPop(Q,EAllowShrinking::No);
			if (Cost[Q.Node]!=Q.Distance) continue;
			for (const auto& E:Edges[Q.Node]) Relax(E.To,Q.Distance+E.Cost);
		}
		const FVector Axes[]={FVector::XAxisVector,FVector::YAxisVector,FVector::ZAxisVector};
		for (int I:Candidates)
		{
			const auto& Face=M.Faces[I];
			const auto V=Face.Vertices;
			const FVector X[]={FVector(M.Reference[V.X]),FVector(M.Reference[V.Y]),FVector(M.Reference[V.Z])};
			const FVector D(Cost[Nodes[V.X]],Cost[Nodes[V.Y]],Cost[Nodes[V.Z]]);
			if (I!=Chosen)
			{
				if (D.GetMin()>Region.Radius) continue;
				FPoly Polygon{Axes[0],Axes[1],Axes[2]};
				Clip(Polygon,[&](FVector W){return (W|D)-Region.Radius;});
				Add(Face.RenderTriangle,V,X,MoveTemp(Polygon),Direction(I),M.Outward.IsValidIndex(I)?M.Outward[I]:0); continue;
			}
			const FVector Bary=FMath::ComputeBaryCentric2D(Out.Seed,X[0],X[1],X[2]);
			// The virtual source has distance zero, even if no original
			// vertex lies within the radius. Clip each fan in that chart.
			for (int K=0;K<3;++K)
			{
				const int J=(K+1)%3;
				FPoly Polygon{Axes[0],Axes[1],Axes[2]};
				Clip(Polygon,[&](FVector W){return D[K]*W.Y+D[J]*W.Z-Region.Radius;});
				for (auto& P:Polygon) P=P.X*Bary+P.Y*Axes[K]+P.Z*Axes[J];
				Add(Face.RenderTriangle,V,X,MoveTemp(Polygon),Direction(I),M.Outward.IsValidIndex(I)?M.Outward[I]:0);
			}
		}
		return Out.Problem.IsEmpty();
	}
};
static bool Project(FNamedRegion& A,const FDefinition& Def,const FCompiledSkeletonDefinition& Tree,
	USkeletalMesh* Mesh,const Collision::FMeshLOD* Surface,TMap<int,TSharedPtr<const Collision::FMeshLOD>>& Loaded,AssetEdit::FIssue& Issue)
{
	auto P=MakeShared<FSurface>();
	auto Fail=[&]()
	{
		Issue={TEXT("invalid_physical_region"),P->Problem.IsEmpty()?FString(TEXT("No usable reference surface on this binding.")):P->Problem,
			{TEXT("physics"),TEXT("regions"),A.Id}};
		Issue.File=TEXT("skeleton-definition.hjson");
		return false;
	};
	FBuilder B{Tree,Def,A,*P,FTransform::Identity,{},{}};
	if (!B.Prepare()) return Fail();
	if (A.Mesh)
	{
		if (!Surface || Surface->Lod!=A.Lod)
		{
			if (!Mesh || !IsInGameThread()) {P->Problem=TEXT("No reference mesh for the requested LOD.");return Fail();}
			auto& Entry=Loaded.FindOrAdd(A.Lod);
			if (!Entry)
			{
				auto* C=NewObject<USkeletalMeshComponent>(GetTransientPackage(),NAME_None,RF_Transient);
				C->SetSkeletalMesh(Mesh);
				Entry=Collision::FMeshLOD::ReadObserved(*C,A.Lod,P->Problem);
				C->SetSkeletalMesh(nullptr);
			}
			Surface=Entry.Get();
		}
		if (!Surface || !B.Surface(*Surface,Mesh)) return Fail();
	}
	else if (!B.Shape()) return Fail();
	if (!P->Analytic)
	{
		if (!(P->Area>0.)) {P->Problem=TEXT("The requested clipping leaves no positive area.");return Fail();}
		P->Center/=P->Area;
		P->Normal=P->Normal.GetSafeNormal(1.e-24);
	}
	A.Surface=MoveTemp(P);
	return true;
}
}
bool ProjectRegions(FDefinition& Def,const FCompiledSkeletonDefinition& Tree,USkeletalMesh* Mesh,
	const Collision::FMeshLOD* Surface,AssetEdit::FIssue& Issue)
{
	TMap<int,TSharedPtr<const Collision::FMeshLOD>> Loaded;
	for (auto& KV:Def.Regions)
		if (!RegionInput::Project(KV.Value,Def,Tree,Mesh,Surface,Loaded,Issue)) return false;
	Def.LayerMap.Reset();
	if (!Def.Layers.IsEmpty())
	{
		auto Map=MakeShared<FSurfaceLayers>();
		Map->Compile(Def);
		Def.LayerMap=MoveTemp(Map);
	}
	return true;
}
bool DescribeLayer(const FCompiledSkeletonDefinition& Tree,USkeletalMesh* Mesh,const FSurfaceLayer& Layer,FJsonObject& Out,AssetEdit::FIssue& Issue)
{
	FDefinition Def=*Tree.Physical;
	TMap<int,TSharedPtr<const Collision::FMeshLOD>> Loaded;
	auto Project=[&](const FString& Name)
	{
		return RegionInput::Project(Def.Regions.FindChecked(Name),Def,Tree,Mesh,nullptr,Loaded,Issue);
	};
	if (!Project(Layer.Surface)) return false;
	for (const auto& Name:Layer.Support)
		if (!Project(Name)) return false;
	FLayerTopology Topology;
	Topology.Build(Def,Layer);
	Topology.Describe(Out,Layer.Mode==FSurfaceLayer::EMode::Boundary);
	return true;
}
bool DescribeRegion(const FCompiledSkeletonDefinition& Tree,USkeletalMesh* Mesh,const FString& Name,FJsonObject& Out,AssetEdit::FIssue& Issue)
{
	const auto& Def=*Tree.Physical;
	auto Region=Def.Regions.FindChecked(Name);
	TMap<int,TSharedPtr<const Collision::FMeshLOD>> Loaded;
	if (!RegionInput::Project(Region,Def,Tree,Mesh,nullptr,Loaded,Issue)) return false;
	const auto& A=*Region.Surface;
	auto Put=[&](const TCHAR* Label,FVector V)
	{
		TArray<TSharedPtr<FJsonValue>> Data;
		for (int I=0;I<3;++I) Data.Add(MakeShared<FJsonValueNumber>(V[I]));
		Out.SetArrayField(Label,MoveTemp(Data));
	};
	Out.SetBoolField(TEXT("analytic"),A.Analytic);
	if (A.Area>0.) Out.SetNumberField(TEXT("area_cm2"),A.Area);
	if (!A.Analytic)
	{
		Put(TEXT("centroid_cm"),A.Center); Put(TEXT("normal_component"),A.Normal);
		FBox Bounds(ForceInit);
		for (const auto& Patch:A.Pieces) for (const auto& W:Patch.Bary)
			Bounds+=W.X*A.Corners[Patch.Index.X].ReferenceCM+W.Y*A.Corners[Patch.Index.Y].ReferenceCM+W.Z*A.Corners[Patch.Index.Z].ReferenceCM;
		Put(TEXT("min_cm"),Bounds.Min);Put(TEXT("max_cm"),Bounds.Max);
		Out.SetNumberField(TEXT("pieces"),A.Pieces.Num());
	}
	if (Region.Mesh)
	{
		Put(TEXT("nearest_cm"),A.Seed);Out.SetNumberField(TEXT("seed_distance_cm"),A.Distance);
		Out.SetNumberField(TEXT("triangle"),A.Nearest); Out.SetNumberField(TEXT("ties"),A.Alternatives);
		Out.SetNumberField(TEXT("lod"),Region.Lod);
		if (Mesh) Out.SetStringField(TEXT("mesh"),Mesh->GetPathName());
		Out.SetStringField(TEXT("revision"),A.Version);
	}
	return true;
}
}
