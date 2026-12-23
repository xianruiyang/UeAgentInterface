#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Components/PrimitiveComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/SplineMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "PhysicsEngine/BodySetup.h"
#include "PhysicsEngine/BodyInstance.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "PhysicsEngine/SkeletalBodySetup.h"
#include "PhysicsEngine/AggregateGeom.h"
#include "Interfaces/Interface_CollisionDataProvider.h"
#include <atomic>
namespace UE::UAI::BoneAuthoring::Collision
{
uint64 FRegionPose::NextRevision()
{
	static std::atomic<uint64> Last{0};
	return Last.fetch_add(1, std::memory_order_relaxed) + 1;
}
namespace
{
void Vertex(FRegion &R, FVector P)
{
	const int I = R.Vertices.Num();
	auto &V = R.Vertices.AddDefaulted_GetRef();
	V.Reference = P;
	V.Id = V.Weld = I;
}
void Face(FRegion &R, int A, int B, int C)
{
	R.Faces.Add({FIntVector(A, B, C), 0, R.Faces.Num(), 0});
}
void Box(FRegion &R, const FKBoxElem &Box)
{
	R.BoxSize = {Box.X, Box.Y, Box.Z};
	R.Element = Box.GetTransform();
	R.ClosedSolid = true;
	for (int I = 0; I < 8; ++I)
		Vertex(R,
		       R.Element.TransformPosition(.5 * R.BoxSize * FVector(I & 1 ? 1 : -1, I & 2 ? 1 : -1, I & 4 ? 1 : -1)));
	for (FIntVector T : {FIntVector(0, 4, 6),
	                     {0, 6, 2},
	                     {1, 3, 7},
	                     {1, 7, 5},
	                     {0, 1, 5},
	                     {0, 5, 4},
	                     {2, 6, 7},
	                     {2, 7, 3},
	                     {0, 2, 3},
	                     {0, 3, 1},
	                     {4, 5, 7},
	                     {4, 7, 6}})
		Face(R, T.X, T.Y, T.Z);
}
} // namespace
FNativeSurfaces ReadObstacle(UPrimitiveComponent &C, bool Contact, ECollisionChannel MoverChannel)
{
	FNativeSurfaces Out;
	const bool Disabled = C.GetCollisionEnabled() == ECollisionEnabled::NoCollision;
	if (!Contact && (Disabled || C.GetCollisionResponseToChannel(MoverChannel) != ECR_Block))
		return Out;
	if (C.IsA<UInstancedStaticMeshComponent>() || C.IsA<USplineMeshComponent>())
	{
		Out.Uncovered.Add(C.GetPathName() +
		                  TEXT(": individual instance or spline-deformed body transforms are required."));
		return Out;
	}
	auto Capture = [&](UBodySetup *B, FName Bone) {
		if (!B)
		{
			Out.Uncovered.Add(C.GetPathName() + TEXT(": native BodySetup is unavailable."));
			return;
		}
		auto Region = [&](const TCHAR *Type, int I, ESurface Kind) {
			auto R = MakeShared<FRegion>();
			R->Id.Instance = C.GetPathName();
			R->Id.Asset = B->GetPathName();
			R->Id.Shape = FString::Printf(TEXT("%s[%d]"), Type, I);
			R->Id.BodyBone = Bone;
			R->Id.Region = Bone;
			R->Kind = Kind;
			R->ExplicitDisabledContact = Disabled;
			return R;
		};
		if (B->GetCollisionTraceFlag() == CTF_UseComplexAsSimple)
		{
			auto *SM = Cast<UStaticMeshComponent>(&C);
			FTriMeshCollisionData Data;
			if (!SM || !SM->GetStaticMesh() || !SM->GetStaticMesh()->GetPhysicsTriMeshData(&Data, false) ||
			    Data.Indices.IsEmpty())
			{
				Out.Uncovered.Add(B->GetPathName() + TEXT(": selected complex collision triangles are unavailable."));
				return;
			}
			auto R = Region(TEXT("complex"), 0, ESurface::RigidTriangles);
			for (const auto &X : Data.Vertices)
				Vertex(*R, FVector(X));
			for (const auto &T : Data.Indices)
				Face(*R, T.v0, T.v1, T.v2);
			Out.Shapes.Add(R);
			return;
		}
		const auto &G = B->AggGeom;
		auto Use = [&](const FKShapeElem &E) {
			return Contact || E.GetCollisionEnabled() != ECollisionEnabled::NoCollision;
		};
		for (int I = 0; I < G.SphereElems.Num(); ++I)
			if (Use(G.SphereElems[I]))
			{
				const auto &E = G.SphereElems[I];
				auto R = Region(TEXT("sphere"), I, ESurface::Sphere);
				R->Element = E.GetTransform();
				R->Radius = E.Radius;
				R->ExplicitDisabledContact |= E.GetCollisionEnabled() == ECollisionEnabled::NoCollision;
				Out.Shapes.Add(R);
			}
		for (int I = 0; I < G.SphylElems.Num(); ++I)
			if (Use(G.SphylElems[I]))
			{
				const auto &E = G.SphylElems[I];
				auto R = Region(TEXT("capsule"), I, ESurface::Capsule);
				R->Element = E.GetTransform();
				R->Radius = E.Radius;
				R->Length = E.Length;
				R->ExplicitDisabledContact |= E.GetCollisionEnabled() == ECollisionEnabled::NoCollision;
				Out.Shapes.Add(R);
			}
		for (int I = 0; I < G.BoxElems.Num(); ++I)
			if (Use(G.BoxElems[I]))
			{
				const auto &E = G.BoxElems[I];
				auto R = Region(TEXT("box"), I, ESurface::RigidTriangles);
				Box(*R, E);
				R->ExplicitDisabledContact |= E.GetCollisionEnabled() == ECollisionEnabled::NoCollision;
				Out.Shapes.Add(R);
			}
		for (int I = 0; I < G.ConvexElems.Num(); ++I)
			if (Use(G.ConvexElems[I]))
			{
				const auto &E = G.ConvexElems[I];
				auto R = Region(TEXT("convex"), I, ESurface::RigidTriangles);
				R->ClosedSolid = true;
				if (E.IndexData.IsEmpty() || E.IndexData.Num() % 3)
				{
					Out.Uncovered.Add(R->Id.Asset + TEXT(".") + R->Id.Shape + TEXT(": convex boundary is unreadable."));
					continue;
				}
				for (const auto &P : E.VertexData)
					Vertex(*R, E.GetTransform().TransformPosition(P));
				for (int J = 0; J < E.IndexData.Num(); J += 3)
					Face(*R, E.IndexData[J], E.IndexData[J + 1], E.IndexData[J + 2]);
				R->ExplicitDisabledContact |= E.GetCollisionEnabled() == ECollisionEnabled::NoCollision;
				Out.Shapes.Add(R);
			}
		if (G.GetElementCount() > G.SphereElems.Num() + G.BoxElems.Num() + G.ConvexElems.Num() + G.SphylElems.Num())
			Out.Uncovered.Add(B->GetPathName() +
			                  TEXT(": additional native shape kinds require their actual boundary."));
		if (G.GetElementCount() == 0)
			Out.Uncovered.Add(B->GetPathName() + TEXT(": no simple collision shapes."));
	};
	if (auto *S = Cast<USkeletalMeshComponent>(&C))
	{
		if (auto *Physics = S->GetPhysicsAsset())
			for (const auto &B : Physics->SkeletalBodySetups)
			{
				if (B)
					Capture(B, B->BoneName);
			}
		else
			Out.Uncovered.Add(C.GetPathName() + TEXT(": no current physics asset."));
	}
	else
		Capture(C.GetBodySetup(), NAME_None);
	return Out;
}
bool FRegionPose::ObserveObstacle(FRegionRef Surface, UPrimitiveComponent &Observed, FString &Why)
{
	if (!Surface || !Observed.IsRegistered() || Surface->Id.Instance != Observed.GetPathName())
	{
		Why = TEXT("The registered obstacle component does not match the sampled surface instance.");
		return false;
	}
	FTransform World = Observed.GetComponentTransform();
	if (!Surface->Id.BodyBone.IsNone())
	{
		const auto Bone = Surface->Id.BodyBone;
		auto *Skel = Cast<USkeletalMeshComponent>(&Observed);
		if (!Skel || Skel->GetBoneIndex(Bone) == INDEX_NONE)
		{
			Why = FString::Printf(TEXT("Obstacle body bone '%s' has no observed pose."), *Bone.ToString());
			return false;
		}
		World = Skel->GetSocketTransform(Bone, RTS_World);
		if (Skel->IsSimulatingPhysics(Bone))
		{
			auto *Body = Skel->GetBodyInstance(Bone);
			if (!Body || !Body->IsValidBodyInstance())
			{
				Why = FString::Printf(TEXT("The simulated obstacle body '%s' is unavailable."), *Bone.ToString());
				return false;
			}
			FTransform Physical = Body->GetUnrealWorldTransform();
			Physical.SetScale3D(World.GetScale3D());
			World = Physical;
		}
	}
	return Rigid(Surface, World, Why);
}

bool FRegionPose::Rigid(FRegionRef Surface, const FTransform &World, FString &Why)
{
	if (!Surface || Surface->Kind == ESurface::Skin || World.ContainsNaN() ||
	    World.GetScale3D().GetAbsMin() < UE_DOUBLE_SMALL_NUMBER)
	{
		Why = TEXT("Missing or singular native shape transform.");
		return false;
	}
	UpdatedVertices = 0;
	if (Surface == Region && Revision && World.Equals(Component, 0.))
		return true;
	Region = Surface;
	Component = World;
	Bounds.Init();
	Points.Reset();
	const auto UnitWorld = FTransform(World.GetRotation(), World.GetTranslation());
	if (Region->Kind == ESurface::Sphere || Region->Kind == ESurface::Capsule)
	{
		FTransform T;
		double Half = 0.;
		if (Region->Kind == ESurface::Sphere)
		{
			FKSphereElem E;
			E.Center = Region->Element.GetTranslation();
			E.Radius = Region->Radius;
			auto S = E.GetFinalScaled(World.GetScale3D(), FTransform::Identity);
			T = S.GetTransform() * UnitWorld;
			Radius = S.Radius;
		}
		else
		{
			FKSphylElem E;
			E.SetTransform(Region->Element);
			E.Radius = Region->Radius;
			E.Length = Region->Length;
			auto S = E.GetFinalScaled(World.GetScale3D(), FTransform::Identity);
			T = S.GetTransform() * UnitWorld;
			Radius = S.Radius;
			Half = .5 * S.Length;
		}
		Ends[0] = T.TransformPosition(FVector(0, 0, -Half));
		Ends[1] = T.TransformPosition(FVector(0, 0, Half));
		Bounds += Ends[0];
		Bounds += Ends[1];
		Bounds = Bounds.ExpandBy(Radius);
	}
	else if (!Region->BoxSize.IsZero())
	{
		FKBoxElem E;
		E.SetTransform(Region->Element);
		E.X = Region->BoxSize.X;
		E.Y = Region->BoxSize.Y;
		E.Z = Region->BoxSize.Z;
		const auto S = E.GetFinalScaled(World.GetScale3D(), FTransform::Identity);
		const auto T = S.GetTransform() * UnitWorld;
		for (int I = 0; I < 8; ++I)
		{
			const auto P =
			    T.TransformPosition(.5 * FVector(I & 1 ? S.X : -S.X, I & 2 ? S.Y : -S.Y, I & 4 ? S.Z : -S.Z));
			Points.Add(P);
			Bounds += P;
		}
	}
	else
		for (const auto &V : Region->Vertices)
		{
			const auto P = World.TransformPosition(V.Reference);
			Points.Add(P);
			Bounds += P;
		}
	UpdatedVertices = Points.Num();
	Revision = NextRevision();
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Collision
