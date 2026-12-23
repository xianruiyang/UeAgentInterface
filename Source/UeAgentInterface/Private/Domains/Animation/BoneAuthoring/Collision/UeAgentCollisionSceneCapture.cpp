#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionScene.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationSource.h"
#include "Components/PrimitiveComponent.h"
#include "PhysicsEngine/BodySetup.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Components/SkeletalMeshComponent.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "PhysicsEngine/SkeletalBodySetup.h"
#include "BoneContainer.h"
#include "Engine/OverlapResult.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/PlatformTime.h"
namespace UE::UAI::BoneAuthoring::Collision
{
void FSceneObservation::Capture(FRational At, const FString &Alias, UObject &Selected, const Input::FFrozenPose &Pose,
                                UPrimitiveComponent *Original, TConstArrayView<int> MeshLods, bool SurveyWorld,
                                bool ObserveBody, bool ExplicitContact, bool NeedFolds)
{
	const double Start = FPlatformTime::Seconds();
	auto &Frame = Times.FindOrAdd(At);
	Frame.Revision=++CaptureRevision;
	auto Body = [&](UPrimitiveComponent &Component, bool Contact, bool Constant) {
		auto *Data = Bodies.Find(&Component);
		if (!Data)
		{
			if(Constant){Input::FNativePhase::Observe(&Component);Input::FNativePhase::Observe(Component.GetBodySetup());}
			Data = &Bodies.Add(&Component, ReadObstacle(Component, Contact));
		}
		for (const auto &Why : Data->Uncovered)
			Frame.Missing.AddUnique(Why);
		for (const auto &Shape : Data->Shapes)
		{
			if (Constant && SeenStatic.Contains(Shape))
				continue;
			FRegionPose Actual;
			FString Why;
			if (!Actual.ObserveObstacle(Shape, Component, Why))
			{
				Frame.Missing.AddUnique(Why);
				continue;
			}
			if (Constant)
			{
				SeenStatic.Add(Shape);
				Static.Add({Shape, Actual.Component, {}});
			}
			else
				Frame.Dynamic.Add({Shape, Actual.Component, Alias});
		}
	};
	auto *Mesh = MeshLods.IsEmpty() ? nullptr : Source::BoundMeshComponent(&Selected);
	for (const int Lod : MeshLods)
	{
		const TPair<FString, int> Key{Alias, Lod};
        const bool WithFolds=(SurveyWorld || NeedFolds) && Lod==0 && Mesh;
        const auto* Bound=Cast<USkeletalMeshComponent>(Original);
        // Sequencer may evaluate a transient copy. Native per-instance settings belong to the actual bound mesh.
        const auto* Settings=Bound && Mesh && Bound->GetSkeletalMeshAsset()==Mesh->GetSkeletalMeshAsset()?Bound:Mesh;
        auto* Physics=WithFolds?Settings->GetPhysicsAsset():nullptr;
        FString Why;
		if (!Mesh || !FMeshLOD::CheckComponent(*Mesh, Lod, Why))
			Frame.MissingMesh.Add(Key, Mesh ? Why : TEXT("No bound skeletal mesh component."));
		else if (const auto *Frozen = Meshes.Find(Key))
		{
			if (Mesh->GetSkeletalMeshAsset()->GetPathName() != (*Frozen)->Asset ||
                WeightSources.FindRef(Key)!=Mesh->GetSkinWeightBuffer(Lod) ||
                (WithFolds && (PhysicsSources.FindRef(Key).Get()!=Physics || RefPoseSources.FindRef(Key)!=Settings->GetRefPoseOverride())))
				Frame.MissingMesh.Add(
				    Key, TEXT("Observed render mesh reference pose, skin-weight source or effective PhysicsAsset changed inside the frozen range."));
		}
		else
		{
            auto LOD=FMeshLOD::ReadObserved(*Mesh,Lod,Why,WithFolds?Settings:nullptr);
			if (LOD)
			{
				Meshes.Add(Key, LOD);
                WeightSources.Add(Key,Mesh->GetSkinWeightBuffer(Lod));
                if (WithFolds)
                {
                    Input::FNativePhase::Observe(Physics);
                    if (Physics)
                        for (const auto& Setup:Physics->SkeletalBodySetups)
                            if (Setup) Input::FNativePhase::Observe(Setup.Get());
                    const auto& Override=Settings->GetRefPoseOverride();
                    const TConstArrayView<FTransform> Local=Override?TConstArrayView<FTransform>(Override->RefBonePoses):TConstArrayView<FTransform>{};
                    FoldShapes.Add(Key,AnimationSurface::FReferenceFoldShapes::Capture(*Mesh->GetSkeletalMeshAsset(),Physics,Local,
                        []{return Input::FNativePhase::Cancelled();}));
                    PhysicsSources.Add(Key,Physics);
                    RefPoseSources.Add(Key,Override);
                }
				PreviewLods.Add(Alias, Mesh->GetPredictedLODLevel());
			}
			else
				Frame.MissingMesh.Add(Key, Why);
		}
	}
	if (SurveyWorld)
	{
		if (Mesh && Original && Original->IsRegistered() && Original->GetWorld())
		{
			const auto Current = Mesh->CalcBounds(Pose.ComponentWorld).GetBox();
			Frame.RoleBounds.Add(Alias, Current);
			auto *Old = Surveyed.Find(Alias);
			if (Current.IsValid && (!Old || !Old->IsInsideOrOn(Current.Min) || !Old->IsInsideOrOn(Current.Max)))
			{
				// Conservative query for nearby native bodies; later accepted poses may only claim the observed box.
				const auto Box = Current.ExpandBy(Current.GetExtent());
				Surveyed.Add(Alias, Box);
				auto &MissingInBox = SurveyMissing.FindOrAdd(Alias);
				MissingInBox.Reset();
				TArray<FOverlapResult> Results;
				FCollisionQueryParams Query(SCENE_QUERY_STAT(UaiAnimationSurfaceRegion), false, Original->GetOwner());
				Original->GetWorld()->OverlapMultiByObjectType(Results, Box.GetCenter(), FQuat::Identity,
				                                               FCollisionObjectQueryParams::AllObjects,
				                                               FCollisionShape::MakeBox(Box.GetExtent()), Query);
				++QueriesByBinding.FindOrAdd(Alias);
				for (const auto &Hit : Results)
					if (auto *Other = Hit.Component.Get())
					{
						if (Other->Mobility == EComponentMobility::Static)
							Body(*Other, false, true);
						else if (Other->GetCollisionResponseToChannel(ECC_Pawn) == ECR_Block)
							MissingInBox.AddUnique(Other->GetPathName() +
							                       TEXT(": movable scene surface requires its timed binding."));
					}
			}
			if (const auto *Sources = SurveyMissing.Find(Alias))
				for (const auto &MissingSource : *Sources)
					Frame.Missing.AddUnique(MissingSource);
		}
		else
			Frame.Missing.AddUnique(Alias + TEXT(": original registered world collision query unavailable."));
	}
	if (ObserveBody)
	{
		if (auto *Primitive = Cast<UPrimitiveComponent>(&Selected))
			Body(*Primitive, ExplicitContact, false);
		else if (auto *Actor = Cast<AActor>(&Selected))
		{
			TInlineComponentArray<UPrimitiveComponent *> Components(Actor);
			for (auto *Part : Components)
				if (Part && Part->IsRegistered())
					Body(*Part, ExplicitContact, false);
		}
	}
	PrepareByBinding.FindOrAdd(Alias) += (FPlatformTime::Seconds() - Start) * 1000.;
}
} // namespace UE::UAI::BoneAuthoring::Collision
