#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSkinContact.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMaterialInterval.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Dom/JsonObject.h"
#include "Async/ParallelFor.h"
#include <mutex>

namespace UE::UAI::BoneAuthoring::Dynamics
{
using namespace AnimationSurface;

void FSkinPatch::Triangle(int Face,double T,FVector (&P)[3]) const
{
	const auto Indices=Region->Faces[Face].Vertices;
	if (T<=0.)
	{
		const auto* Points=Prev.GetData();
		P[0]=Points[Indices.X];P[1]=Points[Indices.Y];P[2]=Points[Indices.Z];
		return;
	}
	for (int I=0;I<3;++I)
	{
		const int V=Indices[I];
		P[I]=FMath::Lerp(Prev[V],Next[V],T);
	}
}

void FSkinPatch::Material(int Face,const FVector& Bary,FMaterialSample& Out) const
{
	const auto& F=Region->Faces[Face];
	Out.Triangle=F.RenderTriangle;
	Out.Bary=OnOriginal(Face,Bary);
	for (int K=0;K<3;++K)
	{
		for (const auto& A:Skin[F.Vertices[K]])
		{
			const double W=A.Weight*Bary[K];
			if (W==0.) continue;
			auto* Found=Out.Bones.FindByPredicate([&](auto& T){return T.Node==A.Node;});
			if (!Found) Out.Bones.Add({A.Node,W*A.Local,W});
			else {Found->Weight+=W; Found->Local+=W*A.Local;}
		}
	}
	for (auto& B:Out.Bones) if (B.Weight!=0.) B.Local/=B.Weight;
}

// One immutable reference domain per bound mesh. Rigid objects never
// query anatomical folds. Even two skins only need the graph when a
// same-instance pair reaches the material test. The participants keep
// their frozen inputs alive until the last parallel query has joined.
struct FSkinPatch::FFoldIndex
{
	TSharedPtr<const Collision::FMeshLOD> Mesh;
	TSharedPtr<const FReferenceFoldShapes> Shapes;
	TSharedPtr<const FReferenceFolds> Index;
	std::once_flag Once;

	const FReferenceFolds* Resolve()
	{
		std::call_once(Once,[this]
		{
			FSurface Full(TArray<FFace>(Mesh->Faces),Mesh->Reference,{},TArray<int>(Mesh->Topology));
			Index=FReferenceFolds::Build(Full,Mesh->Reference,Shapes,FReferenceFolds::ReferenceToleranceCm,
				[]{return Input::FNativePhase::Cancelled();});
		});
		return Index.Get();
	}
};

TSharedPtr<FJsonObject> FSkinPatch::InspectFold(const FSkinPatch& Other,
	const FMaterialSample& A,const FMaterialSample& B) const
{
	// Diagnose the actual recorded material pair. A value at a single point
	// cannot replace the interval proof used by KeepMaterial.
	if (!Folds || Folds!=Other.Folds || !Folds->Index) return {};
	const auto& Index=*Folds->Index;
	const int32 Face[2]={A.Triangle,B.Triangle};
	FVector Center[2];
	int32 Shell[2]{};
	if (!Index.Locate(Face[0],A.Bary,Center[0],Shell[0]) ||
		!Index.Locate(Face[1],B.Bary,Center[1],Shell[1])) return {};
	const TConstArrayView<FVector> Points[2]={MakeArrayView(Center,1),MakeArrayView(Center+1,1)};
	const double Extent[2]={};
	FReferenceFoldInterval Witness;
	const auto Proof=Index.Bound(Face,Points,Center,Extent,Witness,[]{return Input::FNativePhase::Cancelled();});
	auto Out=MakeShared<FJsonObject>();
	Out->SetStringField(TEXT("point"),ReferenceFoldName(Proof));
	Out->SetBoolField(TEXT("same_shell"),Shell[0]==Shell[1]);
	Out->SetNumberField(TEXT("chord_cm"),FVector::Dist(Center[0],Center[1]));
	for (int32 K=0;K<2;++K) if (Witness.HalfThickness[K]>0.)
		Out->SetNumberField(K?TEXT("half_b_cm"):TEXT("half_a_cm"),Witness.HalfThickness[K]);
	if (Proof==EReferenceFold::Accepted) Out->SetNumberField(TEXT("path_upper_cm"),Witness.PathUpper);
	return Out;
}

void FMeshContacts::Bind(const FScene& S,int Site,TSharedPtr<const Collision::FMeshLOD> Mesh,
	TSharedPtr<const FReferenceFoldShapes> Shapes,FContactGeometry& G,const FSurfaceLayers* Layers)
{
	if (!Mesh) { ++Absent;return; }
	const auto& Actor=S.Sites[Site];
	const int FacesBefore=Faces;
	if (Layers)
	{
		MergedCM2+=Layers->MergedCM2;SharedCM2+=Layers->SharedCM2;
		Comparable+=Layers->Comparable;KeptSeparate+=Layers->Separate;
	}
	TMap<int32,int32> BodyOf;
	TSet<int32> Ambiguous;
	for (int I=0;I<S.Model.Bodies.Num();++I)
		if (S.Owners[I]==Site)
		{
			const auto& B=S.Model.Bodies[I];
			if (B.MeshSurface && BodyOf.Contains(B.Bone) && S.Model.Bodies[BodyOf[B.Bone]].MeshSurface) Ambiguous.Add(B.Bone);
			if (!BodyOf.Contains(B.Bone) || B.MeshSurface) BodyOf.Add(B.Bone,I);
		}
	TArray<TArray<int32>> Parts;
	Parts.SetNum(Mesh->Names.Num());
	for (int J=0;J<Mesh->Faces.Num();++J)
	{
		const int32 Bone=Mesh->Faces[J].Bone;
		if (Parts.IsValidIndex(Bone)) Parts[Bone].Add(J);
		else ++Unassigned;
	}
	TSharedPtr<FSkinPatch::FFoldIndex> Folds;
	if (Shapes)
	{
		Folds=MakeShared<FSkinPatch::FFoldIndex>();
		Folds->Mesh=Mesh;
		Folds->Shapes=MoveTemp(Shapes);
	}
	else ++NoReference;
	// Reference meshes and joint indices are frozen already. Construct each
	// material chart independently, then publish in the original bone order:
	// no worker appends a proxy or determines the contact row ordering.
	struct FPart
	{
		FSkinPatch Patch;
		int32 Id=0,Body=0,Multibone=0,Removed=0;
	};
	TArray<FPart> Pending;
	for (int B=0;B<Parts.Num();++B)
	{
		if (!Parts[B].Num()) continue;
		const auto* Node=Actor.Nodes.Find(Mesh->Names[B]);
		int Ancestor=Node?*Node:INDEX_NONE;
		while (Ancestor>=0 && !BodyOf.Contains(Ancestor)) Ancestor=S.Model.Links[Ancestor].Parent;
		if (Ancestor<0){Unassigned+=Parts[B].Num();continue;}
		const int Body=BodyOf[Ancestor];
		if (!S.Model.Bodies[Body].MeshSurface) continue;
		auto& P=Pending.AddDefaulted_GetRef();
		P.Id=B;
		P.Body=Body;
		P.Patch.Pivot=*Node;
	}
	// A skeletal definition may resolve a finer body than the native asset.
	// Use its own shape, never its parent's shape or a mass-derived length.
	// Restrict each radius to material present on BOTH sides of its origin.
	if (Folds)
	{
		TSharedPtr<FReferenceFoldShapes> Extended;
		for (const auto& Part:Pending)
		{
			const int B=Part.Id;
			const auto& Body=S.Model.Bodies[Part.Body];
			if (!Folds->Shapes->MissingDirectScale(B) || Body.Bone!=Part.Patch.Pivot ||
				Body.Shapes.Num()!=1 || !Mesh->InverseBind.IsValidIndex(B) || Ambiguous.Contains(Body.Bone)) continue;
			const auto& Proxy=Body.Shapes[0];
			const bool Round=Proxy.Kind==EShape::Sphere || Proxy.Kind==EShape::Capsule;
			if (!Round && Proxy.Kind!=EShape::Box) continue;
			const auto& Inverse=Mesh->InverseBind[B];
			const FMatrix44f Bind=Inverse.Inverse();
			const double Scale=Bind.GetScaleVector().GetAbsMin()*Proxy.Pose.GetScale3D().GetAbsMin();
			if (Scale<=0. || !FMath::IsFinite(Scale)) continue;
			FBox Span(ForceInit);
			for (int F:Parts[B])
			{
				const auto& Triangle=Mesh->Faces[F].Vertices;
				for (int K=0;K<3;++K)
				{
					const FVector P(Inverse.TransformPosition(Mesh->Reference[Triangle[K]]));
					Span+=Proxy.Pose.InverseTransformPosition(P*.01);
				}
			}
			const double Both=FMath::Min(Span.Max.GetMin(),-Span.Min.GetMax());
			const double Radius=FMath::Min(Both,Round?Proxy.Radius:Proxy.Half.GetMin())*(100.*Scale);
			const FVector Center(Bind.TransformPosition(FVector3f(100.*Proxy.Pose.GetTranslation())));
			if (!(Radius>0.) || !FMath::IsFinite(Radius) || Center.ContainsNaN()) continue;
			if (!Extended) Extended=MakeShared<FReferenceFoldShapes>(*Folds->Shapes);
			Extended->AddMaterialScale(B,Body.Id+TEXT(".")+Proxy.Id,Center,Radius);
			++MaterialScales;
		}
		if (Extended) Folds->Shapes=MoveTemp(Extended);
	}
	auto Build=[&](int I)
	{
		auto& Part=Pending[I];
		const int B=Part.Id;
		Collision::FSurfaceId Id;
		Id.Instance=Actor.Alias;
		Id.Region=Mesh->Names[B];
		auto Surface=Mesh->Select(Id,Parts[B],{});
		if (!Surface || Surface->SpatialOrder.IsEmpty()) return;
		auto& Patch=Part.Patch;
		Patch.Region=Surface;
		Patch.Folds=Folds;
		Patch.Skin.Reserve(Surface->Vertices.Num());
		if (!Mesh->Outward.IsEmpty())
			{
			Patch.Outward.Reserve(Parts[B].Num());
			for (int Face:Parts[B]) Patch.Outward.Add(Mesh->Outward[Face]);
		}
		if (Layers) Part.Removed=Patch.ApplyCover(*Layers);
		if (Patch.Region->Faces.IsEmpty()) return;
		bool Complete=true;
		for (const auto& Vertex:Patch.Region->Vertices)
		{
			auto& Point=Patch.Skin.AddDefaulted_GetRef();
			for (const auto& A:Vertex.Anchors)
			{
				if (A.Weight<=0.) continue;
				const auto* Link=Actor.Nodes.Find(A.Bone);
				if (!Link) {Complete=false;break;}
				Point.Add({*Link,A.Local*.01,A.Weight});
			}
			if (Point.Num()>1)
			{
				++Part.Multibone;
				double Sum=0.;
				for (const auto& X:Point) Sum+=X.Weight;
				if (Sum!=1.) for (auto& X:Point) X.Weight/=Sum;
			}
			else if (Point.Num()) Point[0].Weight=1.;
			if (Point.IsEmpty()) Complete=false;
		}
		if (Complete) Patch.Build();
	};
	if (Pending.Num()>1 && Mesh->Faces.Num()>=4096)
	{
		TArray<int32> Order;
		Order.Reserve(Pending.Num());
		for (int I=0;I<Pending.Num();++I) Order.Add(I);
		Order.Sort([&](int I,int J){return Parts[Pending[I].Id].Num()>Parts[Pending[J].Id].Num();});
		const auto Stop=Input::FNativePhase::StopPredicate();
		ParallelFor(TEXT("UaiSkinCharts"),Order.Num(),1,[&](int I)
		{
			if (!Stop || !Stop()) Build(Order[I]);
		},EParallelForFlags::Unbalanced);
	}
	else
		for (int I=0;I<Pending.Num();++I) Build(I);
	for (auto& P:Pending)
	{
		auto& Patch=P.Patch;
		const int Body=P.Body;
		Mixed+=P.Multibone;
		RemovedFaces+=P.Removed;
		if (P.Removed && Patch.Region && Patch.Region->Faces.IsEmpty())
		{
			Faces+=Parts[P.Id].Num();
			G.Replaced.Add(Body);
			continue;
		}
		if (Patch.BVH.IsEmpty()) {Unassigned+=Parts[P.Id].Num();continue;}
		VisibleFaces+=Patch.Region->Faces.Num();
		Faces+=Parts[P.Id].Num();
		FProxy BodyPatch;
		BodyPatch.Body=Body;
		BodyPatch.Node=Patch.Pivot;
		BodyPatch.Site=Site;
		BodyPatch.Skin=Patches.Add(MoveTemp(Patch));
		G.Proxies.Add(BodyPatch);
		G.Replaced.Add(Body);
	}
	// The ownership cut used to build the BVHs does not define distinct
	// collision volumes. Some mass parts have only secondary influence or
	// no surface at this LOD. A complete binding skin already represents its
	// outer surface. Adding its fallback hulls again creates internal impacts.
	// Never suppress an independently declared shapes-only body.
	if (!Mesh->Faces.IsEmpty() && Faces-FacesBefore==Mesh->Faces.Num())
		for (int I=0;I<S.Model.Bodies.Num();++I)
			if (S.Owners[I]==Site && S.Model.Bodies[I].MeshSurface && !G.Replaced.Contains(I))
				G.SharedSkin.Add(I);
}
void FMeshContacts::Update(const FScene& S,bool Swept,TConstArrayView<FTransform> First)
{
	const double Began=FPlatformTime::Seconds();
	if (!Swept) ++Epoch;
	auto& Map=Swept?AtEnd:AtStart;
	const TConstArrayView<FTransform> World=Swept?TConstArrayView<FTransform>(S.Step.World):First;
	Map.SetNumUninitialized(World.Num());
	for (int I=0;I<World.Num();++I) Map[I].Set(World[I]);
	bool Carry=!Swept && HasEnd && Map.Num()==AtEnd.Num();
	for (int I=0;Carry && I<Map.Num();++I)
	{
		const FSkinMap& A=Map[I],& B=AtEnd[I];
		Carry=A.P==B.P && A.X==B.X && A.Y==B.Y && A.Z==B.Z;
	}
	if (Carry) ++Carried;
	HasEnd=Swept;
	for (auto& Patch:Patches) Patch.Update(S,Swept,Map,Carry);
	SetupTime+=FPlatformTime::Seconds()-Began;
}

void FMeshContacts::Describe(FJsonObject& O) const
{
	auto Total=[&](auto Member)
	{
		double Sum=0.;
		for (const auto& V:Queries) Sum+=(*V.Value).*Member;
		return Sum;
	};
	O.SetNumberField(TEXT("gather_dispatches"),double(StaticDispatches));
	O.SetNumberField(TEXT("mesh_static_ms"),1000.*StaticWork);
	O.SetNumberField(TEXT("sweep_dispatches"),double(Dispatches));
	O.SetNumberField(TEXT("mesh_sweep_jobs"),double(Jobs));
	O.SetNumberField(TEXT("mesh_pair_ms"),1000.*Total(&FSkinPair::JobSeconds));
	O.SetNumberField(TEXT("common_rigid_sweeps"),Total(&FSkinPair::RigidCommon));
	O.SetNumberField(TEXT("pressure_edge_transfers"),Total(&FSkinPair::EdgeTransfers));
	O.SetNumberField(TEXT("pressure_ring_candidates"),Total(&FSkinPair::Emerging));
	O.SetNumberField(TEXT("pressure_ring_crossings"),Total(&FSkinPair::Expanded));
	O.SetNumberField(TEXT("pressure_edge_budget_ns"),Total(&FSkinPair::QuadratureNs));
	O.SetNumberField(TEXT("comoving_clear"),Total(&FSkinPair::RelativePlanes));
	O.SetNumberField(TEXT("longest_pair_ms"),1000.*Critical);
	O.SetNumberField(TEXT("mesh_batch_ms"),1000.*SweepWork);
	O.SetNumberField(TEXT("reused_material_maps"),double(Carried));
	O.SetNumberField(TEXT("skin_update_ms"),1000.*SetupTime);
	O.SetNumberField(TEXT("planar_sweep_triangles"),Total(&FSkinPair::PlaneTriangles));
	O.SetNumberField(TEXT("new_support_corners"),Total(&FSkinPair::NewCorners));
	O.SetNumberField(TEXT("cubic_clear"),Total(&FSkinPair::CubicClear));
	O.SetNumberField(TEXT("cubic_hit"),Total(&FSkinPair::CubicHit));
	O.SetNumberField(TEXT("cubic_coplanar"),Total(&FSkinPair::CubicOther));
	O.SetNumberField(TEXT("certified_fold_pairs"),Total(&FSkinPair::Whole));
	O.SetNumberField(TEXT("fold_ms"),1000.*Total(&FSkinPair::FoldSeconds));
	O.SetNumberField(TEXT("fold_route_bounds"),Total(&FSkinPair::RouteBounds));
	O.SetNumberField(TEXT("fold_routes_reused"),Total(&FSkinPair::ReusedRoutes));
	O.SetNumberField(TEXT("fold_paths_searched"),Total(&FSkinPair::FoldSearches));
	O.SetNumberField(TEXT("fold_threshold_searches"),Total(&FSkinPair::FoldSensitive));
	O.SetNumberField(TEXT("fold_intervals"),Total(&FSkinPair::FoldIntervals));
	O.SetNumberField(TEXT("same_patch_transitions"),Total(&FSkinPair::Transfers));
	O.SetNumberField(TEXT("ownership_transitions"),Total(&FSkinPair::PartitionTransfers));
	O.SetNumberField(TEXT("rotating_separators"),Total(&FSkinPair::Rotating));
	O.SetNumberField(TEXT("active_features"),Total(&FSkinPair::PriorFeatures));
	O.SetNumberField(TEXT("oriented_crossings"),Total(&FSkinPair::NormalPairs));
	O.SetNumberField(TEXT("unsigned_crossings"),Total(&FSkinPair::MissingNormals));
	O.SetNumberField(TEXT("mesh_parts"),Patches.Num());
	O.SetNumberField(TEXT("mesh_faces"),Faces);
	O.SetNumberField(TEXT("integration_faces"),VisibleFaces);
	if (SharedCM2>0. || Comparable || KeptSeparate)
	{
		O.SetNumberField(TEXT("merged_layer_area_cm2"),MergedCM2);
		O.SetNumberField(TEXT("common_layer_area_cm2"),SharedCM2);
		O.SetNumberField(TEXT("masked_faces"),RemovedFaces);
		O.SetNumberField(TEXT("identical_material_pairs"),double(Comparable));
		O.SetNumberField(TEXT("separate_layer_pairs"),double(KeptSeparate));
	}
	O.SetNumberField(TEXT("mixed_vertices"),Mixed);
	O.SetNumberField(TEXT("unmapped_faces"),Unassigned);
	O.SetNumberField(TEXT("missing_meshes"),Absent);
	O.SetNumberField(TEXT("missing_fold_sources"),NoReference);
	O.SetNumberField(TEXT("material_fold_scales"),MaterialScales);
	int32 Built=0;
	const FSkinPatch::FFoldIndex* Previous=nullptr;
	for (const auto& Patch:Patches)
	{
		if (Patch.Folds && Patch.Folds.Get()!=Previous && Patch.Folds->Index) ++Built;
		Previous=Patch.Folds.Get();
	}
	O.SetNumberField(TEXT("reference_fold_builds"),Built);
	O.SetNumberField(TEXT("visited_boxes"),Total(&FSkinPair::Visited));
	O.SetNumberField(TEXT("retained_cuts"),Total(&FSkinPair::Retained));
	int64 Rebuilt=0,Expired=0,Safe=0;
	for (const auto& Entry:Queries) { Rebuilt+=Entry.Value->Cut.Restarts; Expired+=Entry.Value->Cut.Expired; Safe+=Entry.Value->Cut.FastReturns; }
	O.SetNumberField(TEXT("whole_front_reuses"),double(Safe));
	O.SetNumberField(TEXT("front_rebuilds"),double(Rebuilt));
	O.SetNumberField(TEXT("expired_cuts"),double(Expired));
	O.SetNumberField(TEXT("face_tests"),Total(&FSkinPair::Tested));
	O.SetNumberField(TEXT("bounded_primitive_nodes"),Total(&FSkinPair::ConvexClear));
	O.SetNumberField(TEXT("primitive_front_hits"),Total(&FSkinPair::RigidLeaves));
	O.SetNumberField(TEXT("exact_surface_queries"),Total(&FSkinPair::ExactQueries));
	O.SetNumberField(TEXT("start_surface_reuses"),Total(&FSkinPair::StartHits));
	O.SetNumberField(TEXT("skin_arc_pairs"),Total(&FSkinPair::CurvePairs));
	O.SetNumberField(TEXT("skin_arc_queries"),Total(&FSkinPair::ArcProbes));
	O.SetNumberField(TEXT("continuous_intersection_intervals"),Total(&FSkinPair::ContinuousCuts));
	O.SetNumberField(TEXT("smooth_material_intervals"),Total(&FSkinPair::StableCharts));
	O.SetNumberField(TEXT("closed_material_intervals"),Total(&FSkinPair::ClosedCharts));
	O.SetNumberField(TEXT("arc_fk_reuses"),Total(&FSkinPair::CachedNodes));
	O.SetNumberField(TEXT("arc_fk_evaluations"),Total(&FSkinPair::LocalEvaluations));
	O.SetNumberField(TEXT("long_feature_arcs"),Total(&FSkinPair::LongArcs));
	O.SetNumberField(TEXT("reentered_pairs"),Total(&FSkinPair::Resumed));
	O.SetNumberField(TEXT("separated_faces"),Total(&FSkinPair::Pruned));
	O.SetNumberField(TEXT("certified_end_band"),Total(&FSkinPair::TerminalBands));
	O.SetNumberField(TEXT("fold_exemptions"),Total(&FSkinPair::Folded));
	O.SetNumberField(TEXT("partial_exemptions"),Total(&FSkinPair::Partial));
	O.SetNumberField(TEXT("topology_neighbors"),Total(&FSkinPair::Shared));
}
namespace SkinContact
{
constexpr double Tol=FContactGeometry::DistanceEpsilon;
// Most overlapping triangle boxes belong to disjoint faces. Each
// accepted axis is a certificate for every instant in the linear sweep,
// since each of its nine projected point differences is affine.
// Re-evaluate the path bound in the common rigid ancestor's frame.
// Positive, normalized skin weights keep every blended vertex inside
// the maximum deviation of its contributors. A shared rigid rotation
// can never turn an initially separated pair into a new collision.
struct FRelativeSweep
{
	FQuat Carry=FQuat::Identity;
	double Sag=DBL_MAX;
	bool Stationary=false;

	static int SharedBase(const FContactGeometry& G,const FSkinPatch& Left,const FSkinPatch& Right)
	{
		const auto& Arcs=G.Path.Arcs;
		int Base=INDEX_NONE;
		bool Started=false;
		for (const auto* Side:{&Left,&Right})
		{
			const auto& Root=Side->BVH[0];
			if (!Root.Count) return INDEX_NONE;
			for (int K=Root.Offset;K<Root.Offset+Root.Count;++K)
			{
				int Node=Side->Spans[K].Node;
				if (!Started) {Base=Node;Started=true;}
				// Links are topological: the larger index can never be an
				// ancestor of the smaller, even with interleaved branches.
				while (Base!=Node)
				{
					if (Base<0 || Node<0) return INDEX_NONE;
					if (Base>Node) Base=Arcs[Base].Parent;
					else Node=Arcs[Node].Parent;
				}
				if (Base<0) return INDEX_NONE;
			}
		}
		return Base;
	}

	void Build(const FScene& S,const FContactGeometry& G,const FSkinPatch& Left,const FSkinPatch& Right,int Base)
	{
		if (Base<0) return;
		const auto& Arcs=G.Path.Arcs;
		Stationary=true;
		Carry=(S.Step.World[Base].GetRotation()*G.MaterialStart[Base].GetRotation().Inverse()).GetNormalized();
		const auto Deviation=[&](const FSkinPatch& Side)
		{
			double Maximum=0.;
			const auto& Root=Side.BVH[0];
			for (int K=Root.Offset;K<Root.Offset+Root.Count;++K)
			{
				const auto& Span=Side.Spans[K];
				double Radius=((Span.Local.GetCenter().GetAbs()+Span.Local.GetExtent())*G.MaterialStart[Span.Node].GetScale3D()).Size();
				// Walk outward from the point. Bound x'', x' and |x|
				// recursively for x_parent = d + R * x_child.
				double V=0.,A=0.;
				for (int I=Span.Node;I!=Base;I=Arcs[I].Parent)
				{
					const auto& Arc=Arcs[I];
					const double W=Arc.Turn,Shift=Arc.Shift;
					if (Shift>0. || W>0.) Stationary=false;
					A+=2.*W*V+(Arc.Tangent?1.:2.)*W*W*Radius;
					V+=Shift+W*Radius;
					Radius+=Arc.Reach;
				}
				Maximum=FMath::Max(Maximum,A*.125);
			}
			return Maximum;
		};
		const double A=Deviation(Left);
		Sag=A+Deviation(Right)+2.e-12;
	}
};

static bool Clear(const FSkinPatch& X,const FSkinPatch& Y,int A,int B,
	const FVector (&U)[3],const FVector (&V)[3],bool Sweep,double& Lower,double Range,const FQuat* Carry)
{
	auto Axis=[&](FVector N)
	{
		const double Norm=N.SizeSquared();
		if (Norm<1.e-32) return false;
		const double X0=U[0]|N,X1=U[1]|N,X2=U[2]|N;
		const double Y0=V[0]|N,Y1=V[1]|N,Y2=V[2]|N;
		const double Fwd=FMath::Min3(Y0,Y1,Y2)-FMath::Max3(X0,X1,X2);
		const double Back=FMath::Min3(X0,X1,X2)-FMath::Max3(Y0,Y1,Y2);
		double Gap=FMath::Max(Fwd,Back);
		if (Gap<=0. || Gap*Gap<=Range*Range*Norm) return false;
		if (Sweep)
		{
			const auto L=X.Region->Faces[A].Vertices,R=Y.Region->Faces[B].Vertices;
			if (Back>Fwd) N=-N;
			if (Carry) N=Carry->RotateVector(N);
			const auto* From=X.Next.GetData();
			const auto* To=Y.Next.GetData();
			Gap=FMath::Min3(To[R.X]|N,To[R.Y]|N,To[R.Z]|N)-
				FMath::Max3(From[L.X]|N,From[L.Y]|N,From[L.Z]|N);
			if (Gap<=0. || Gap*Gap<=Range*Range*Norm) return false;
		}
		Lower=Gap/FMath::Sqrt(Norm);
		return true;
	};
	const FVector E[]={U[1]-U[0],U[2]-U[1],U[0]-U[2]};
	const FVector F[]={V[1]-V[0],V[2]-V[1],V[0]-V[2]};
	const auto NU=E[0]^E[1],NV=F[0]^F[1];
	if (Axis(NU) || Axis(NV)) return true;
	// Edges of nearly coplanar facets often separate in the tangent plane.
	for (int K=0;K<3;++K) if (Axis(NU^E[K]) || Axis(NV^F[K])) return true;
	for (auto M:E) for (auto K:F) if (Axis(M^K)) return true;
	return false;
}

// A separating face or pair of edges may rotate during a grazing pass.
// For linearly interpolated vertices the signed gap on such a moving
// (unnormalized) axis is cubic. Positive Bernstein coefficients certify
// separation on the entire remaining interval, not just at samples.
static bool RotatingAxis(const FVector (&U)[3],const FVector (&V)[3],
	const FSkinPatch& A,int FA,const FSkinPatch& B,int FB)
{
	const auto I=A.Region->Faces[FA].Vertices;
	const auto J=B.Region->Faces[FB].Vertices;
	const FVector X[]={A.Next[I.X],A.Next[I.Y],A.Next[I.Z]};
	const FVector Y[]={B.Next[J.X],B.Next[J.Y],B.Next[J.Z]};
	auto Separated=[&](FVector A0,FVector B0,FVector A1,FVector B1,int EdgeA,int EdgeB)
	{
		const FVector N0=A0^B0,N1=A1^B1;
		const FVector Cross=(A0^B1)+(A1^B0);
		const double Ref=(V[0]-U[0])|N0;
		const double Sign=Ref<0.?-1.:1.;
		const double Scale=FMath::Sqrt(FMath::Max3(N0.SizeSquared(),N1.SizeSquared(),.25*Cross.SizeSquared()));
		if (Scale<1.e-20) return false;
		const double Err=Scale*2.e-12;
		for (int P=0;P<3;++P)
		{
			if (EdgeA<0 && P) break;
			if (EdgeA>=0 && EdgeA<3 && (EdgeA+1)%3==P) continue;
			for (int Q=0;Q<3;++Q)
			{
				if (EdgeB<0 && Q) break;
				if (EdgeB>=0 && EdgeB<3 && (EdgeB+1)%3==Q) continue;
				const FVector M0=V[Q]-U[P],M1=Y[Q]-X[P];
				if (Sign*(N0|M0)<=Err || Sign*(N1|M1)<=Err ||
					Sign*((N0|M1)+(Cross|M0))<=3.*Err ||
					Sign*((N1|M0)+(Cross|M1))<=3.*Err) return false;
			}
		}
		return true;
	};
	if (Separated(U[1]-U[0],U[2]-U[0],X[1]-X[0],X[2]-X[0],-1,3) ||
		Separated(V[1]-V[0],V[2]-V[0],Y[1]-Y[0],Y[2]-Y[0],3,-1)) return true;
	for (int P=0;P<3;++P)
		for (int Q=0;Q<3;++Q)
			if (Separated(U[(P+1)%3]-U[P],V[(Q+1)%3]-V[Q],X[(P+1)%3]-X[P],Y[(Q+1)%3]-Y[Q],P,Q)) return true;
	return false;
}


// A line of intersection can cross internal edges of a triangulation
// without any new physical impact. Require the *same material feature*
// on each side at the measured time. Mere bone or spatial proximity
// never suffices. A new footprint away from that shared point still
// has to enter via its own time-of-impact solve.
static bool SameFeature(const FSkinPatch& Side,int Face,int Before,const FVector (&P)[3],FVector X)
{
	if (Face==Before) return true;
	const auto U=Side.Region->Faces[Face].Vertices;
	const auto V=Side.Region->Faces[Before].Vertices;
	int First=INDEX_NONE;
	for (int K=0;K<3;++K)
	{
		const int M=U[K];
		if (M!=V.X && M!=V.Y && M!=V.Z) continue;
		if ((P[K]-X).SizeSquared()<=Tol*Tol) return true;
		if (First<0) { First=K;continue; }
		const auto Edge=P[K]-P[First];
		const auto Square=Edge.SizeSquared();
		if (Square<=1.e-28) continue;
		const auto D=X-P[First];
		const double T=FMath::Clamp((D|Edge)/Square,0.,1.);
		return (D-Edge*T).SizeSquared()<=Tol*Tol;
	}
	return false;
}

// Skin partitions need not follow the triangulation. Trace an existing
// intersection through a shared feature even if a UV seam or a change of
// dominant bone gave the adjacent triangle a different local vertex index.
// Welded vertices with different material motion are not the same point.
static bool Joined(const FSkinPatch& Side,int Face,const FSkinPatch& Other,int Before,
	const FVector (&P)[3],FVector X)
{
	if (&Side==&Other && SameFeature(Side,Face,Before,P,X)) return true;
	const auto U=Side.Region->Faces[Face].Vertices;
	const auto V=Other.Region->Faces[Before].Vertices;
	int First=INDEX_NONE;
	for (int K=0;K<3;++K)
	{
		const auto& A=Side.Region->Vertices[U[K]];
		for (int H=0;H<3;++H)
		{
			const auto& B=Other.Region->Vertices[V[H]];
			if ((A.Id<0 || A.Id!=B.Id) && !(&Side==&Other && U[K]==V[H]))
			{
				if (A.Weld<0 || A.Weld!=B.Weld) continue;
				const auto& Left=Side.Skin[U[K]];
				const auto& Right=Other.Skin[V[H]];
				if (Left.Num()!=Right.Num()) continue;
				int Count=0;
				for (int T=0;T<Left.Num();++T)
					Count+=Left[T].Node==Right[T].Node && Left[T].Weight==Right[T].Weight &&
						Left[T].Local==Right[T].Local;
				if (Count!=Left.Num()) continue;
			}
			if ((P[K]-X).SizeSquared()<=Tol*Tol) return true;
			if (First<0) First=K;
			else
			{
				const FVector D=P[K]-P[First];
				const double L=D.SizeSquared();
				if (L>1.e-28 && (X-P[First]-D*FMath::Clamp(((X-P[First])|D)/L,0.,1.)).SizeSquared()<=Tol*Tol)
					return true;
			}
			break;
		}
	}
	return false;
}

static bool Closest(const FVector (&A)[3],const FVector (&B)[3],FTouchPoint& W)
{
	// Query in a translated chart so that the engine's squared-distance
	// early-out cannot select an unrelated edge in the contact band.
	// This unit conversion is not a requested separation or a criterion
	// for subdivision, motion convergence or animation publication.
	constexpr double Units=1.e7;
	FVector X[3],Y[3];
	for (int K=0;K<3;++K) { X[K]=(A[K]-A[0])*Units; Y[K]=(B[K]-A[0])*Units; }
	FVector P,Q;
	if (!FSurface::ClosestPair(X,Y,P,Q)) return false;
	W.A=A[0]+P/Units;
	W.B=A[0]+Q/Units;
	const FVector D=Q-P;
	const double Distance=D.Size();
	W.Gap=Distance/Units;
	if (W.Gap>1.e-11) W.N=D/Distance;
	return true;
}


// After grazing motion the distance derivative may be arbitrarily
// small. For a linear triangle sweep, first contact of initially
// disjoint faces is a vertex/face or edge/edge coplanarity event.
// Each signed volume is cubic. Bracket its roots on monotone pieces
// and check the actual material triangles there. A permanently
// coplanar primitive leaves the conservative advancement in charge.
enum class ERoot { Clear, Touch, Unresolved };
static ERoot FirstFeature(const FVector (&U)[3],const FVector (&V)[3],
	const FSkinPatch& A,int FA,const FSkinPatch& B,int FB,double& Out)
{
	FVector X[2][3],D[2][3];
	const auto I=A.Region->Faces[FA].Vertices;
	const auto J=B.Region->Faces[FB].Vertices;
	for (int K=0;K<3;++K)
	{
		X[0][K]=U[K]; X[1][K]=V[K];
		D[0][K]=A.Next[I[K]]-U[K]; D[1][K]=B.Next[J[K]]-V[K];
	}
	bool Degenerate=false;
	double Best=2.;
	auto Check=[&](double T)
	{
		if (T>1. || T>=Best || T<0.) return;
		FVector P[3],Q[3];
		for (int K=0;K<3;++K)
		{
			P[K]=X[0][K]+T*D[0][K];
			Q[K]=X[1][K]+T*D[1][K];
		}
		FTouchPoint W;
		if (!Closest(P,Q,W)) Degenerate=true;
		else if (W.Gap<=1.e-10) Best=T;
	};
	auto Volume=[&](FVector L,FVector R,FVector M,FVector DL,FVector DR,FVector DM)
	{
		const auto N0=L^R,N1=(L^DR)+(DL^R),N2=DL^DR;
		const double C=N0|M,B1=(N0|DM)+(N1|M),A2=(N1|DM)+(N2|M),A3=N2|DM;
		const double Scale=(L.GetAbsMax()+DL.GetAbsMax())*(R.GetAbsMax()+DR.GetAbsMax())*(M.GetAbsMax()+DM.GetAbsMax());
		const double E=Scale*1.e-12;
		if (FMath::Abs(C)+FMath::Abs(B1)+FMath::Abs(A2)+FMath::Abs(A3)<=E)
		{
			Degenerate=true;
			return;
		}
		auto Value=[&](double T){return ((A3*T+A2)*T+B1)*T+C;};
		const double End=Value(1.);
		const double P=C+B1/3.,Q=End-(3.*A3+2.*A2+B1)/3.;
		if ((C>E && P>E && Q>E && End>E) || (C<-E && P<-E && Q<-E && End<-E)) return;
		double Knot[4]{};
		int Count=1;
		auto Add=[&](double T){ if (T>0. && T<1.) Knot[Count++]=T; };
		const double Disc=A2*A2-3.*A3*B1;
		if (Disc>0.)
		{
			const double Z=-A2-(A2>=0.?FMath::Sqrt(Disc):-FMath::Sqrt(Disc));
			if (A3!=0.) Add(Z/(3.*A3));
			if (Z!=0.) Add(B1/Z);
		}
		if (Count==3 && Knot[1]>Knot[2]) Swap(Knot[1],Knot[2]);
		Knot[Count++]=1.;
		for (int K=1;K<Count;++K)
		{
			double Left=Knot[K-1],Right=Knot[K];
			if (Left>=Best) return;
			const double Fl=Value(Left),Fr=Value(Right);
			if (FMath::Abs(Fl)<=E) Check(Left);
			if (FMath::Abs(Fr)<=E) Check(Right);
			if ((Fl<0.)==(Fr<0.) || Fl==0. || Fr==0.) continue;
			for (int T=0;T<48;++T)
			{
				const double Mid=(Left+Right)*.5;
				if ((Value(Mid)<0.)==(Fl<0.)) Left=Mid;
				else Right=Mid;
			}
			Check((Left+Right)*.5);
		}
	};
	for (int S=0;S<2;++S)
		for (int K=0;K<3;++K)
			Volume(X[S][1]-X[S][0],X[S][2]-X[S][0],X[1-S][K]-X[S][0],
				D[S][1]-D[S][0],D[S][2]-D[S][0],D[1-S][K]-D[S][0]);
	for (int P=0;P<3;++P) for (int K=0;K<3;++K)
		Volume(X[0][(P+1)%3]-X[0][P],X[1][(K+1)%3]-X[1][K],X[1][K]-X[0][P],
			D[0][(P+1)%3]-D[0][P],D[1][(K+1)%3]-D[1][K],D[1][K]-D[0][P]);
	if (Degenerate) return ERoot::Unresolved;
	if (Best>1.) return ERoot::Clear;
	Out=Best;
	return ERoot::Touch;
}

static double Interval(const FVector (&X)[3],const FVector (&Y)[3],
	const FVector& N,const double (&ToA)[3],const double (&ToB)[3])
{
	// Every vertex pair must close its projected material gap before a
	// crossing can occur. For a common separating plane, the first of
	// those nine zeros is an admissible advance (the same pair must be
	// used at both times). A vertex sliding along the plane must not
	// make an unrelated point appear to be at the end of its travel.
	double T=1.;
	for (int I=0;I<3;++I)
		for (int J=0;J<3;++J)
		{
			const double Last=ToB[J]-ToA[I];
			if (Last>1.e-12) continue;
			const double First=(Y[J]-X[I])|N;
			if (First<=1.e-12) return 0.;
			T=FMath::Min(T,First/(First-FMath::Min(0.,Last)));
		}
	return T;
}
static FVector Coordinates(const FVector (&V)[3],FVector P)
{
	const FVector W=FSurface::Barycentric(V[0]*100.,V[1]*100.,V[2]*100.,P*100.);
	const FVector B=W.ComponentMax(FVector::ZeroVector);
	const double Sum=B.X+B.Y+B.Z;
	return Sum>0.?B/Sum:FVector::XAxisVector;
}
static double Edge2(const FVector (&F)[3])
{
	return FMath::Max3((F[1]-F[0]).SizeSquared(),(F[2]-F[0]).SizeSquared(),(F[2]-F[1]).SizeSquared());
}
static FVector Normal(const FVector (&P)[3])
{
	return ((P[1]-P[0])^(P[2]-P[0])).GetSafeNormal(1.e-30);
}
static void LineEnds(const FVector (&A)[3],const FVector (&B)[3],TArray<FVector,TInlineAllocator<6>>& Out)
{
	const FVector N=Normal(B);
	for (int I=0;I<3;++I)
	{
		const auto L=A[I],R=A[(I+1)%3];
		const double D=(L-B[0])|N,E=(R-B[0])|N;
		if (D*E>0. || FMath::Abs(D-E)<=1.e-15) continue;
		const FVector M=L+(R-L)*(D/(D-E));
		const FVector W=FSurface::Barycentric(B[0]*100.,B[1]*100.,B[2]*100.,M*100.);
		if (W.GetMin()>=-1.e-8 && W.GetMax()<=1.+1.e-8) Out.Add(M);
	}
}
}
// MayExempt is a cheap negative test. A positive result still needs the
// material paths, thickness and interval proof for this actual crossing.
bool FContactGeometry::Contiguous(int32 I,int32 U,int32 J,int32 V) const
{
	const auto& P=Proxies[I];
	const auto& Q=Proxies[J];
	if (P.Skin<0 || Q.Skin<0) return I==J;
	if (P.Site!=Q.Site || U<0 || V<0) return false;
	if (I==J && U==V) return true;
	const auto& Left=*Skins->Patches[P.Skin].Region;
	const auto& Right=*Skins->Patches[Q.Skin].Region;
	const auto& A=Left.Faces[U].Vertices;
	const auto& B=Right.Faces[V].Vertices;
	// Crossing a skin ownership partition or a UV seam is not a new
	// impact when both surfaces share the same physical mesh edge.
	int Edges=0;
	for (int K=0;K<3;++K)
	{
		const auto& X=Left.Vertices[A[K]];
		for (int M=0;M<3;++M)
		{
			const auto& Y=Right.Vertices[B[M]];
			if ((X.Id<0 || X.Id!=Y.Id) && (X.Weld<0 || X.Weld!=Y.Weld)) continue;
			if (++Edges>=2) return true;
			break;
		}
	}
	return false;
}

// Check the deformed triangles at a trial end point before admitting
// any terminal normal impulse. The start feature can slide along an
// edge or rotate. A distance to the old infinite tangent is insufficient.
bool FContactGeometry::EndGap(TConstArrayView<FTransform> Pose,const FTouch& T,double& Gap,bool Certify) const
{
	using namespace SkinContact;
	const auto& X=Proxies[T.A];
	const auto& Y=Proxies[T.B];
	const auto& L=Skins->Patches[X.Skin];
	const auto& R=Skins->Patches[Y.Skin];
	const auto A=T.Face.X,B=T.Face.Y;
	FVector U[3],V[3];
	auto Evaluate=[&](const FSkinPatch& P,int Face,FVector (&Triangle)[3])
	{
		for (int K=0;K<3;++K)
		{
			FVector World=FVector::ZeroVector;
			for (const auto& M:P.Skin[P.Region->Faces[Face].Vertices[K]])
				World+=Pose[M.Node].TransformPosition(M.Local)*M.Weight;
			Triangle[K]=World;
		}
	};
	Evaluate(L,A,U);
	Evaluate(R,B,V);
	FTouchPoint W;
	if (!Closest(U,V,W)) return false;
	if (W.Gap<=1.e-11)
	{
		// For an intersecting trial estimate the displacement along
		// the original normal that would separate the actual features.
		// On a rolling edge the old plane alone can overestimate this
		// distance by the entire length of a triangle. Either face normal
		// or any edge cross product supplies a valid separating plane.
		// This is only a predictor. An actual intersection always reports
		// negative clearance and must still pass a fresh surface query.
		const FVector Axis=T.Point.N;
		auto AxisGap=[&](FVector N)
		{
			double D=N|Axis;
			if (D<0.) { N=-N; D=-D; }
			if (D*D<=1.e-16*N.SizeSquared()) return -DBL_MAX;
			return (FMath::Min3(V[0]|N,V[1]|N,V[2]|N)-FMath::Max3(U[0]|N,U[1]|N,U[2]|N))/D;
		};
		const FVector EU[]={U[1]-U[0],U[2]-U[1],U[0]-U[2]};
		const FVector EV[]={V[1]-V[0],V[2]-V[1],V[0]-V[2]};
		Gap=FMath::Max3(AxisGap(Axis),AxisGap(EU[0]^EU[1]),AxisGap(EV[0]^EV[1]));
		for (const FVector& XAxis:EU) for (const FVector& YAxis:EV)
			Gap=FMath::Max(Gap,AxisGap(XAxis^YAxis));
		Gap=FMath::Min(-1.e-12,Gap);
		return true;
	}
	if ((W.N|T.Point.N)<.9999) return false;
	Gap=W.Gap;
	if (Certify && Gap<=Tol && X.Site==Y.Site)
	{
		auto* Found=Skins->Queries.Find(FIntPoint(T.A,T.B));
		if (!Found) return false;
		bool Entire=false;
		TArray<FVector,TInlineAllocator<4>> Crossings;
		if (!(*Found)->KeepMaterial(L,R,A,B,U,V,W.A,W.B,Crossings,Entire)) return false;
	}
	return true;
}

bool FSkinPair::KeepMaterial(const FSkinPatch& L,const FSkinPatch& R,int FA,int FB,
	const FVector (&A)[3],const FVector (&B)[3],const FVector& P,const FVector& Q,TArray<FVector,TInlineAllocator<4>>& Crossings,bool& WholePair,double* Segment,bool NeedContour)
{
	using namespace SkinContact;
	const auto* Ref=L.Folds && L.Folds==R.Folds?L.Folds->Resolve():nullptr;
	FFoldLine Line;
	Line.Face[0]=L.Region->Faces[FA].RenderTriangle;
	Line.Face[1]=R.Region->Faces[FB].RenderTriangle;
	const bool SharedDomain=Ref!=nullptr;
	if (!SharedDomain && !Segment) return true;
	const bool Possible=SharedDomain && Ref->MayExempt(Line.Face[0],Line.Face[1]);
	// Classify once for the complete closed product of the two
	// reference triangles, if a certificate exists. Each later
	// barycentric witness lies in this immutable material domain.
	FReferenceFolds::FNearestPaths* Routes=nullptr;
	bool EntireCrossing=false;
	if (Possible)
	{
		auto& Domain=Coverage.FindOrAdd(FIntPoint(FA,FB));
		auto& State=Domain.State;
		if (State==0)
		{
			FVector V[2][3],Center[2];
			double Radius[2]{};
			for (int D=0;D<2;++D)
			{
				Ref->ReferenceTriangle(Line.Face[D],V[D]);
				Center[D]=(V[D][0]+V[D][1]+V[D][2])/3.;
				for (const auto& U:V[D]) Radius[D]=FMath::Max(Radius[D],(Center[D]-U).Size()+1.e-10);
			}
			const TConstArrayView<FVector> Triangles[2]={V[0],V[1]};
			FReferenceFoldInterval Proof;
			const auto Answer=Ref->Bound(Line.Face,Triangles,Center,Radius,Proof,[]{return Input::FNativePhase::Cancelled();});
			if (Answer==EReferenceFold::Accepted) State=1;
			else if (Answer==EReferenceFold::NoPath || Answer==EReferenceFold::Chord ||
				Answer==EReferenceFold::MissingShape)
			{
				// A lower bound on the complete material domain proves
				// that no witness is exempt. The *moving* application
				// point must still be recovered from this intersection.
				State=-2;
				if (Reason.IsEmpty()) Reason=ReferenceFoldName(Answer);
			}
			else State=-1;
			if (State==1)
			{
				++Whole;
				if (Reason.IsEmpty()) Reason=ReferenceFoldName(Answer);
			}
		}
		if (State==1) { WholePair=true; ++Folded; return false; }
		EntireCrossing=State==-2;
		if (!EntireCrossing && !Domain.Paths) Domain.Paths=MakeUnique<FReferenceFolds::FNearestPaths>();
		Routes=Domain.Paths.Get();
	}
	if (!Possible && !Reason.IsEmpty() && !Segment) return true;
	TArray<FVector,TInlineAllocator<6>> Ends;
	LineEnds(A,B,Ends); LineEnds(B,A,Ends);
	double D=0.;
	FVector X=(P+Q)*.5,Y=X;
	for (auto U:Ends) for (auto V:Ends)
		if ((V-U).SizeSquared()>D) {D=(V-U).SizeSquared();X=U;Y=V;}
	if (Segment) *Segment=FMath::Sqrt(D);
	if (!SharedDomain || (!Possible && !Reason.IsEmpty()))
	{
		if (NeedContour && D>0.) Crossings.Add((X+Y)*.5);
		return true;
	}
	if (EntireCrossing)
	{
		if (D>0.) Crossings.Add(FMath::Lerp(X,Y,.5));
		return true;
	}
	for (int I=0;I<2;++I)
	{
		const FVector M=I?Y:X;
		Line.End[I]=M*100.;
		Line.Bary[0][I]=L.OnOriginal(FA,Coordinates(A,D>0.?M:P));
		Line.Bary[1][I]=R.OnOriginal(FB,Coordinates(B,D>0.?M:Q));
	}
	TArray<FReferenceFoldInterval> Interval;
	const int Prior=Routes?Routes->Reused:0;
	const int64 Proofs=Routes?Routes->Bounded:0;
	const int64 Searches=Routes?Routes->Searches:0,Close=Routes?Routes->NearThreshold:0,Intervals=Routes?Routes->Intervals:0;
	if (!Ref->Classify(Line,FReferenceFolds::ReferenceToleranceCm,Interval,[]{return Input::FNativePhase::Cancelled();},Routes) || !Interval.Num())
		return true;
	if (Routes)
	{
		ReusedRoutes+=Routes->Reused-Prior;
		RouteBounds+=Routes->Bounded-Proofs;
		FoldSearches+=Routes->Searches-Searches;
		FoldSensitive+=Routes->NearThreshold-Close;
		FoldIntervals+=Routes->Intervals-Intervals;
	}
	// For a rejected broad test classify a single actual witness for
	// attribution, without ever turning it into an exemption.
	if (Reason.IsEmpty()) Reason=ReferenceFoldName(Interval[0].Reason);
	if (!Possible) return true;
	bool Accepted=false,Kept=false;
	if (Segment) *Segment=0.;
	for (const auto& Part:Interval)
	{
		if (Part.Reason==EReferenceFold::Accepted) {Accepted=true;continue;}
		Kept=true;
		if (Segment) *Segment=FMath::Max(*Segment,FMath::Sqrt(D)*(Part.To-Part.From));
		if (D>0.)
		{
			// Preserve each disjoint unproven segment, including a shorter
			// segment on the other side of a verified reference fold.
			Crossings.Add(FMath::Lerp(X,Y,(Part.From+Part.To)*.5));
		}
	}
	if (!Kept){++Folded;return false;}
	if (Accepted) ++Partial;
	return true;
}

namespace
{
// Enclose the transformed primitive by a segment and a radius. Nonuniform
// scale uses an operator-norm upper bound, including the primitive pose.
// Projection gives a separation lower bound, never a contact witness.
struct FPrimitiveTube
{
	FVector P=FVector::ZeroVector,V=FVector::ZeroVector;
	double Radius=0.;
	void Set(const FShape& Shape,const FTransform& M)
	{
		P=M.TransformPosition(Shape.Pose.GetTranslation());
		if (Shape.Kind==EShape::Capsule)
			V=M.TransformVector(Shape.Pose.TransformVector(FVector(0.,0.,Shape.HalfLength)));
		Radius=Shape.Radius*Shape.Pose.GetScale3D().GetAbsMax()*M.GetScale3D().GetAbsMax();
	}
	double Bound(const FBox& Box,FVector N) const
	{
		return ((Box.GetCenter()-P)|N)-(Box.GetExtent()|N.GetAbs())-FMath::Abs(V|N)-Radius-1.e-12;
	}
	double Face(const FVector& A,const FVector& B,const FVector& C,const FVector& N) const
	{
		return FMath::Min3((A-P)|N,(B-P)|N,(C-P)|N)-FMath::Abs(V|N)-Radius-1.e-12;
	}
	FVector Axis(FVector Center) const
	{
		const FVector D=Center-P;
		return (D-V*FMath::Clamp((D|V)/FMath::Max(V.SizeSquared(),1.e-30),-1.,1.)).GetSafeNormal(1.e-28);
	}
};

// Test a material edge against the interior of the opposite face for
// the *entire* interval. A grazing or uncertain predicate proves nothing.
static bool PiercedThroughout(const FVector (&A)[3],const FVector (&B)[3],
	const FVector (&C)[3],const FVector (&D)[3],double ChordError)
{
	const double E=2.*ChordError+2.e-12; // difference of two moving points
	auto Sign=[E](FVector X,FVector Y,FVector Z,FVector U,FVector V,FVector W)
	{
		const double P=(X^Y)|Z, Q=(U^V)|W;
		if (!(P*Q>0.)) return 0;
		const double XMax=FMath::Sqrt(FMath::Max(X.SizeSquared(),U.SizeSquared()));
		const double YMax=FMath::Sqrt(FMath::Max(Y.SizeSquared(),V.SizeSquared()));
		const double ZMax=FMath::Sqrt(FMath::Max(Z.SizeSquared(),W.SizeSquared()));
		const double DX=(U-X).Size(),DY=(V-Y).Size(),DZ=(W-Z).Size();
		// For three linear chords f=det(x,y,z) deviates from its
		// secant by at most max|f''|/8. Expand the remaining error
		// by multilinearity, including mixed and cubic terms.
		const double Linear=.25*(DX*DY*ZMax+DX*DZ*YMax+DY*DZ*XMax);
		const double Bend=E*(XMax*YMax+YMax*ZMax+ZMax*XMax+E*(XMax+YMax+ZMax+E));
		if (!(FMath::Min(FMath::Abs(P),FMath::Abs(Q))>Linear+Bend+1.e-13*XMax*YMax*ZMax)) return 0;
		return P>0.?1:-1;
	};
	int Plane[3];
	for (int I=0;I<3;++I)
		Plane[I]=Sign(B[1]-B[0],B[2]-B[0],A[I]-B[0],D[1]-D[0],D[2]-D[0],C[I]-D[0]);
	for (int I=0;I<3;++I)
	{
		const int J=(I+1)%3;
		if (Plane[I]*Plane[J]>=0) continue;
		int Inside=0;
		for (int K=0;K<3;++K)
		{
			const int M=(K+1)%3;
			const int Side=Sign(A[J]-A[I],B[K]-A[I],B[M]-A[I],C[J]-C[I],D[K]-C[I],D[M]-C[I]);
			if (!Side || (Inside && Side!=Inside)) break;
			if (K==2) return true;
			Inside=Side;
		}
	}
	return false;
}
}

void FSkinPair::Run(const FScene& S,const FContactGeometry& G,TArrayView<FSkinPatch> Patches,int I,int J,FCrossing* Hit,uint64 Epoch)
{
	using namespace SkinContact;
	const double JobStart=FPlatformTime::Seconds();
	if (!Hit) { Arrival=DBL_MAX; Expansion.Reset(); Active.Reset(); Witnesses.Reset(); Adjacent.Reset(); Nearest.Reset(); LeftTime=Epoch; }
	TArray<FTouch> Ahead;
	const auto& PA=G.Proxies[I]; const auto& PB=G.Proxies[J];
	auto* L=PA.Skin>=0?&Patches[PA.Skin]:nullptr;
	auto& R=Patches[PB.Skin];
	const auto& Begin=G.Start[I]; const auto& End=S.Step.World[PA.Node];
	const bool Self=PA.Site==PB.Site;
	const double Margin=Hit?0.:G.Requested(PA,PB);
	FPressureLaw Pad;
	Pad.Bind(S.Model.Bodies[PA.Body].Material.Compression,S.Model.Bodies[PB.Body].Material.Compression);
	const bool TwoFaces=L && Pad.Stroke>0. && Pad.AreaLimit()<=0.;
	const bool Potential=!L && !PA.Plane && Pad.Stroke>0. && Pad.AreaLimit()<=0. && G.SampledInitial &&
		S.Model.Bodies[PA.Body].Shapes[PA.Id].Kind==EShape::Sphere;
	const double Band=Hit?0.:FMath::Max3(G.SupportBand,Margin,(TwoFaces || Potential)?Pad.Stroke:0.);
	const double Curvature=Hit?G.Path.Sag[I]+G.Path.Sag[J]:0.;
	const bool Curved=Hit && (Curvature>Tol*.0625 || (!L && G.Path.Arcs[PA.Node].Spin>UE_DOUBLE_PI*.5));
	const double Range=FMath::Max(Tol,Band)+Curvature;
	const auto* Touching=(Hit && L && LeftTime==Epoch && !Active.IsEmpty()) ? &Active : nullptr;
	FRelativeSweep Relative;
	if (Hit && L && Self)
	{
		if (!CommonChart.IsSet()) CommonChart=FRelativeSweep::SharedBase(G,*L,R);
		Relative.Build(S,G,*L,R,CommonChart.GetValue());
		if (Relative.Stationary)
		{
			++RigidCommon;
			LastCost[1]=0;
			JobSeconds+=FPlatformTime::Seconds()-JobStart;
			return;
		}
	}
	const bool RelativeFrame=Relative.Sag<Curvature;
	const double PlaneRange=RelativeFrame?Tol+Relative.Sag:Range;
	const double Spin=L?0.:Begin.GetRotation().AngularDistance(End.GetRotation());
	const FVector Move=End.GetTranslation()-Begin.GetTranslation();
	const auto* Primitive=L||PA.Plane ? nullptr : &S.Model.Bodies[PA.Body].Shapes[PA.Id];
	const bool RoundFace=Primitive && Primitive->Kind==EShape::Sphere &&
		Begin.GetScale3D().GetAbs().GetMax()-Begin.GetScale3D().GetAbs().GetMin()<1.e-9;
	// Signed, single-valued charts can resolve compression. The unsigned
	// distance between two open meshes alone cannot certify an interior.
	const double Stroke=(TwoFaces || (!L && (PA.Plane || RoundFace || Pad.AreaLimit()>0.)))?Pad.Stroke:0.;
	auto SurfaceCell=[&](int A,int B,const FVector (&U)[3],const FVector (&V)[3],FTouch& Cell,bool Measure)
	{
		if (!TwoFaces || !L->Outward.IsValidIndex(A) || !R.Outward.IsValidIndex(B)) return false;
		const auto* Side=G.IncidentSides.Find(FIntVector4(I,J,A,B));
		return IntegrateFaces(Pad,U,V,L->Handedness*L->Outward[A],R.Handedness*R.Outward[B],Side,Cell,Measure);
	};
	const bool Tube=Primitive && (Primitive->Kind==EShape::Capsule || Primitive->Kind==EShape::Sphere)
		&& (!Hit || Begin.GetScale3D()==End.GetScale3D());
	FPrimitiveTube FromTube,ToTube;
	double Arc=0.;
	if (Tube)
	{
		FromTube.Set(*Primitive,Begin);
		ToTube.Set(*Primitive,Hit?End:Begin);
		// The support of a segment swept by the shortest rotation differs
		// from the endpoint chord by <= r * theta^2 / 8. A sphere about
		// the rotation pivot contributes no angular travel to this bound.
		const auto Delta=Begin.GetRotation().UnrotateVector(FromTube.P-Begin.GetTranslation());
		const double Arm=Delta.Size()+FromTube.V.Size();
		Arc=Hit ? Arm*Spin*Spin*.125+1.e-12 : 0.;
	}
	Stack.Reset();
	Leaves.Reset();
	FSkinFront* Front=nullptr;
	if (G.FreshSearch) Cut=FSkinFront{};
	if (L && L->BVH.Num()+R.BVH.Num()>=128)
	{
		Front=&Cut;
		Retained+=Front->Begin(*L,R,Stack,Hit!=nullptr,Band+FMath::Min(Curvature,Relative.Sag));
	}
	else if (Tube)
	{
		Front=&Cut;
		// A concentric isotropic support does not change its occupied set
		// under spin. Its actual material rotation still drives friction.
		const FVector LocalScale=Primitive->Pose.GetScale3D().GetAbs();
		const FVector Scale=Begin.GetScale3D().GetAbs();
		const bool Invariant=Primitive->Kind==EShape::Sphere && Primitive->Pose.GetTranslation().IsZero() &&
			Scale.GetMin()==Scale.GetMax() && LocalScale.GetMin()==LocalScale.GetMax();
		const double Extra=Hit && !Invariant?.125*PA.Radius*Spin*Spin:0.;
		const int Kept=Front->BeginRigid(Begin,End,R,Stack,Hit!=nullptr,Range,Extra,Epoch,Invariant);
		RigidLeaves+=Kept;
		Retained+=Kept;
	}
	else Stack.Emplace(L?0:INDEX_NONE,0);
	if (Stack.IsEmpty())
	{
		// The entire front is covered. There is no face to query, so
		// avoid touching the arc workspace or computing a fixed-face test.
		JobSeconds+=FPlatformTime::Seconds()-JobStart;
		return;
	}
	double Lower=0.;
	bool Neighbor=false;
	// Multiple triangles often ask for exactly the same subdivision time.
	// Tag the chart by trial, never by the address of reusable state. No
	// time quantization or cross-step reuse is permitted here.
	struct FPathSample
	{
		struct FEntryAt { FTransform Pose; double Time=0.; uint64 Epoch=0; };
		uint64 Generation=0;
		TArray<FEntryAt> Storage;
		int Offset=0;
		void Begin(int32 N,double T)
		{
			// Reserve separate slots for the three most reused dyadic
			// fractions. Large trees keep a single linear workspace.
			const int Slots=N<=1024 ? 4 : 1;
			Offset=Slots==1 ? 0 : N*(T==.5 ? 1 : T==.25 ? 2 : T==.75 ? 3 : 0);
			if (Storage.Num()<N*Slots) Storage.SetNum(N*Slots);
		}
		const FTransform& At(const FTrialMotion& Chart,int Node,double T,FSkinPair& Owner)
		{
			auto& Out=Storage[Offset+Node];
			if (Out.Epoch!=Generation || Out.Time!=T)
			{
				++Owner.LocalEvaluations;
				const auto& Arc=Chart.Arcs[Node];
				Out.Pose=Arc.Parent<0?Arc.Local(T):Arc.Local(T)*At(Chart,Arc.Parent,T,Owner);
				Out.Epoch=Generation;Out.Time=T;
			}
			else ++Owner.CachedNodes;
			return Out.Pose;
		}
	};
	static thread_local FPathSample Cache;
	Cache.Generation=G.Path.Generation;
	FVector FaceOrigin,FaceNormal;
	const bool Planar=Hit && !L && G.FixedFace(S,I,(R.BVH[0].Begin+R.BVH[0].Finish).ExpandBy(Curvature),FaceOrigin,FaceNormal);
	TBitArray<TInlineAllocator<24>> Seen;
	if (Planar) Seen.Init(false,R.Prev.Num());
	auto Corners=[&](int Face,FVector Origin,FVector Normal,bool Interior)
	{
		// Inside a single fixed planar face, the minimum over a curved
		// triangle at any instant is attained at one of its vertices.
		++PlaneTriangles;
		const auto F=R.Region->Faces[Face].Vertices;
		const double D[]={ (R.Prev[F.X]-Origin)|Normal,(R.Prev[F.Y]-Origin)|Normal,(R.Prev[F.Z]-Origin)|Normal };
		const bool WasTouching=FMath::Min3(D[0],D[1],D[2])<=Tol;
		for (int K=0;K<3;++K)
		{
			const int V=F[K];
			if (Interior)
			{
				if (Seen[V]) continue;
				Seen[V]=true;
			}
			const double Remaining=(R.Next[V]-Origin)|Normal;
			const double Advance=D[K]-Remaining;
			double Time;
			if (Interior)
			{
				if (D[K]<=Tol) Hit->RecordCompression(D[K],Remaining,Stroke);
				if (ChordMinimum(D[K],Remaining,Curvature)>1.e-12 ||
					(D[K]<=Tol && -ChordMinimum(-D[K],-Remaining,Curvature)<=Tol)) continue;
				++CurvePairs;
				const auto& Chart=G.Path;
				double Speed=0.,Sag=1.e-12;
				for (const auto& X:R.Skin[V])
				{
					const auto& Arc=Chart.Arcs[X.Node];
					const double Arm=G.MaterialStart[X.Node].TransformVector(X.Local).Size();
					Speed+=X.Weight*(Arc.Speed+Arc.Spin*Arm);
					Sag+=X.Weight*Arc.Error(Arm);
				}
				auto Gap=[&](double T)
				{
					++ArcProbes; ++ExactQueries;
					Cache.Begin(Chart.Arcs.Num(),T);
					FVector P=FVector::ZeroVector;
					for (const auto& X:R.Skin[V])
						P+=X.Weight*Cache.At(Chart,X.Node,T,*this).TransformPosition(X.Local);
					return (P-Origin)|Normal;
				};
				Time=TracePointPlane(G.Horizon,Speed,Sag,Tol,D[K],Remaining,Gap,[](){return Input::FNativePhase::Cancelled();});
			}
			else
			{
				if (D[K]<=Tol || Remaining>1.e-12) continue;
				Time=D[K]/Advance;
			}
			if (Time>=Hit->Fraction) continue;
			const FVector Point=FMath::Lerp(R.Prev[V],R.Next[V],Time);
			if (!Interior && !G.FacesPoint(S,I,Point,Normal)) continue;
			*Hit={Time,I,J,false};
			Hit->Direction=Normal;
			Hit->OnSecond=R.Prev[V];
			Hit->Advance=Advance;
			Hit->Offset=-.55*Tol;
			Hit->FaceB=Face;
			for (const auto& T:R.Skin[V])
				Hit->Initial-=T.Weight*(G.Incoming[T.Node].At(G.MaterialStart[T.Node].TransformPosition(T.Local))|Normal);
			NewCorners+=WasTouching;
		}
	};
	auto Candidate=[&](int A,int B)
	{
		Lower=0.;
		Neighbor=false;
		if (L==&R)
		{
			if (A>=B) return false;
			const FIntVector U=R.Region->Faces[A].Vertices,V=R.Region->Faces[B].Vertices;
			for (int K=0;K<3;++K) for (int J0=0;J0<3;++J0)
				if (U[K]==V[J0]) { ++Shared;Neighbor=true;return false; }
		}
		if (L && Self)
		{
			// Each face was built against these immutable vertex tables.
			// Read the two triples once; no approximate weld or joint test.
			const auto U=L->Region->Faces[A].Vertices,V=R.Region->Faces[B].Vertices;
			const auto* Left=L->Region->Vertices.GetData();
			const auto* Right=R.Region->Vertices.GetData();
			auto Shares=[](const auto& X,const auto& Y)
			{
				return (X.Id>=0 && X.Id==Y.Id) || (X.Weld>=0 && X.Weld==Y.Weld);
			};
			auto Linked=[&](int I)
			{
				return Shares(Left[I],Right[V.X]) || Shares(Left[I],Right[V.Y]) || Shares(Left[I],Right[V.Z]);
			};
			if (Linked(U.X) || Linked(U.Y) || Linked(U.Z)) {++Shared;Neighbor=true;return false;}
		}
		// A previously loaded feature may separate and re-enter within
		// the same candidate. Only the interval test may skip its sweep.
		if (Touching && Touching->Contains(FIntPoint(A,B))) ++PriorFeatures;
		++Tested;
		if (Planar) { Corners(B,FaceOrigin,FaceNormal,true); return false; }
		if (Tube)
		{
			// The closest corner of a box is generally not on its face.
			// Use the three actual material points on the same separating
			// axis at each endpoint before entering the curved path query.
			const auto& F=R.Region->Faces[B].Vertices;
			const auto* EndPoints=Hit?R.Next.GetData():R.Prev.GetData();
			const FVector N=ToTube.Axis((EndPoints[F.X]+EndPoints[F.Y]+EndPoints[F.Z])/3.);
			const double Gap=ToTube.Face(EndPoints[F.X],EndPoints[F.Y],EndPoints[F.Z],N);
			if (Gap>Range+Arc && (!Hit || FromTube.Face(R.Prev[F.X],R.Prev[F.Y],R.Prev[F.Z],N)>Range+Arc))
			{
				Lower=Gap;
				++ConvexClear;
				return false;
			}
		}
		if (L)
		{
			FVector U[3],V[3];
			R.Triangle(B,0.,V);
			L->Triangle(A,0.,U);
			if (Clear(*L,R,A,B,U,V,Hit!=nullptr,Lower,PlaneRange,RelativeFrame?&Relative.Carry:nullptr)) {++Pruned; RelativePlanes+=RelativeFrame; return false;}
		}
		return true;
	};
	struct FFeatureSample
	{
		double T=0.;
		FVector U[3]{},V[3]{};
		FTransform Pose=FTransform::Identity;
		FTouchPoint W;
		bool Valid=true;
	};
	// Output orientation and witness filtering depend on the query. Store
	// only the raw closest pair before either of those, at precisely t=0.
	// Both the static pass and all retries have the same immutable charts.
	auto SurfaceAt=[&](int A,int B,double T,const FVector (&U)[3],const FVector (&V)[3],const FTransform& Pose,FTouchPoint& W)
	{
		FStartPoint* Slot=nullptr;
		if (T==0.)
		{
			constexpr int Capacity=16;
			if (StartPoints.IsEmpty()) StartPoints.SetNum(Capacity);
			Slot=&StartPoints.GetData()[(uint32(A)*7u+uint32(B))&(Capacity-1)];
			if (Slot->Epoch==Epoch && Slot->A==A && Slot->B==B)
			{
				W=Slot->Point;
				++StartHits;
				return true;
			}
		}
		++ExactQueries;
		if (L)
		{
			if (!Closest(U,V,W)) return false;
			if (TwoFaces)
			{
				FTouch Cell;
				Cell.Point=W;
				// A separated pressure patch measures along its material normal,
				// not the nearest pair. Keep the separating witness until loaded.
				if (SurfaceCell(A,B,U,V,Cell,false) && Cell.Point.Gap<=0.) W=Cell.Point;
			}
		}
		else W=FaceContact(S,PA,Pose,V);
		if (Slot) *Slot={Epoch,A,B,W};
		return true;
	};
	auto TraceFace=[&](int A,int B,FFeatureSample& Found)
	{
		++CurvePairs;
		const int64 StartedAt=ArcProbes;
		const auto& Chart=G.Path;
		auto Motion=[&](const FSkinPatch& Skin,int Id,double T,FVector (&Tri)[3])
		{
			if (T<=0. || T>=1.) { Skin.Triangle(Id,T,Tri);return; }
			const auto& F=Skin.Region->Faces[Id].Vertices;
			for (int K=0;K<3;++K)
			{
				Tri[K]=FVector::ZeroVector;
				for (const auto& X:Skin.Skin[F[K]])
					Tri[K]+=X.Weight*Cache.At(Chart,X.Node,T,*this).TransformPosition(X.Local);
			}
		};
		auto Rate=[&](const FSkinPatch& Skin,int Id)
		{
			double V=0.;
			const auto& F=Skin.Region->Faces[Id].Vertices;
			for (int K=0;K<3;++K)
			{
				double Speed=0.;
				for (const auto& X:Skin.Skin[F[K]])
				{
					const auto& Q=Chart.Arcs[X.Node];
					Speed+=X.Weight*(Q.Speed+Q.Spin*G.MaterialStart[X.Node].TransformVector(X.Local).Size());
				}
				V=FMath::Max(V,Speed);
			}
			return V;
		};
		auto Eval=[&](double T,FFeatureSample& P)
		{
			++ArcProbes;
			if (T>0. && T<1.) Cache.Begin(Chart.Arcs.Num(),T);
			P.T=T;
			Motion(R,B,T,P.V);
			if (L)
			{
				Motion(*L,A,T,P.U);
				if (RelativeFrame)
				{
					// The pose field holds the common chart for skin against skin.
					const int Base=CommonChart.GetValue();
					P.Pose.SetRotation((T<=0. ? G.MaterialStart[Base] : T>=1. ?
						S.Step.World[Base] : Cache.At(Chart,Base,T,*this)).GetRotation());
				}
			}
			else P.Pose=T<=0.?Begin:T>=1.?End:Cache.At(Chart,PA.Node,T,*this);
			P.Valid=SurfaceAt(A,B,T,P.U,P.V,P.Pose,P.W);
			if (!P.Valid) P.W.Gap=0.;
		};
		// Use one co-rotating chart for the separation planes, the
		// witness interpolation AND the quadratic error bound. The
		// measured material points, normals and TOI remain in world space.
		const auto PlaneAxis=[&](const FFeatureSample& P)
		{
			return RelativeFrame?P.Pose.GetRotation().UnrotateVector(P.W.N):P.W.N;
		};
		const auto Gap=[&](const FFeatureSample& P,FVector Axis)
		{
			if (RelativeFrame) Axis=P.Pose.GetRotation().RotateVector(Axis);
			const auto Min=[&](const FVector (&X)[3]) {return FMath::Min3(X[0]|Axis,X[1]|Axis,X[2]|Axis);};
			if (L) return Min(P.V)-FMath::Max3(P.U[0]|Axis,P.U[1]|Axis,P.U[2]|Axis);
			if (PA.Plane) return FMath::Min3(SupportDistance(S,PA,P.Pose,P.V[0],Axis),SupportDistance(S,PA,P.Pose,P.V[1],Axis),SupportDistance(S,PA,P.Pose,P.V[2],Axis));
			return Min(P.V)+SupportDistance(S,PA,P.Pose,FVector::ZeroVector,Axis);
		};
		const auto Cover=[&](const FFeatureSample& P,const FFeatureSample& Q)
		{
			// Interpolate the material coordinates of the two witnesses.
			// The chord correction includes the mixed barycentric term.
			auto Mix=[&](const FVector (&U)[3],const FVector (&V)[3],FVector X,FVector Y)
			{
				const FVector D=Coordinates(V,Y)-Coordinates(U,X);
				if (RelativeFrame)
				{
					const FVector L0=D.Y*(U[1]-U[0])+D.Z*(U[2]-U[0]);
					const FVector L1=D.Y*(V[1]-V[0])+D.Z*(V[2]-V[0]);
					return .25*(Q.Pose.GetRotation().UnrotateVector(L1)-P.Pose.GetRotation().UnrotateVector(L0)).Size();
				}
				return .25*(D.X*(V[0]-U[0])+D.Y*(V[1]-U[1])+D.Z*(V[2]-U[2])).Size();
			};
			double Delta=Mix(P.V,Q.V,P.W.B,Q.W.B);
			if (L) Delta+=Mix(P.U,Q.U,P.W.A,Q.W.A);
			else
			{
				const FVector Displacement=P.W.A-P.Pose.TransformPosition(Q.Pose.InverseTransformPosition(Q.W.A));
				Delta+=.25*Chart.Arcs[PA.Node].Spin*(Q.T-P.T)*Displacement.Size();
			}
			return Delta;
		};
		FFeatureSample First,Last;
		Eval(0.,First); Eval(1.,Last);
		if ((!L || TwoFaces) && First.W.Gap<=Tol && Last.W.Gap<0.)
		{
			// A release and a second collision still take the TOI path below.
			Hit->RecordCompression(First.W.Gap,Last.W.Gap,Stroke);
		}
		const auto& ShapeMotion=Chart.Arcs[PA.Node];
		if (RoundFace && Tube && Stroke>0. && First.W.Gap<-Tol && Last.W.Gap<-Tol && LeftTime==Epoch)
		{
			FMaterialInterval ActiveBand;
			if (ActiveBand.Closed(First.V,Last.V,Coordinates(First.V,First.W.B),
				FromTube.P,ToTube.P,FromTube.Radius,Stroke,Curvature+2.e-12,Tol,ShapeMotion.Spin))
			{
				// A change of closest point can require another local chart.
				// No part of this particular triangle can reach the backing
				// and its closest point cannot unload. Do not reuse forces.
				if (ActiveBand.SameInterior) ++StableCharts;
				else ++ClosedCharts;
				return false;
			}
		}
		const double Arm=PA.Plane ? (First.V[0]-Begin.GetTranslation()).Size()+R.Start.Extent.Size()*2.+Move.Size() : PA.Radius;
		const double Speed=Rate(R,B)+(L?Rate(*L,A):ShapeMotion.Speed+ShapeMotion.Spin*Arm);
		const double Bend=RelativeFrame?Relative.Sag:Curvature+(PA.Plane?ShapeMotion.Error(Arm)+.25*ShapeMotion.Spin*Speed:0.);
		const auto Closed=[&](const FFeatureSample& P,const FFeatureSample& Q,double Error)
		{
			if (!L) return false;
			FVector U[3],V[3];
			if (RelativeFrame)
			{
				// Remove exactly the same rigid motion at both ends of any
				// subinterval. The relative acceleration bound is in the chart,
				// so only the interval's duration squared scales the chord error.
				const FQuat Carry=P.T==0. && Q.T==1. ? Relative.Carry :
					(Q.Pose.GetRotation()*P.Pose.GetRotation().Inverse()).GetNormalized();
				Error=Relative.Sag*FMath::Square(Q.T-P.T)+2.e-12;
				for (int K=0;K<3;++K)
				{
					U[K]=P.U[0]+Carry.UnrotateVector(Q.U[K]-Q.U[0]);
					V[K]=P.U[0]+Carry.UnrotateVector(Q.V[K]-Q.U[0]);
				}
			}
			else for (int K=0;K<3;++K) {U[K]=Q.U[K];V[K]=Q.V[K];}
			if (!PiercedThroughout(P.U,P.V,U,V,Error) && !PiercedThroughout(P.V,P.U,V,U,Error)) return false;
			++ContinuousCuts;
			return true;
		};
		const bool Crossed=TraceEncounter(Speed,Bend,Tol,First,Last,Eval,Gap,Cover,Closed,
			[](){return Input::FNativePhase::Cancelled();},Found,PlaneAxis);
		if (Crossed && Touching && Self && Found.Valid && First.Valid && Last.Valid &&
			!Found.W.N.IsNearlyZero() && !TwoFaces)
		{
			// The CCD band also reports NEW approaches that never hit
			// the actual surface. A common, co-rotating separation plane
			// proves separation for the entire drift, including the arc.
			// Retain real crossings, rebounds and distinct material sites.
			const FVector Axis=PlaneAxis(Found);
			if (G.ResolveSites.Contains(PA.Site))
			{
				// The distance band is a discovery aid. An interval with
				// a strictly separating plane cannot introduce a collision.
				if (FMath::Min(Gap(First,Axis),Gap(Last,Axis))>Bend+2.e-12)
				{
					++Transfers;
					return false;
				}
				// A crossing moving across an edge changes triangle ids
				// without producing a second impact. Check continuity on
				// BOTH material sides. Same ids alone do not rule out a
				// release followed by a genuinely new encounter.
				for (const FIntPoint F:*Touching)
				{
					if ((F.X==A && F.Y==B) || !SameFeature(*L,A,F.X,Found.U,Found.W.A) ||
						!SameFeature(R,B,F.Y,Found.V,Found.W.B)) continue;
					FFeatureSample P=First,Q=Found;
					if (Q.T>0. && Q.T<1.) Cache.Begin(Chart.Arcs.Num(),Q.T);
					Motion(*L,F.X,0.,P.U); Motion(R,F.Y,0.,P.V);
					Motion(*L,F.X,Q.T,Q.U); Motion(R,F.Y,Q.T,Q.V);
					if (!Closed(P,Q,Bend*Q.T*Q.T+2.e-12)) continue;
					++Transfers;
					return false;
				}
			}
			if (FMath::Min(Gap(First,Axis),Gap(Last,Axis))>Bend)
				for (const FIntPoint F:*Touching)
					if (SameFeature(*L,A,F.X,Found.U,Found.W.A) && SameFeature(R,B,F.Y,Found.V,Found.W.B))
					{
						++Transfers;
						return false;
					}
		}
		const int64 Samples=ArcProbes-StartedAt;
		if (Samples>128) ++LongArcs;
		if (Samples>4096 && Samples>2*PeakArcProbes)
			UE_LOG(LogTemp,Display,TEXT("Physical curve queries=%lld feature=%d:%d/%d:%d gap=[%.8g,%.8g] duration=%.9g"),
				Samples,I,A,J,B,First.W.Gap,Last.W.Gap,G.Horizon);
		PeakArcProbes=FMath::Max(PeakArcProbes,Samples);
		if (Crossed && First.W.Gap<=Tol) ++Resumed;
		return Crossed;
	};
	// Measure a change of integration cell separately from a new
	// material collision. This index only covers faces in this query.
	// A positive bound on the remaining impulse is charged even for
	// a continuous patch. Ambiguous or unloaded charts use full CCD.
	double Remainder=0.;
	if (Hit && RoundFace && Stroke>0. && LeftTime==Epoch)
	{
		CoveredEdges.Reset();
		for (const auto& T:Witnesses)
		{
			if (T.Face.Y<0 || !(T.CoveredArea>0.) || T.Point.Gap>=-Tol) continue;
			const auto F=R.Region->Faces[T.Face.Y].Vertices;
			bool Held=false;
			for (int K=0;K<3;++K)
			{
				const int P=F[K];
				// This witness belongs to the previous contact set, and
				// can predate every BVH leaf visited in the current trial.
				// Publish both samples before reading the lazy vertex pair.
				R.Position(P);
				// Convexity of distance plus a chord-error bound proves
				// movement of the same sphere/triangle overlap over [0,h].
				const double Q=FMath::Max((R.Prev[P]-FromTube.P).Size(),(R.Next[P]-ToTube.P).Size());
				if (Q+Curvature+Tol<FromTube.Radius) {Held=true;break;}
			}
			if (!Held) continue;
			for (int K=0;K<3;++K)
			{
				const int U=F[K],V=F[(K+1)%3];
				CoveredEdges.Add(FIntPoint(FMath::Min(U,V),FMath::Max(U,V)));
			}
			Remainder+=T.CoveredArea*Pad.Sample(-T.Point.Gap).Pressure*G.Horizon;
		}
		// Spatial and temporal pressure quadrature share the .2% budget.
		Remainder*=.001;
	}
	auto InsideChart=[&](int Face,const FVector (&P)[3],const FTouchPoint& W,double T)
	{
		if (RoundFace && T>0. && T<1. && LeftTime==Epoch && !Expansion.IsEmpty())
		if (const FVector* Inward=Expansion.Find(Face);Inward && (*Inward|W.N)>.999)
		{
			const auto F=R.Region->Faces[Face].Vertices;
			const double Rest=1.-T;
			const double Bend=Curvature*Rest*Rest;
			double Limit=DBL_MAX;
			const auto Bar=Coordinates(P,W.B);
			FVector Tail=FVector::ZeroVector;
			for (int K=0;K<3;++K)
			{
				const FVector Rel=R.Next[F[K]]-ToTube.P;
				Limit=FMath::Min(Limit,Rel|W.N);
				Tail+=Rel*Bar[K];
			}
			// The predictor has already added a pressure row for this
			// arriving face. The signed depth, not the candidate band,
			// controls its load. Bound the motion of a material witness
			// over the tail. A departure inside the existing contact band
			// is not another impact. Backing still requires the full CCD.
			const double MinRadius=FMath::Min(Limit,FromTube.Radius-2.*Tol)-Bend;
			const bool Covered=Tail.Size()+4.*Bend<=FromTube.Radius+Tol;
			const bool Shallow=FromTube.Radius-MinRadius<=FMath::Min(FRow::SupportDrift,.04*Stroke);
			if ((Covered || Shallow) && MinRadius>FromTube.Radius-Stroke+Tol)
			{
				++Expanded;
				return true;
			}
		}
		if (Remainder<=0. || T<=0. || T>=1. || !RoundFace || W.N.IsNearlyZero()) return false;
		const auto Q=Coordinates(P,W.B);
		const auto F=R.Region->Faces[Face].Vertices;
		bool Seam=false;
		for (int K=0;K<3;++K) if (Q[K]<=1.e-5)
		{
			const int U=F[(K+1)%3],V=F[(K+2)%3];
			if (CoveredEdges.Contains(FIntPoint(FMath::Min(U,V),FMath::Max(U,V)))) Seam=true;
		}
		if (!Seam) return false;
		const double Rest=1.-T,H=G.Horizon*Rest;
		const double Bend=Curvature*Rest*Rest;
		FVector Tail[3];
		double Depth=2.*Tol+Bend;
		for (int K=0;K<3;++K)
		{
			Tail[K]=R.Next[F[K]];
			Depth=FMath::Max(Depth,FromTube.Radius-((Tail[K]-ToTube.P)|W.N)+Bend);
		}
		if (Depth>=Stroke-Tol) return false;
		const double E=2.*Bend;
		const double A=FMath::Max((P[1]-P[0]).Size(),(Tail[1]-Tail[0]).Size())+E;
		const double B=FMath::Max((P[2]-P[0]).Size(),(Tail[2]-Tail[0]).Size())+E;
		const double Cost=.5*A*B*H*Pad.Sample(Depth).Pressure;
		if (!(Cost>=0.) || Cost>Remainder || Pad.Damping>0.) return false;
		Remainder-=Cost;
		QuadratureNs+=Cost;
		++EdgeTransfers;
		return true;
	};
	auto FacePair=[&](int A,int B)
	{
		Lower=0.;
		Neighbor=false;
		double Alpha=0.;
		bool AtRoot=false;
		FVector PreviousN=FVector::ZeroVector;
		FFeatureSample Found;
		bool Recheck=Curved || (Touching && Touching->Contains(FIntPoint(A,B)));
		if (Recheck)
		{
			if (!TraceFace(A,B,Found) || Found.T>=Hit->Fraction) return;
			Alpha=Found.T;
			AtRoot=true;
		}
		for (int It=Recheck?1:0;It<32;++It)
		{
			FVector U[3],V[3];
			if (Recheck)
			{
				for (int K=0;K<3;++K) { U[K]=Found.U[K]; V[K]=Found.V[K]; }
			}
			else R.Triangle(B,Alpha,V);
			FTouchPoint W;
			if (Recheck)
			{
				if (!Found.Valid) return;
				W=Found.W;
			}
			if (L)
			{
				if (!Recheck)
				{
					L->Triangle(A,Alpha,U);
					if (!SurfaceAt(A,B,Alpha,U,V,Begin,W)) return;
				}
				// Coincident edge/vertex pairs on a crossed patch also emit
				// unsigned closest-point rows in the positive event band. A
				// chord inside the two sheets points in the *opposite* direction
				// to the outgoing side. Do not turn it into a second wall.
				const bool Directed=!Hit && Self && !TwoFaces && G.ResolveSites.Contains(PA.Site) &&
					W.Gap<=Tol && L->Outward.IsValidIndex(A) && R.Outward.IsValidIndex(B) &&
					L->Outward[A] && R.Outward[B];
				if (Directed && W.Gap>1.e-11)
				{
					const auto N=Normal(U)*(L->Handedness*L->Outward[A]);
					const auto M=Normal(V)*(R.Handedness*R.Outward[B]);
					const FVector Side=(N-M).GetSafeNormal(1.e-24);
					if (!Side.IsZero() && (W.N|Side)<.5)
					{
						if (const auto* Incident=G.IncidentSides.Find(FIntVector4(I,J,A,B)); Incident && (*Incident|Side)>.5)
							W.N=(*Incident+Side).GetSafeNormal();
						else W.N=Side;
						W.Gap=FMath::Max(0.,(W.B-W.A)|W.N);
					}
				}
				else if (W.Gap<=1.e-11 && (!TwoFaces || W.Gap>=0.))
				{
					// At an existing intersection centroids straddle the seam.
					// Flipping a normal per triangle by centroid order produces
					// opposing reactions on one and the same pressure patch.
					if (!PreviousN.IsZero()) W.N=PreviousN;
					else if (L->Outward.IsValidIndex(A) && R.Outward.IsValidIndex(B) &&
						L->Outward[A] && R.Outward[B])
					{
						const auto N=Normal(U)*(L->Handedness*L->Outward[A]);
						const auto M=Normal(V)*(R.Handedness*R.Outward[B]);
						W.N=(N-M).GetSafeNormal(1.e-24,N);
						++NormalPairs;
					}
					else
					{
						const auto Mid=V[0]+V[1]+V[2]-U[0]-U[1]-U[2];
						auto N=Normal(U),M=Normal(V);
						if ((N|Mid)<0.) N=-N;
						if ((M|Mid)<0.) M=-M;
						W.N=(N+M).GetSafeNormal(1.e-24,N);
						++MissingNormals;
					}
				}
			}
			else
			{
				FTransform Current=Recheck?Found.Pose:Begin;
				if (!Recheck && Alpha>0.)
				{
					Current.SetTranslation(Begin.GetTranslation()+Move*Alpha);
					Current.SetRotation(FQuat::Slerp(Begin.GetRotation(),End.GetRotation(),Alpha));
				}
				if (!Recheck) SurfaceAt(A,B,Alpha,U,V,Current,W);
				if (!Recheck && Hit && !PA.Plane && W.Gap>(It?1.e-12:Tol))
				{
					FVector Last[3];
					R.Triangle(B,1.,Last);
					const double Safe=FaceAdvance(S,PA,Begin,Current,End,V,Last,W.N,1.-Alpha);
					if (Safe>=1.) return;
					if (Safe>1.e-12)
					{
						Alpha+=Safe*(1.-Alpha);
						if (Alpha>=Hit->Fraction) return;
						continue;
					}
				}
			}
			if (Hit && L && It==3 && W.Gap>1.e-11)
			{
				double Root=0.;
				const auto Status=FirstFeature(U,V,*L,A,R,B,Root);
				if (Status==ERoot::Clear) {++CubicClear; Lower=0.; return;}
				if (Status==ERoot::Touch)
				{
					++CubicHit;
					PreviousN=W.N;
					Alpha+=(1.-Alpha)*Root;
					if (Alpha>=Hit->Fraction) return;
					AtRoot=true;
					continue;
				}
				++CubicOther;
			}
			if (L && !AtRoot && (W.Gap>Tol || (Hit && It)) && !W.N.IsZero())
			{
				// A support gap is a lower bound even when the closest-feature
				// iteration finishes on an approximate direction. Certify the
				// actual end pose, not an intermediate sweep sample.
				const auto& X=Hit?L->Next:L->Prev;
				const auto& Y=Hit?R.Next:R.Prev;
				const auto& F=L->Region->Faces[A];
				const auto& H=R.Region->Faces[B];
				const double ToA[]={X[F.Vertices[0]]|W.N,X[F.Vertices[1]]|W.N,X[F.Vertices[2]]|W.N};
				const double ToB[]={Y[H.Vertices[0]]|W.N,Y[H.Vertices[1]]|W.N,Y[H.Vertices[2]]|W.N};
				Lower=FMath::Min3(ToB[0],ToB[1],ToB[2])-FMath::Max3(ToA[0],ToA[1],ToA[2]);
				if (Hit && W.Gap>1.e-11)
				{
					const double Left=FMath::Min3(V[0]|W.N,V[1]|W.N,V[2]|W.N)-
						FMath::Max3(U[0]|W.N,U[1]|W.N,U[2]|W.N);
					if (Left>1.e-12)
					{
						const double Step=Lower>1.e-12 ? 1. : Interval(U,V,W.N,ToA,ToB);
						if (Step>=1.)
						{
							if (W.Gap<=Tol) ++TerminalBands;
							return;
						}
						if (It==1 && RotatingAxis(U,V,*L,A,R,B)) {++Rotating;return;}
						if (Step>1.e-12)
						{
							PreviousN=W.N;
							Alpha+=(1.-Alpha)*Step;
							if (Alpha>=Hit->Fraction) return;
							continue;
						}
					}
				}
			}
			const bool SupportNeighbor=W.Gap>Tol && W.Gap<=Band && (L || Tube ||
				(S.Sites[PA.Site].Mode==EBase::Fixed && S.Model.Links[PA.Node].Path.IsEmpty() && G.FacesPoint(S,I,W.A,W.N)));
			if (W.Gap<=Tol || SupportNeighbor || W.Gap<Margin)
			{
				if (Hit && !It)
				{
					if (!L && S.Sites[PA.Site].Mode==EBase::Fixed && S.Model.Links[PA.Node].Path.IsEmpty() &&
						G.FacesPoint(S,I,W.A,W.N))
					{
						Corners(B,W.A,W.N,false);
						return;
					}
					if (!TraceFace(A,B,Found) || Found.T>=Hit->Fraction) return;
					Recheck=AtRoot=true;
					Alpha=Found.T;
					continue;
				}
				TArray<FVector,TInlineAllocator<4>> Crossings;
				double Segment=0.;
				const bool Contour=L && Self && !Hit && !TwoFaces && W.Gap<=1.e-11 && G.ResolveSites.Contains(PA.Site);
				const bool Measure=Contour || (!Hit && (!G.SampledInitial || !G.Clearances.IsEmpty()) && W.Gap<=Tol);
				if (L && !Self && Measure)
				{
					TArray<FVector,TInlineAllocator<6>> Ends;
					LineEnds(U,V,Ends); LineEnds(V,U,Ends);
					for (auto X:Ends) for (auto Y:Ends) Segment=FMath::Max(Segment,(X-Y).Size());
				}
				if (L && Self)
				{
					const double StartProof=FPlatformTime::Seconds();
					bool WholePair=false;
					const bool Keep=KeepMaterial(*L,R,A,B,U,V,W.A,W.B,Crossings,WholePair,Measure?&Segment:nullptr,Contour);
					FoldSeconds+=FPlatformTime::Seconds()-StartProof;
					if (!Keep) { Neighbor=WholePair; Lower=0.; return; }
				}
				if (Hit)
				{
					if (InsideChart(B,V,W,Alpha)) return;
					if (Touching && !Recheck)
						for (const FIntPoint F:*Touching)
							if (SameFeature(*L,A,F.X,U,W.A) && SameFeature(R,B,F.Y,V,W.B))
							{
								++Transfers;
								Lower=0.;
								return;
							}
					if (!Recheck && L && Alpha<Hit->Fraction)
					{
						auto Matches=[&](int X,int Y,int FA,int FB)
						{
							const auto& Xp=G.Proxies[X];
							const auto& Yp=G.Proxies[Y];
							if (Xp.Skin<0 || Yp.Skin<0 || Xp.Site!=PA.Site || Yp.Site!=PB.Site) return false;
							return Joined(*L,A,Patches[Xp.Skin],FA,U,W.A) && Joined(R,B,Patches[Yp.Skin],FB,V,W.B);
						};
						for (const auto& C:G.Patches)
						{
							if (C.Face.X<0 || C.Face.Y<0) continue;
							if (Matches(C.A,C.B,C.Face.X,C.Face.Y) || Matches(C.B,C.A,C.Face.Y,C.Face.X))
							{
								++PartitionTransfers;
								Lower=0.;
								return;
							}
						}
					}
					if (Alpha<Hit->Fraction)
					{
						*Hit={Alpha,I,J,false};
						if (G.Horizon>0.)
						{
							// The swept segment uses a constant final velocity. A
							// shorter re-integration, however, changes that velocity.
							// Predict time on the frozen-acceleration drift curve of
							// the same material points. This predicts a new trial
							// length only. The trial still requires a complete sweep.
							auto Delta=[&](const FSkinPatch& Skin,int Face,FVector Bary,double Sign)
							{
								const auto& Tri=Skin.Region->Faces[Face];
								for (int K=0;K<3;++K)
								{
									const int Vtx=Tri.Vertices[K];
									const double Weight=Sign*Bary[K];
									Hit->Advance+=Weight*((Skin.Next[Vtx]-Skin.Prev[Vtx])|W.N);
									for (const auto& X:Skin.Skin[Vtx])
									{
										const auto P=G.MaterialStart[X.Node].TransformPosition(X.Local);
										Hit->Initial+=Weight*X.Weight*(G.Incoming[X.Node].At(P)|W.N);
									}
								}
							};
							if (L) Delta(*L,A,Coordinates(U,W.A),1.);
							else
							{
								// Use the same material point on a moving rigid shape.
								// The trial remains fully swept, even for a static face.
						const auto Rot=Recheck?Found.Pose.GetRotation():FQuat::Slerp(Begin.GetRotation(),End.GetRotation(),Alpha);
						const auto Local=Rot.UnrotateVector(W.A-(Recheck?Found.Pose.GetTranslation():Begin.GetTranslation()+Alpha*Move));
								const auto Left=Begin.GetRotation().RotateVector(Local);
								Hit->Advance=(Move+End.GetRotation().RotateVector(Local)-Left)|W.N;
								Hit->Initial=G.Incoming[PA.Node].At(Begin.GetTranslation()+Left)|W.N;
							}
							const auto Weights=Coordinates(V,W.B);
							Delta(R,B,Weights,-1.);
							Hit->Direction=W.N;
							const auto Id=R.Region->Faces[B].Vertices;
							Hit->OnSecond=R.Prev[Id.X]*Weights.X+R.Prev[Id.Y]*Weights.Y+R.Prev[Id.Z]*Weights.Z;
							Hit->Offset=W.Gap-.55*Tol;
							Hit->FaceA=A;
							Hit->FaceB=B;
						}
					}
					return;
				}
				if (W.Gap>Tol && W.Gap<Margin && (!Nearest || W.Gap<Nearest->Point.Gap))
				{
					auto& Sample=Nearest.Emplace();
					Sample.A=I; Sample.B=J; Sample.Point=W;
					if (L) L->Material(A,Coordinates(U,W.A),Sample.On[0]);
					R.Material(B,Coordinates(V,W.B),Sample.On[1]);
				}
				if (W.Gap>Tol && !SupportNeighbor) return;
				if (Potential && RoundFace && Tube && W.Gap>Tol && W.Gap<Stroke)
				{
					auto& C=Ahead.AddDefaulted_GetRef();
					C.A=I;C.B=J;C.Face={A,B};C.Point=W;
				}
				if (L && W.Gap<=Tol) Active.Add(FIntPoint(A,B));
				if (Stroke>0. && W.Gap<=Tol && Pad.AreaLimit()<=0.)
				{
					FTouch Cell;
					Cell.A=I;Cell.B=J;Cell.Face={A,B};Cell.Point=W;
					Cell.PatchWidth=.125*FMath::Sqrt(Edge2(V));
					const double Radius=RoundFace?Primitive->Radius*Begin.GetScale3D().GetAbs().GetMax():0.;
					if (L?SurfaceCell(A,B,U,V,Cell,true):IntegrateFace(Pad,V,Radius,Cell))
					{
						if (L)
						{
							Cell.PatchWidth=.125*FMath::Sqrt(FMath::Min(Edge2(U),Edge2(V)));
							Cell.Crossing=Segment;
							L->Material(A,Coordinates(U,Cell.Point.A),Cell.On[0]);
						}
						R.Material(B,Coordinates(V,Cell.Point.B),Cell.On[1]);
						Witnesses.Add(MoveTemp(Cell));
						return;
					}
				}
				auto Append=[&](const FTouchPoint& Point)
				{
					if (Point.Gap>Tol && Point.Gap>G.SupportBand) return;
					auto& Output=Point.Gap>Tol?Adjacent:Witnesses;
					for (const auto& Prior:Output)
						if ((Prior.Point.B-Point.B).SizeSquared()<=4.*Tol*Tol && (Point.N|Prior.Point.N)>.9999) return;
					auto& Contact=Output.AddDefaulted_GetRef();
					Contact.A=I; Contact.B=J; Contact.Point=Point;
					Contact.Face={A,B};
					Contact.Crossing=Segment;
					if (Contour && Segment>0. && Crossings.Num()==1 &&
						L->Outward.IsValidIndex(A) && R.Outward.IsValidIndex(B))
					{
						const auto N=Normal(U)*(L->Handedness*L->Outward[A]);
						const auto M=Normal(V)*(R.Handedness*R.Outward[B]);
						Contact.Edge=Segment*(N^M).GetSafeNormal(1.e-24);
					}
					Contact.PatchWidth=.125*FMath::Sqrt(L?FMath::Min(Edge2(U),Edge2(V)):Edge2(V));
					if (L) L->Material(A,Coordinates(U,Point.A),Contact.On[0]);
					R.Material(B,Coordinates(V,Point.B),Contact.On[1]);
				};
				if (!L && S.Sites[PA.Site].Mode==EBase::Fixed && S.Model.Links[PA.Node].Path.IsEmpty() &&
					G.FacesPoint(S,I,W.A,W.N))
				{
					// A material triangle which actually touches a plane can
					// roll from one vertex to the next. Keep touching vertices
					// separate from adjacent, separated endpoint candidates.
					Append(W);
					for (const auto& P:V)
					{
						const double D=(P-W.A)|W.N;
						const auto Q=P-W.N*D;
						if (G.FacesPoint(S,I,Q,W.N)) Append({Q,P,W.N,D});
					}
				}
				else if (PA.Plane)
				{
					for (const auto& P:V)
					{
						const double D=(P-W.A)|W.N;
						if (D<=Tol) Append({P-W.N*D,P,W.N,D});
					}
				}
				else if (!Crossings.IsEmpty()) for (const FVector& C:Crossings) Append({C,C,W.N,0.});
				else Append(W);
				return;
			}
			if (!Hit) return;
			PreviousN=W.N;
			// The extremal projected relative displacement bounds every
			// barycentric combination over this linearized vertex interval.
			auto Travel=[&](const FSkinPatch& P,int Face,FVector N)
			{
				double Most=-DBL_MAX;
				for (int K=0;K<3;++K)
				{
					const int Id=P.Region->Faces[Face].Vertices[K];
					Most=FMath::Max(Most,(P.Next[Id]-P.Prev[Id])|N);
				}
				return Most;
			};
			double Arm=PA.Radius;
			if (PA.Plane) for (auto X:V) Arm=FMath::Max(Arm,(X-Begin.GetTranslation()).Size()+Move.Size());
			const double Rate=(L?Travel(*L,A,W.N):(W.N|Move)+Arm*Spin)+Travel(R,B,-W.N);
			if (Rate<=1.e-16) return;
			Alpha+=W.Gap/Rate;
			if (Alpha>=Hit->Fraction) return;
		}
		if (Hit && Alpha<Hit->Fraction) *Hit={Alpha,I,J,true};
	};
	while (!Stack.IsEmpty())
	{
		if ((++Visited&255)==0 && Input::FNativePhase::Cancelled()) return;
		const auto IJ=Stack.Pop(EAllowShrinking::No);
		const auto* X=L?&L->Bound(IJ.X):nullptr;
		const auto& Y=R.Bound(IJ.Y);
		// The swept hulls can overlap just because both parts translated.
		// Test a common separating axis at equal times. Linear interpolation
		// of endpoint boxes encloses every interpolated material vertex.
		if (X)
		{
			const FVector Forward=Y.Finish.Min-X->Finish.Max;
			const FVector Backward=X->Finish.Min-Y.Finish.Max;
			const FVector LowerA=Hit?Forward.ComponentMin(Y.Begin.Min-X->Begin.Max):Forward;
			const FVector LowerB=Hit?Backward.ComponentMin(X->Begin.Min-Y.Begin.Max):Backward;
			const FVector Gap=LowerA.ComponentMax(LowerB).ComponentMax(FVector::ZeroVector);
			if (Gap.SizeSquared()>FMath::Square(Band+Curvature))
			{
				// All positive component gaps hold simultaneously at the
				// end of this trial, including for different closest corners.
				if (Front) Front->Retain(IJ,Hit?Forward.ComponentMax(Backward).ComponentMax(FVector::ZeroVector).Size():Gap.Size());
				continue;
			}
		}
		else if (Tube)
		{
			const FVector Direction=ToTube.Axis(ToTube.V.IsZero()?Y.Finish.GetClosestPointTo(ToTube.P):Y.Finish.GetCenter());
			const double Right=ToTube.Bound(Y.Finish,Direction);
			if (Right>Range && (!Hit || FMath::Min(Right,FromTube.Bound(Y.Begin,Direction))>Range+Arc))
			{
				++ConvexClear;
				Front->Retain(IJ,Right);
				continue;
			}
		}
		else if (!PA.Plane)
		{
			const auto& Box=G.SupportBounds[I];
			const double Expand=Margin+(Hit?G.Path.Sag[J]:0.);
			if (!(Expand>0.?Box.ExpandBy(Expand):Box).Intersect(Y.Begin+Y.Finish)) continue;
		}
		if (PA.Plane && !Curved && Spin<1.e-12)
		{
			const auto& Plane=S.Model.Bodies[PA.Body].Shapes[PA.Id].Pose;
			const FVector N=Begin.GetRotation().RotateVector(Plane.GetRotation().GetAxisZ()/Begin.GetScale3D()).GetSafeNormal(1.e-30);
			const FVector P=Begin.TransformPosition(Plane.GetTranslation());
			const auto Clear=[&](const FBox& Box,FVector Origin){return ((Box.GetCenter()-Origin)|N)>(Box.GetExtent()|N.GetAbs())+Band+Curvature;};
			if (Clear(Y.Begin,P) && Clear(Y.Finish,P+Move)) continue;
		}
		if (X && X->Face<0 && (Y.Face>=0 || X->Finish.GetSize().SizeSquared()>=Y.Finish.GetSize().SizeSquared()))
		{
			Stack.Emplace(X->Left,IJ.Y);
			Stack.Emplace(X->Right,IJ.Y);
		}
		else if (Y.Face<0)
		{
			Stack.Emplace(IJ.X,Y.Left);
			Stack.Emplace(IJ.X,Y.Right);
		}
		else
		{
			const int A=X?X->Face:INDEX_NONE;
			if (!Candidate(A,Y.Face))
			{
				if (Front && !Neighbor) Front->Retain(IJ,Lower);
			}
			else if (Front) Leaves.Add(IJ);
			else FacePair(A,Y.Face);
		}
	}
	// A spatial cut expires according to the conservative bound in use.
	// It is not part of the contact identity. Use material order before
	// selecting a witness at a shared edge or resolving a TOI tie, not
	// just after a slightly different witness has already been retained.
	if (Front)
	{
		Leaves.Sort([L](FIntPoint A,FIntPoint B)
		{
			if (!L) return A.Y>B.Y; // original right-first DFS order
			return A.X==B.X ? A.Y<B.Y : A.X<B.X;
		});
		for (int K=0;K<Leaves.Num();++K)
		{
			if (!(K&127) && Input::FNativePhase::Cancelled()) return;
			const auto IJ=Leaves[K];
			FacePair(L?L->BVH[IJ.X].Face:INDEX_NONE,R.BVH[IJ.Y].Face);
			if (!Neighbor) Front->Retain(IJ,Lower);
		}
	}
	if (!Hit && !Ahead.IsEmpty())
	{
		// Predict a connected pressure front, including the fan incident
		// on a loaded vertex. The old single-edge halo missed a fan closing
		// at a vertex and split the entire mechanical island for each cell.
		// A narrow buffer covers drift from the incoming tangent due
		// to drive and pressure. Only the actual solved compression
		// activates pressure. Backing and re-entry still use the CCD.
		TSet<int> Loaded;
		auto Mark=[&](int Face)
		{
			const auto F=R.Region->Faces[Face].Vertices;
			for (int K=0;K<3;++K) Loaded.Add(F[K]);
		};
		for (const auto& C:Witnesses) if (C.CoveredArea>0. && C.Face.Y>=0 && C.Point.Gap<=0.) Mark(C.Face.Y);
		// Sort by predicted entry, so a front may advance farther than a
		// single ring without crossing a cell predicted to stay open.
		struct FEntryTime { double Fraction; int Index; bool Entering; };
		TArray<FEntryTime,TInlineAllocator<16>> FrontTimes;
		struct FArrival { double Seconds; int Face; };
		TArray<FArrival,TInlineAllocator<8>> Unclaimed;
		for (int NextCell=0;NextCell<Ahead.Num();++NextCell)
		{
			const auto& C=Ahead[NextCell];
			const int B=C.Face.Y;
			const auto F=R.Region->Faces[B].Vertices;
			const auto& W=C.Point;
			FVector V[3];
			R.Triangle(B,0.,V);
			const auto Bar=Coordinates(V,W.B);
			const auto Speed=G.Incoming[PA.Node].At(W.A);
			double Closing=Speed|W.N;
			for (int K=0;K<3;++K) for (const auto& X:R.Skin[F[K]])
				Closing-=Bar[K]*X.Weight*(G.Incoming[X.Node].At(G.MaterialStart[X.Node].TransformPosition(X.Local))|W.N);
			const double Travel=Closing*S.Step.Interval;
			// A disconnected elastic column has a continuous onset. If
			// it reaches only the shallow entry band, integrate the
			// loaded tail and check the real crossing in InsideChart.
			// Keep the event for a missing pressure row or fast backing.
			const bool Entering=Travel>W.Gap && Travel-W.Gap<=FMath::Min(FRow::SupportDrift,.04*Stroke);
			if (Travel>W.Gap && Closing>S.DiscoverySpeed)
				Unclaimed.Add({(W.Gap-.5*Tol)/Closing,B});
			if (Loaded.IsEmpty() && !Entering) continue;
			const double Buffer=FMath::Min(.10*Stroke,2.*FRow::SupportDrift+.5*FMath::Abs(Travel));
			const double Reach=Travel+Buffer;
			if (!(Reach>W.Gap)) continue;
			FTouch Cell=C;
			// Linearize the clipped area at the predicted depth. The
			// pressure equation continues to use the actual positive gap.
			Cell.Point.Gap=-FMath::Clamp(Travel-W.Gap,FMath::Min(Stroke,FRow::RefitDistance),Stroke);
			if (!IntegrateFace(Pad,V,FromTube.Radius,Cell)) continue;
			Cell.Point.Gap=W.Gap;
			Cell.Stored=0.;
			Cell.PatchWidth=.125*FMath::Sqrt(Edge2(V));
			R.Material(B,Coordinates(V,Cell.Point.B),Cell.On[1]);
			FrontTimes.Add({W.Gap/Reach,NextCell,Entering});
			Ahead[NextCell]=MoveTemp(Cell);
		}
		FrontTimes.Sort([](const FEntryTime& A,const FEntryTime& B)
		{
			return A.Fraction!=B.Fraction ? A.Fraction<B.Fraction : A.Index<B.Index;
		});
		for (const auto& Visit:FrontTimes)
		{
			const auto& C=Ahead[Visit.Index];
			const int B=C.Face.Y;
			const auto F=R.Region->Faces[B].Vertices;
			if (!Visit.Entering && !Loaded.Contains(F[0]) && !Loaded.Contains(F[1]) && !Loaded.Contains(F[2])) continue;
			Mark(B);
			Expansion.Add(B,C.Point.N);
		}
		for (const auto& Event:Unclaimed)
			if (!Expansion.Contains(Event.Face)) Arrival=FMath::Min(Arrival,Event.Seconds);
		for (auto& C:Ahead) if (Expansion.Contains(C.Face.Y))
		{
			++Emerging;
			Witnesses.Add(MoveTemp(C));
		}
	}
	JobSeconds+=FPlatformTime::Seconds()-JobStart;
	// A reused cut may reach contacts in a different order. Make row order
	// independent of the previous trial and its separation history.
	if (!Hit && L && Front && Adjacent.Num()>1)
		Adjacent.Sort([](const FTouch& A,const FTouch& B){
			return A.Face.X==B.Face.X ? A.Face.Y<B.Face.Y : A.Face.X<B.Face.X;
		});
	if (!Hit && L && Front && Witnesses.Num()>1)
		Witnesses.Sort([](const FTouch& A,const FTouch& B){
			return A.On[0].Triangle==B.On[0].Triangle ? A.On[1].Triangle<B.On[1].Triangle : A.On[0].Triangle<B.On[0].Triangle;
		});
}
}
