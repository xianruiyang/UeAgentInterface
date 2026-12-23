#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Core/Contract/UeAgentDiagnostic.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Engine/SkeletalMesh.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/ExternalMorphSet.h"
#include "BoneContainer.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
namespace UE::UAI::BoneAuthoring::Collision
{
bool FMeshLOD::CheckComponent(const USkeletalMeshComponent &C, int Lod, FString &Why)
{
	const auto *Mesh = C.GetSkeletalMeshAsset();
	const auto *Render = Mesh ? Mesh->GetResourceForRendering() : nullptr;
	if (!Render || !Render->LODRenderData.IsValidIndex(Lod))
	{
		Why = TEXT("Observed mesh or selected render LOD is unavailable.");
		return false;
	}
	if (C.GetMeshDeformerInstanceForLOD(Lod))
	{
		Why = TEXT("Post-skin mesh-deformer vertices are unavailable for this LOD.");
		return false;
	}
	for (const auto &Active : C.ActiveMorphTargets)
		if (C.MorphTargetWeights.IsValidIndex(Active.Value) && C.MorphTargetWeights[Active.Value] != 0.f)
		{
			Why = TEXT("Active morph target vertex displacement is outside the linear-skin observation.");
			return false;
		}
	if (C.GetExternalMorphSetsArray().IsValidIndex(Lod) && C.GetExternalMorphWeights(Lod).HasActiveMorphs())
	{
		Why = TEXT("Active external morph target displacement is unavailable.");
		return false;
	}
	if (Render->LODRenderData[Lod].HasClothData() && !C.bDisableClothSimulation &&
	    !C.GetCurrentClothingData_GameThread().IsEmpty())
	{
		Why = TEXT("Simulated cloth vertices need a deformed surface observation.");
		return false;
	}
	return true;
}
int8 FMeshLOD::Orientation(FIntVector V, const FVector& Smooth) const
{
	const FVector A(Reference[V.X]),B(Reference[V.Y]),C(Reference[V.Z]);
	const double Projection=(B-A).Cross(C-A).Dot(Smooth);
	return Projection<0. ? -1 : Projection>0. ? 1 : 0;
}
TSharedPtr<const FMeshLOD> FMeshLOD::ReadDefault(USkeletalMesh& Mesh, int Lod, FString& Why)
{
	if (!IsInGameThread())
	{
		Why = TEXT("A reference skin needs the editor game thread.");
		return {};
	}
	auto* Probe = NewObject<USkeletalMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient);
	Probe->SetSkeletalMesh(&Mesh);
	auto Result = ReadObserved(*Probe, Lod, Why);
	Probe->SetSkeletalMesh(nullptr);
	return Result;
}
TSharedPtr<const FMeshLOD> FMeshLOD::ReadObserved(const USkeletalMeshComponent &C, int Lod, FString &Why,const USkeletalMeshComponent* BindSettings)
{
	if (!CheckComponent(C, Lod, Why))
		return {};
	auto *W = C.GetSkinWeightBuffer(Lod);
	if (!W)
	{
		Why = TEXT("Observed component skin-weight buffer is unavailable.");
		return {};
	}
    auto& Mesh=*C.GetSkeletalMeshAsset();
    auto R=MakeShared<FMeshLOD>();
	Contract::FDiagnostic Error;
    if (!AnimationSurface::ReadSurfaceLOD(Mesh,Lod,R->Reference,R->Faces,R->Skin,R->Topology,Error,W))
	{
		Why = Error.PublicMessage;
		return nullptr;
	}
	const auto& Buffer=Mesh.GetResourceForRendering()->LODRenderData[Lod].StaticVertexBuffers.StaticMeshVertexBuffer;
	if (Buffer.GetNumVertices()==uint32(R->Reference.Num()) && Buffer.GetTangentData() && Buffer.GetAllowCPUAccess())
	{
		R->Outward.Reserve(R->Faces.Num());
		for (auto& F:R->Faces)
		{
			const auto V=F.Vertices;
			const FVector Smooth=FVector(Buffer.VertexTangentZ(V.X))+FVector(Buffer.VertexTangentZ(V.Y))+FVector(Buffer.VertexTangentZ(V.Z));
			R->Outward.Add(R->Orientation(V,Smooth));
		}
	}
	R->Asset = Mesh.GetPathName();
    R->Lod=Lod;
	R->RenderVersion = Mesh.GetResourceForRendering()->DerivedDataKey;
	const auto &Ref = Mesh.GetRefSkeleton();
    const auto& Override=(BindSettings?BindSettings:&C)->GetRefPoseOverride();
    R->InverseBind=Override?Override->RefBasesInvMatrix:Mesh.GetRefBasesInvMatrix();
    const auto& Local=Override?Override->RefBonePoses:Ref.GetRefBonePose();
    TArray<FTransform> World;
    World.Reserve(R->InverseBind.Num());
	for (int I = 0; I < R->InverseBind.Num(); ++I)
	{
        const int Parent=Ref.GetParentIndex(I);
        R->Parents.Add(Parent);
        World.Add(Parent==INDEX_NONE?Local[I]:Local[I]*World[Parent]);
        R->Origins.Add(World.Last().GetLocation());
		R->Names.Add(Ref.GetBoneName(I));
	}
	return R;
}
FRegionRef FMeshLOD::Select(FSurfaceId Id, TConstArrayView<int> Indices,
                            TSharedPtr<const AnimationSurface::FReferenceFolds> ReferenceFolds) const
{
	if (Indices.IsEmpty())
		return {};
	auto R = MakeShared<FRegion>();
	R->ReferenceFolds=MoveTemp(ReferenceFolds);
	R->Id = MoveTemp(Id);
	R->Id.Asset = Asset;
	R->Id.Lod = Lod;
	TMap<int, int> Local;
	for (int FI : Indices)
	{
		if (!Faces.IsValidIndex(FI))
			return {};
		auto F = Faces[FI];
		for (int K = 0; K < 3; ++K)
		{
			const int Src = F.Vertices[K];
			int *Found = Local.Find(Src);
			if (!Found)
			{
				const int J = R->Vertices.AddDefaulted();
				Found = &Local.Add(Src, J);
				auto &V = R->Vertices[J];
				V.Reference = FVector(Reference[Src]);
				V.Id = Src;
				V.SkinSum = Skin[Src].Sum;
				V.Weld = Topology[Src];
				for (const auto &W : Skin[Src].Influences)
				{
					const FAnchor& A = V.Anchors.Add_GetRef(Anchor(Src, W));
					R->VerticesByBone.FindOrAdd(A.Bone).Add(J);
					auto &Radius = R->RadiusByBone.FindOrAdd(A.Bone);
					Radius = FMath::Max(Radius, A.Local.Size());
				}
			}
			F.Vertices[K] = *Found;
		}
		R->Faces.Add(F);
	}
	TArray<FVector3f> RestPositions;
	RestPositions.Reserve(R->Vertices.Num());
	for (const auto& Vertex:R->Vertices) RestPositions.Add(FVector3f(Vertex.Reference));
	R->SpatialOrder=AnimationSurface::SpatialFaceOrder(R->Faces,RestPositions);
	return R;
}
bool FMeshLOD::Hand(const FCompiledSkeletonDefinition &Tree, const FGeometryConstraint &Rule, const FString &Instance,
                    int PreviewLod, TArray<FRegionRef> &Out, FString &Why) const
{
	if (Rule.Kind != EGeometryRule::HandIntersection || Rule.Lod != Lod || Rule.Bones.Num() < 3)
	{
		Why = TEXT("The declared hand rule, bound mesh or selected LOD is unavailable.");
		return false;
	}
	TArray<int> Root;
	TArray<FVector> Axes;
	TArray<double> Length;
	for (int Id : Rule.Bones)
	{
		const int B = Tree.Bones.IsValidIndex(Id) ? Names.IndexOfByKey(Tree.Bones[Id].Frame.Name) : INDEX_NONE;
		if (B == INDEX_NONE)
		{
			Why = TEXT("The bound mesh does not contain a declared hand region.");
			return false;
		}
		Root.Add(B);
		const int Child = Parents.IndexOfByKey(B);
		const FVector Axis = Child != INDEX_NONE ? Origins[Child] - Origins[B] : FVector::ZeroVector;
		if (Root.Num() > 1 && Axis.IsNearlyZero())
		{
			Why = TEXT("Missing the reference finger segment for its root exclusion.");
			return false;
		}
		Axes.Add(Axis.GetSafeNormal());
		Length.Add(Axis.Size());
	}
	TArray<int> Chain;
	Chain.Init(INDEX_NONE, Names.Num());
	TBitArray<> InHand(false, Names.Num());
	for (int B = 0; B < Names.Num(); ++B)
	{
		const int Which = Root.IndexOfByKey(B);
		InHand[B] = B == Root[0] || (Parents[B] != INDEX_NONE && InHand[Parents[B]]);
		Chain[B] = Which > 0 ? Which : (Parents[B] != INDEX_NONE ? Chain[Parents[B]] : INDEX_NONE);
	}
	TArray<TArray<int>> Selected;
	Selected.SetNum(Root.Num());
	TArray<double> Fractions;
	Fractions.SetNumZeroed(Root.Num());
	for (int I = 0; I < Faces.Num(); ++I)
	{
		const auto &F = Faces[I];
		bool Included = true;
		FVector Center = FVector::ZeroVector;
		for (auto &X : Fractions)
			X = 0.;
		for (int K = 0; K < 3 && Included; ++K)
		{
			const int J = F.Vertices[K];
			double Hand = 0.;
			for (const auto &W : Skin[J].Influences)
			{
				const double Weight = double(W.Weight) / Skin[J].Sum;
				if (InHand[W.Bone])
					Hand += Weight;
				if (Chain[W.Bone] != INDEX_NONE)
					Fractions[Chain[W.Bone]] += Weight / 3.;
			}
			Included = Hand >= Rule.HandMin;
			Center += FVector(Reference[J]) / 3.;
		}
		if (!Included)
			continue;
		int Digit = 1;
		double Total = 0.;
		for (int J = 1; J < Root.Num(); ++J)
		{
			Total += Fractions[J];
			if (Fractions[J] > Fractions[Digit])
				Digit = J;
		}
		if (Fractions[Digit] >= Rule.DigitMin)
		{
			const double Fraction = (Center - Origins[Root[Digit]]).Dot(Axes[Digit]) / Length[Digit];
			if (Fraction >= (Digit == Root.Num() - 1 ? Rule.ThumbExclusion : Rule.FingerExclusion))
				Selected[Digit].Add(I);
		}
		else if (Total <= Rule.PalmMax)
			Selected[0].Add(I);
	}
	for (int J = 0; J < Root.Num(); ++J)
	{
		FSurfaceId Id;
		Id.Instance = Instance;
		Id.Region = Names[Root[J]];
		Id.PreviewLod = PreviewLod;
		auto R = Select(Id, Selected[J]);
		if (!R)
		{
			Why = FString::Printf(TEXT("No LOD %d triangles in region %s."), Lod, *Id.Region.ToString());
			return false;
		}
		Out.Add(MoveTemp(R));
	}
	return true;
}
FRegionPose::FSkinLayout::FSkinLayout(const FRegion& Bound)
{
	TMap<FName,int32> ByName;
	for (const auto& Entry : Bound.VerticesByBone)
		ByName.Add(Entry.Key,Names.Add(Entry.Key));
	for (int V=0; V<Bound.Vertices.Num(); ++V)
	{
		if (!(V&255) && Input::FNativePhase::Cancelled()) return;
		const auto& Anchors=Bound.Vertices[V].Anchors;
		if (Anchors.IsEmpty() || int64(Slots.Num())+Anchors.Num()>MAX_int32/int64(sizeof(int32))) return;
		for (const auto& Link : Anchors)
		{
			const int32* Found=ByName.Find(Link.Bone);
			if (!Found) return;
			Slots.Add(*Found);
		}
	}
	Source=&Bound;
}
bool FRegionPose::Skin(FRegionRef Surface, const FTransform &World,
                       TFunctionRef<bool(FName, FTransform &)> ComponentBone, FString &Why,const FSkinLayout* Layout)
{
	if (!Surface || Surface->Kind != ESurface::Skin || World.ContainsNaN())
	{
		Why = TEXT("No finite skin surface frame.");
		return false;
	}
	if (Input::FNativePhase::Cancelled()) return false;
	const bool Reset = Region != Surface || Revision == 0;
	const bool All = Reset || !World.Equals(Component, 0.);
	TMap<FName, FTransform> Changed;
	for (const auto &Entry : Surface->VerticesByBone)
	{
		FTransform T;
		if (!ComponentBone(Entry.Key, T) || T.ContainsNaN())
		{
			Why = TEXT("Missing current skin influence ") + Entry.Key.ToString();
			return false;
		}
		const auto *Was = Bones.Find(Entry.Key);
		if (Reset || !Was || !Was->Equals(T, 0.))
			Changed.Add(Entry.Key, T);
	}
	UpdatedVertices = 0;
	if (!All && Changed.IsEmpty())
		return true;
	if (Reset)
	{
		Bones.Reset();
		Points.SetNum(Surface->Vertices.Num());
	}
	// Until all points and their bounds are rebuilt the pose cannot be reused.
	Revision = 0;
	Region = Surface;
	Component = World;
	if (Layout && Layout->Source==Surface.Get() && (All || Changed.Num()==Surface->VerticesByBone.Num()))
	{
		// Every vertex is dirty. Resolve each bone once, after gathering
		// all transforms in the normal validation order. SkinPoint still
		// visits every anchor and adds it in the source weight order.
		for (const auto& Entry : Changed) Bones.Add(Entry.Key,Entry.Value);
		TArray<const FTransform*,TInlineAllocator<32>> Palette;
		for (const FName Name : Layout->Names) Palette.Add(&Bones.FindChecked(Name));
		int32 Index=0;
		Bounds.Init();
		for (int V=0; V<Points.Num(); ++V)
		{
			if (!(V&255) && Input::FNativePhase::Cancelled()) return false;
			Points[V]=SkinPoint(Region->Vertices[V],Component,[&](FName)->const FTransform& {
				return *Palette[Layout->Slots[Index++]];
			});
			Bounds+=Points[V];
		}
		UpdatedVertices=Points.Num();
		Revision=NextRevision();
		return true;
	}
	TBitArray<> Dirty(All, Points.Num());
	int32 Work = 0;
	for (const auto &Entry : Changed)
	{
		Bones.Add(Entry.Key, Entry.Value);
		if (!All)
			for (int J : Region->VerticesByBone.FindChecked(Entry.Key))
			{
				if ((++Work & 255) == 0 && Input::FNativePhase::Cancelled()) return false;
				Dirty[J] = true;
			}
	}
	for (TConstSetBitIterator<> It(Dirty); It; ++It)
	{
		if ((++Work & 255) == 0 && Input::FNativePhase::Cancelled()) return false;
		const int V = It.GetIndex();
		Points[V]=SkinPoint(Region->Vertices[V],Component,[&](FName N)->const FTransform& { return Bones.FindChecked(N); });
		++UpdatedVertices;
	}
	Bounds.Init();
	for (const auto &P : Points)
	{
		if ((++Work & 255) == 0 && Input::FNativePhase::Cancelled()) return false;
		Bounds += P;
	}
	Revision = NextRevision();
	return true;
}
bool FRegionPose::Frozen(FRegionRef Surface, const Input::FFrozenBinding &Binding, const Input::FFrozenPose &Pose,
                         FString &Why)
{
	if (!Surface ||
	    FSoftObjectPath(Surface->Id.Asset).GetLongPackageName() != FSoftObjectPath(Binding.Mesh).GetLongPackageName())
	{
		Why = TEXT("The frozen binding and requested skin have different mesh identities.");
		return false;
	}
	return Skin(
	    Surface, Pose.ComponentWorld,
	    [&](FName Name, FTransform &T) {
		    const int *B = Binding.Skeleton.IndexByName.Find(Name);
		    if (!B || !Pose.NativeComponent.IsValidIndex(*B))
			    return false;
		    T = Pose.NativeComponent[*B];
		    return true;
	    },
	    Why);
}
bool FRegionPose::Candidate(FRegionRef Surface, const FCompiledSkeletonDefinition &Tree, FRuleCandidate &Q,
                            const FTransform &World, AssetEdit::FIssue &Issue, FString &Why)
{
	return Skin(
	    Surface, World,
	    [&](FName Name, FTransform &T) {
		    const int *I = Tree.IndexByName.Find(Name);
		    return I && Q.ReadComponentTransform(*I, T, Issue);
	    },
	    Why);
}
} // namespace UE::UAI::BoneAuthoring::Collision
