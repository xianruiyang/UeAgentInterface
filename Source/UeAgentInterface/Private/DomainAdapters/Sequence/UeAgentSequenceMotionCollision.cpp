#include "DomainAdapters/Sequence/UeAgentSequenceMotionCollision.h"
#include "Core/Contract/UeAgentDiagnostic.h"
#include "Domains/Animation/Analysis/UeAgentAnimatedSurfaceGeometry.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "EngineUtils.h"
#include "GameFramework/Actor.h"
#include "StaticMeshResources.h"
#include "Rendering/SkeletalMeshRenderData.h"

namespace UE::UAI::DomainAdapters::Sequence::Animation
{
using AnimationSurface::FFace;
using AnimationSurface::FVertexSkin;
using AnimationSurface::FSurface;
static double BoxGap(const FBox& A,const FBox& B)
{
	const FVector D=(A.Min-B.Max).ComponentMax(B.Min-A.Max).ComponentMax(FVector::ZeroVector);
	return D.Size();
}
FSeparationResult SeparateFollower(const FVector& Input,const FVector& Lower,const FVector& Upper,
	bool bRotation,const FSurfaceResidual& Before,const TOptional<FVector>& SurfaceCandidate,TFunctionRef<bool(const FVector&,FSurfaceResidual&,bool&)> Observe)
{
	FSeparationResult Best{Input,Before};
	const double Scale=bRotation ? 1. : .25;
	auto Test=[&](const FVector& Candidate)
	{
		if(Candidate==Best.Input) return;
		FSurfaceResidual R;bool Allowed=false;++Best.Trials;
		if(!Observe(Candidate,R,Allowed)) {Best.bObserved=false;Best.Residual.Unknown=R.Unknown;return;}
		if(Allowed && (R.Score+1.e-5<Best.Residual.Score ||
			(FMath::IsNearlyEqual(R.Score,Best.Residual.Score,1.e-5) && FVector::DistSquared(Candidate,Input)<FVector::DistSquared(Best.Input,Input))))
		{
			Best.Input=Candidate;Best.Residual=R;
		}
	};
	bool bSkippedAlternatives=false;
	auto Search=[&](bool ContinueMeasuredDirection)
	{
		FVector Direction=FVector::ZeroVector;
		for(double Step:{1.,3.,8.,18.,36.})
		{
			const FVector Base=Best.Input;
			if(ContinueMeasuredDirection && !Direction.IsZero())
			{
				Test((Base+Direction*(Step*Scale)).ComponentMax(Lower).ComponentMin(Upper));
				bSkippedAlternatives|=Best.Input!=Base;
			}
			if(!Best.bObserved || Best.Residual.Crossings==0) return;
			if(Best.Input==Base)
			{
				for(int32 Axis=0;Axis<3;++Axis) for(double Sign:{-1.,1.})
				{
					FVector Candidate=Base;
					Candidate[Axis]=FMath::Clamp(Base[Axis]+Sign*Step*Scale,Lower[Axis],Upper[Axis]);
					if(Candidate!=Base) Test(Candidate);
					if(!Best.bObserved || Best.Residual.Crossings==0) return;
				}
			}
			Direction=(Best.Input-Base).GetSafeNormal();
		}
	};
	if(SurfaceCandidate.IsSet()) Test(SurfaceCandidate.GetValue());
	if(!Best.bObserved) return Best;
	const bool bStartedFromSurface=Best.Input!=Input;
	if(Best.Residual.Crossings) Search(true);
	if(!Best.bObserved) return Best;
	if(Best.Residual.Crossings && (bSkippedAlternatives || bStartedFromSurface))
	{
		const auto First=Best;
		Best.Input=Input;Best.Residual=Before;
		Search(false);
		if(!Best.bObserved) return Best;
		if(First.Residual.Score<Best.Residual.Score) {Best.Input=First.Input;Best.Residual=First.Residual;}
	}
	// Approach the first separating pose from the authored input. Keep the last
	// independently evaluated clear pose if the crossing is non-monotonic.
	if(Best.Residual.Crossings==0)
	{
		FVector Near=Input;
		for(int32 I=0;I<4;++I)
		{
			const FVector Candidate=(Best.Input+Near)*.5;
			FSurfaceResidual R;bool Allowed=false;++Best.Trials;
			if(!Observe(Candidate,R,Allowed)) {Best.bObserved=false;Best.Residual.Unknown=R.Unknown;return Best;}
			if(Allowed && R.Crossings==0) {Best.Input=Candidate;Best.Residual=R;}
			else Near=Candidate;
		}
	}
	return Best;
}
struct FCollisionRegion
{
	int32 Bone=INDEX_NONE;
	TArray<int32> Faces;
	TMap<int32,FBox> InfluenceBounds;
	mutable uint32 BoundsRevision=0;
	mutable FBox PosedBox{ForceInit};
	TWeakObjectPtr<UStaticMeshComponent> Prop;
	FBox LocalBounds{ForceInit};
};
struct FCollisionReference
{
	TWeakObjectPtr<USkeletalMesh> Asset;
	const FSkeletalMeshRenderData* Render=nullptr;
	FString RenderKey;
	TArray<FVector3f> Reference;
	TArray<FFace> Faces;
	TArray<FVertexSkin> Skin;
	TArray<int32> Topology;
	TArray<FCollisionRegion> Regions;
};
struct FSequenceCollisionGeometry::FImpl
{
	using FRegion=FCollisionRegion;
	struct FPair
	{
		TUniquePtr<FSurface> Geometry;
		TArray<int32> Vertices;
		TMap<FIntPoint,double> RestOverlap;
		uint32 LastA=0,LastB=0;
		FTransform PropWorld;
		TArray<FVector3f> Positions;
		TArray<AnimationSurface::FTriangleWitness> Witnesses;
	};
	USkeletalMeshComponent* Mesh=nullptr;
	USkeletalMesh* Asset=nullptr;
	TSharedPtr<const FCollisionReference> Body;
	TArray<FRegion> Regions;
	TMap<FIntPoint,FPair> Pairs;
	struct FInfluence
	{
		TBitArray<> Driven;
		TBitArray<> Rigid;
	};
	TMap<int32,FInfluence> Influences;
	TArray<TWeakObjectPtr<UStaticMeshComponent>> Props;
	TSet<TWeakObjectPtr<UStaticMeshComponent>> Indexed;
	struct FCachedVertex {uint32 Revision=0;FVector Point=FVector::ZeroVector;};
	TMap<int32,FCachedVertex> VertexCache;
	TArray<FTransform> Bones;
	TArray<uint32> BoneRevisions;
	uint32 PoseRevision=0;
	FCollisionCosts Costs;
	int32 BodyRegions=0;

	bool Pose()
	{
		if(!Mesh->IsRegistered() || Mesh->LeaderPoseComponent.IsValid()) return false;
		Mesh->RefreshBoneTransforms();Mesh->UpdateComponentToWorld();
		const auto& Local=Mesh->GetComponentSpaceTransforms();
		if(Local.Num()<Asset->GetRefBasesInvMatrix().Num()) return false;
		++PoseRevision;
		if(Bones.Num()!=Local.Num()) {Bones.SetNum(Local.Num());BoneRevisions.Init(0,Local.Num());}
		for(int32 I=0;I<Local.Num();++I)
		{
			const FTransform New=Local[I]*Mesh->GetComponentTransform();
			if(!BoneRevisions[I] || !Bones[I].Equals(New,0.)) {Bones[I]=New;BoneRevisions[I]=PoseRevision;}
		}
		return true;
	}
	FVector Vertex(int32 I)
	{
		auto& Cached=VertexCache.FindOrAdd(I);
		uint32 Revision=0;
		const auto& VertexSkin=Body->Skin[I];
		for(const auto& W:VertexSkin.Influences) Revision=FMath::Max(Revision,BoneRevisions[W.Bone]);
		if(Cached.Revision==Revision) return Cached.Point;
		FVector P=FVector::ZeroVector;
		for(const auto& W:VertexSkin.Influences)
		{
			const FVector3f Local(Asset->GetRefBasesInvMatrix()[W.Bone].TransformPosition(Body->Reference[I]));
			P+=Bones[W.Bone].TransformPosition(FVector(Local))*(double(W.Weight)/VertexSkin.Sum);
		}
		Cached.Revision=Revision;Cached.Point=P;++Costs.NewVertices;return P;
	}
	FBox Box(const FRegion& R) const
	{
		if (auto* C=R.Prop.Get()) return R.LocalBounds.TransformBy(C->GetComponentTransform());
		uint32 Revision=0;
		for(const auto& V:R.InfluenceBounds) Revision=FMath::Max(Revision,BoneRevisions[V.Key]);
		if(R.BoundsRevision==Revision) return R.PosedBox;
		FBox B(ForceInit);
		for(const auto& V:R.InfluenceBounds) B+=V.Value.TransformBy(Bones[V.Key]);
		R.BoundsRevision=Revision;R.PosedBox=B;return B;
	}
	const FInfluence& Influence(int32 Bone)
	{
		if(const auto* Known=Influences.Find(Bone)) return *Known;
		auto& Result=Influences.Add(Bone);
		Result.Driven.Init(false,BodyRegions);
		Result.Rigid.Init(true,BodyRegions);
		const auto& Skeleton=Asset->GetRefSkeleton();
		for(int32 I=0;I<BodyRegions;++I)
			for(const auto& V:Regions[I].InfluenceBounds)
			{
				if(V.Key==Bone || Skeleton.BoneIsChildOf(V.Key,Bone)) Result.Driven[I]=true;
				else Result.Rigid[I]=false;
			}
		return Result;
	}
	bool IndexProp(UStaticMeshComponent& C)
	{
		if (C.IsA<UInstancedStaticMeshComponent>()) return false;
		const UStaticMesh* Static=C.GetStaticMesh().Get();
		const FStaticMeshRenderData* Render=Static ? Static->GetRenderData() : nullptr;
		if (!Render || Render->LODResources.IsEmpty()) return false;
		const FStaticMeshLODResources& L=Render->LODResources[0];
		const FPositionVertexBuffer& V=L.VertexBuffers.PositionVertexBuffer;
		if (!V.GetVertexData() || L.IndexBuffer.GetIndexDataSize()==0) return false;
		const FIndexArrayView Indices=L.IndexBuffer.GetArrayView();
		// A world floor can have many distant triangles. Index its immutable local patches once.
		TMap<FIntVector,int32> Cells;
		for(int32 T=0;T+2<Indices.Num();T+=3)
		{
			FBox Bounds(ForceInit);
			for(int32 K=0;K<3;++K) Bounds+=FVector(V.VertexPosition(Indices[T+K]));
			const FVector Center=Bounds.GetCenter()/40.;
			FIntVector Cell=FIntVector::ZeroValue;
			if(Indices.Num()>768) Cell=FIntVector(FMath::FloorToInt(Center.X),FMath::FloorToInt(Center.Y),FMath::FloorToInt(Center.Z));
			int32* Found=Cells.Find(Cell);
			if(!Found) {const int32 New=Regions.AddDefaulted();Regions[New].Prop=&C;Found=&Cells.Add(Cell,New);}
			auto& R=Regions[*Found];R.LocalBounds+=Bounds;R.Faces.Add(T/3);
		}
		Indexed.Add(&C);return true;
	}
	FPair& Pair(int32 A,int32 B)
	{
		const FIntPoint Identity(A,B);
		if(auto* P=Pairs.Find(Identity)) return *P;
		const double Start=FPlatformTime::Seconds();
		auto& Result=Pairs.Add(Identity);
		TArray<FVector3f> Ref;
		TArray<FFace> LocalFaces;TArray<int32> Top;TMap<int32,int32> Remap;
		for(int32 Side=0;Side<2;++Side)
		{
			const auto& R=Regions[Side==0 ? A : B];auto* C=R.Prop.Get();
			const FStaticMeshLODResources* Static=C ? &C->GetStaticMesh()->GetRenderData()->LODResources[0] : nullptr;
			for(int32 Index:R.Faces)
			{
				FFace F;
				if(Static)
				{
					F={FIntVector(0),Side,Index,0};
					for(int32 K=0;K<3;++K) F.Vertices[K]=-1-int32(Static->IndexBuffer.GetIndex(3*Index+K));
				}
				else {F=Body->Faces[Index];F.Bone=Side;}
				for(int32 K=0;K<3;++K)
				{
					const int32 V=F.Vertices[K];int32* Id=Remap.Find(V);
					if(!Id)
					{
						const auto P=Static ? Static->VertexBuffers.PositionVertexBuffer.VertexPosition(-1-V) : Body->Reference[V];
						const int32 New=Ref.Add(P);Id=&Remap.Add(V,New);Result.Vertices.Add(V);
					}
					F.Vertices[K]=*Id;
				}
				LocalFaces.Add(F);
			}
		}
		TMap<int32,int32> Leaders;
		for(int32 V:Result.Vertices)
		{
			if(V<0) { Top.Add(Top.Num()); continue; }
			const int32 Weld=Body->Topology[V];
			if(!Leaders.Contains(Weld)) Leaders.Add(Weld,Top.Num());
			Top.Add(Leaders[Weld]);
		}
		Result.Geometry=MakeUnique<FSurface>(MoveTemp(LocalFaces),Ref,TArray<FVertexSkin>{},MoveTemp(Top),true);
		const auto& Skeleton=Asset->GetRefSkeleton();
		// Only the same reference face pair of directly neighbouring skin regions can
		// retain its existing overlap. Other pairs on those bones remain observable.
		const int32 ABone=Regions[A].Bone,BBone=Regions[B].Bone;
		if(BBone!=INDEX_NONE && (Skeleton.GetParentIndex(ABone)==BBone || Skeleton.GetParentIndex(BBone)==ABone))
		{
			AnimationSurface::FSample Rest;
			Result.Geometry->Scan(Ref,1.e-4,0.,0,[]{return false;},Rest,true);
			for(const auto& H:Rest.Witnesses) Result.RestOverlap.Add(FIntPoint(H.A,H.B),H.Measure);
		}
		Costs.BuildPairs+=FPlatformTime::Seconds()-Start;return Result;
	}
};
FSequenceCollisionGeometry::FSequenceCollisionGeometry():Impl(MakeUnique<FImpl>()) {}
FSequenceCollisionGeometry::~FSequenceCollisionGeometry()=default;
const FCollisionCosts& FSequenceCollisionGeometry::Costs() const {return Impl->Costs;}
TArray<FString> FSequenceCollisionGeometry::ObstaclePaths() const
{
	TArray<FString> Paths;
	for(const auto& Weak:Impl->Props) if(const auto* Component=Weak.Get()) Paths.Add(Component->GetPathName());
	Paths.Sort();
	return Paths;
}
bool FSequenceCollisionGeometry::Initialize(USkeletalMeshComponent& Mesh,const TSet<const USceneComponent*>& Referenced,FString& Why,TSharedPtr<FCollisionReference>* PreparedReference)
{
	const double Started=FPlatformTime::Seconds();
	auto& S=*Impl;S.Mesh=&Mesh;S.Asset=Mesh.GetSkeletalMeshAsset();
	const auto* Render=S.Asset ? S.Asset->GetResourceForRendering() : nullptr;
	auto Data=PreparedReference ? *PreparedReference : TSharedPtr<FCollisionReference>{};
	if(!Render || !Data || Data->Asset.Get()!=S.Asset || Data->Render!=Render || Data->RenderKey.IsEmpty() || Data->RenderKey!=Render->DerivedDataKey)
	{
		Data=MakeShared<FCollisionReference>();Contract::FDiagnostic Error;
		if(!Render || !AnimationSurface::ReadSurfaceLOD(*S.Asset,0,Data->Reference,Data->Faces,Data->Skin,Data->Topology,Error))
		{Why=TEXT("The evaluated mesh has no readable render LOD 0 skin, bind pose or topology.");return false;}
		Data->Asset=S.Asset;Data->Render=Render;Data->RenderKey=Render->DerivedDataKey;
		TMap<int32,int32> ByBone;
		for(int32 I=0;I<Data->Faces.Num();++I)
		{
			const auto& F=Data->Faces[I];int32* Id=ByBone.Find(F.Bone);
			if(!Id) {const int32 New=Data->Regions.AddDefaulted();Data->Regions[New].Bone=F.Bone;Id=&ByBone.Add(F.Bone,New);}
			auto& R=Data->Regions[*Id];R.Faces.Add(I);
			for(int32 K=0;K<3;++K)
				for(const auto& W:Data->Skin[F.Vertices[K]].Influences)
				{
					auto* Box=R.InfluenceBounds.Find(W.Bone);
					if(!Box) Box=&R.InfluenceBounds.Add(W.Bone,FBox(ForceInit));
					*Box+=FVector(FVector3f(S.Asset->GetRefBasesInvMatrix()[W.Bone].TransformPosition(Data->Reference[F.Vertices[K]])));
				}
		}
		if(PreparedReference) *PreparedReference=Data;
	}
	S.Body=Data;S.Regions=Data->Regions;
	S.BodyRegions=S.Regions.Num();
	for(TActorIterator<AActor> It(Mesh.GetWorld());It;++It)
	{
		TInlineComponentArray<UStaticMeshComponent*> Static(*It);
		for(auto* C:Static) if(C->IsRegistered() && C->GetStaticMesh() &&
			(Referenced.Contains(C) || (C->IsQueryCollisionEnabled() && C->GetCollisionResponseToChannel(ECC_Pawn)==ECR_Block)))
			S.Props.Add(C);
	}
	const bool Ready=S.Pose();S.Costs.Setup+=FPlatformTime::Seconds()-Started;return Ready;
}
FBox FSequenceCollisionGeometry::MovingBounds(FName Mover) const
{
	auto& S=*Impl;const int32 Bone=S.Asset->GetRefSkeleton().FindBoneIndex(Mover);FBox Bounds(ForceInit);
	if(Bone!=INDEX_NONE)
	{
		const auto& Influence=S.Influence(Bone);
		for(int32 I=0;I<S.BodyRegions;++I) if(Influence.Driven[I]) Bounds+=S.Box(S.Regions[I]);
	}
	return Bounds;
}
bool FSequenceCollisionGeometry::Evaluate(FName Mover,const TArray<FContactPatch>& Contacts,FSurfaceResidual& Result)
{
	auto& S=*Impl;const auto& Skeleton=S.Asset->GetRefSkeleton();const int32 Bone=Skeleton.FindBoneIndex(Mover);
	const double PoseStart=FPlatformTime::Seconds();const auto PreviousVertices=S.Costs.NewVertices;
	if(Bone==INDEX_NONE || !S.Pose()) {Result.Unknown=TEXT("The mapped collision bone or evaluated component pose is unavailable.");return false;}
	S.Costs.Pose+=FPlatformTime::Seconds()-PoseStart;
	const FBox Moving=MovingBounds(Mover);
	if(!Moving.IsValid) {Result.Unknown=TEXT("No evaluated render triangles carry a mapped influence of this follower.");return false;}
	for(const auto& Weak:S.Props) if(auto* C=Weak.Get())
	{
		Result.ObstacleBounds.Add(C->Bounds.GetBox());
		if(S.Indexed.Contains(Weak)) continue;
		Result.NearestGap=FMath::Min(Result.NearestGap,BoxGap(Moving,C->Bounds.GetBox()));
		if(Moving.Intersect(C->Bounds.GetBox()) && !S.IndexProp(*C))
		{Result.Unknown=FString::Printf(TEXT("No CPU collision-surface triangles for %s."),*C->GetPathName());return false;}
	}
	TArray<FBox> Boxes;for(const auto& R:S.Regions) Boxes.Add(S.Box(R));
	const auto& Influence=S.Influence(Bone);
	for(int32 I=0;I<S.BodyRegions;++I) if(!Influence.Rigid[I]) Result.ObstacleBounds.Add(Boxes[I]);
	for(int32 A=0;A<S.BodyRegions;++A)
	{
		if(!Influence.Driven[A]) continue;
		for(int32 B=0;B<S.Regions.Num();++B)
		{
			if(A==B || (B<S.BodyRegions && ((B<A && Influence.Driven[B]) ||
				(Influence.Rigid[A] && Influence.Rigid[B])))) continue;
			++Result.BroadPairs;
			Result.NearestGap=FMath::Min(Result.NearestGap,BoxGap(Boxes[A],Boxes[B]));
			if(!Boxes[A].Intersect(Boxes[B])) continue;
			const auto& Other=S.Regions[B];auto* Prop=Other.Prop.Get();
			auto& Pair=S.Pair(A,B);auto& P=Pair.Positions;
			const uint32 ARevision=S.Regions[A].BoundsRevision,BRevision=Other.BoundsRevision;
			const bool Reuse=Pair.LastA==ARevision && Pair.LastB==BRevision && (!Prop || Pair.PropWorld.Equals(Prop->GetComponentTransform(),0.));
			if(Reuse) ++S.Costs.ReusedPairs;
			else
			{
				const double VertexStart=FPlatformTime::Seconds();
				P.Reset(Pair.Vertices.Num());
				for(int32 V:Pair.Vertices)
				{
					const FVector Point=V>=0 ? S.Vertex(V) :
						Prop->GetComponentTransform().TransformPosition(FVector(Prop->GetStaticMesh()->GetRenderData()->LODResources[0].VertexBuffers.PositionVertexBuffer.VertexPosition(-1-V)));
					P.Add(FVector3f(Point));
				}
				const double ScanStart=FPlatformTime::Seconds();S.Costs.Vertices+=ScanStart-VertexStart;
				AnimationSurface::FSample Witness;Pair.Geometry->Scan(P,1.e-4,0.,0,[]{return false;},Witness,true);
				Result.NarrowPairs+=Witness.CandidatePairs;
				Pair.Witnesses=MoveTemp(Witness.Witnesses);Pair.LastA=ARevision;Pair.LastB=BRevision;
				if(Prop) Pair.PropWorld=Prop->GetComponentTransform();
				S.Costs.ScanPairs+=FPlatformTime::Seconds()-ScanStart;
			}
			for(const auto& H:Pair.Witnesses)
			{
				const auto* Preserved=Pair.RestOverlap.Find(FIntPoint(H.A,H.B));
				if(Preserved && H.Measure<=*Preserved+1.e-4) continue;
				const FName MovingName=Skeleton.GetBoneName(S.Regions[A].Bone);
				// Point contact is already excluded by the narrow phase. A declared marker
				// excuses only the actual contact patch, never the complete prop or moving limb.
				const auto& FA=Pair.Geometry->Face(H.A);const auto& FB=Pair.Geometry->Face(H.B);
				if(Prop && Contacts.ContainsByPredicate([&](const FContactPatch& Contact)
				{
					if(Contact.Bone!=MovingName || Contact.Other!=Prop || H.bContainment) return false;
					if(FVector::DistSquared(Contact.Point,H.Point)<FMath::Square(.05)) return true;
					if(!H.bCoplanar) return false;
					const auto Normal=[&](const FFace& F){return FVector::CrossProduct(
						FVector(P[F.Vertices.Y]-P[F.Vertices.X]),FVector(P[F.Vertices.Z]-P[F.Vertices.X])).GetSafeNormal();};
					const FVector NA=Normal(FA),NB=Normal(FB);
					return NA.Dot(NB)<-.99999 && FMath::Abs((Contact.Point-H.Point).Dot(NA))<=.01 &&
						Boxes[A].ExpandBy(.05).IsInsideOrOn(Contact.Point);
				})) continue;
				const double Amount=H.bCoplanar ? FMath::Sqrt(H.Measure) : H.Measure;
				if(!Result.Crossings || Amount>Result.Largest)
				{
					Result.Largest=Amount;
					Result.bContainment=H.bContainment;Result.bCoplanar=H.bCoplanar;
					Result.MovingBone=MovingName;Result.OtherBone=Prop ? NAME_None : Skeleton.GetBoneName(Other.Bone);
					Result.OtherObject=Prop ? Prop->GetPathName() : S.Mesh->GetPathName();
					Result.MovingTriangle=(FA.Bone==0 ? FA : FB).RenderTriangle;Result.OtherTriangle=(FA.Bone==1 ? FA : FB).RenderTriangle;Result.Witness=H.Point;
					const auto& Barrier=FA.Bone==1 ? FA : FB;
					const FVector V0(P[Barrier.Vertices.X]),V1(P[Barrier.Vertices.Y]),V2(P[Barrier.Vertices.Z]);
					FVector N=FVector::CrossProduct(V1-V0,V2-V0).GetSafeNormal();
					const FVector Separation=Boxes[A].GetCenter()-(Prop ? Prop->Bounds.Origin : Boxes[B].GetCenter());
					if(N.Dot(Separation)<0.) N=-N;
					Result.SeparationDirection=N;
					Result.BoundsOverlapCm=FMath::Max(0.,N.GetAbs().Dot(Boxes[A].GetExtent()+Boxes[B].GetExtent())-N.Dot(Boxes[A].GetCenter()-Boxes[B].GetCenter()));
				}
				++Result.Crossings;Result.Score+=Amount;
			}
		}
	}
	Result.SkinnedVertices=static_cast<int32>(S.Costs.NewVertices-PreviousVertices);
	return true;
}
}
