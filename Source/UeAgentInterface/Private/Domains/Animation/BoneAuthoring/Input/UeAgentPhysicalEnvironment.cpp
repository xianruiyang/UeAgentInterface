#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalBody.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/SplineMeshComponent.h"
#include "Components/ShapeComponent.h"
#include "EngineUtils.h"
#include "Chaos/PBDRigidsEvolutionGBF.h"
#include "HAL/IConsoleManager.h"
#include "Engine/World.h"
#include "Engine/Brush.h"
#include "PhysicsEngine/BodyInstance.h"
#include "PhysicsEngine/BodySetup.h"
#include "PhysicalMaterials/PhysicalMaterial.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
FSceneSources::FSceneSources()
{
	// Chaos uses an acceleration here. The impact law converts it to
	// a velocity using the actual physical interval, including retries.
	const auto* Override=IConsoleManager::Get().FindConsoleVariable(TEXT("p.CollisionRestitutionThreshold"));
	const double Setting=Override?Override->GetFloat():-1.;
	RestitutionAcceleration=.01*(Setting<0.?double(Chaos::FPBDRigidsEvolutionGBF::DefaultRestitutionThreshold):Setting);
}

// Freeze only physical, stationary scenery. Query triggers, editor graphics,
// movable actors and bound participants must not silently become supports.
// This runs once on the editor thread, before any physical worker is launched.
void FSceneSources::Survey(UWorld& World)
{
	Surveyed=true;
	TMap<UBodySetup*,FBody> Templates;
	for (TActorIterator<AActor> It(&World);It;++It)
	{
		if (Input::FNativePhase::Cancelled()) return;
		if (!It->GetActorEnableCollision() || It->IsEditorOnly()) continue;
		TInlineComponentArray<UPrimitiveComponent*> Components(*It);
		for (auto* C:Components)
		{
			if (!C->IsRegistered() || !C->IsPhysicsCollisionEnabled() || C->IsEditorOnly() ||
				C->Mobility!=EComponentMobility::Static ||
				(C->GetCollisionResponseToChannel(ECC_Pawn)!=ECR_Block &&
				 C->GetCollisionResponseToChannel(ECC_PhysicsBody)!=ECR_Block)) continue;
			if (It->IsA<ABrush>() && *It==World.GetDefaultBrush()) continue;
			const auto Path=C->GetPathName();
			auto* Native=C->GetBodySetup();
			if (!Native || (!C->IsA<UStaticMeshComponent>() && !C->IsA<UShapeComponent>()) ||
				C->IsA<USplineMeshComponent>() || Native->GetCollisionTraceFlag()==CTF_UseComplexAsSimple)
			{
				Uncovered.Add(Path);
				continue;
			}
			FBody* Template=Templates.Find(Native);
			if (!Template)
			{
				Input::FNativePhase::Observe(Native);
				FBody Body;
				FString Why;
				if (!ReadNativeBody(*Native,Body,Why))
				{
					Uncovered.Add(Path);
					continue;
				}
				TArray<bool> Enabled;
				auto Append=[&](const auto& Items)
				{
					for (const auto& Item:Items) Enabled.Add(CollisionEnabledHasPhysics(Item.GetCollisionEnabled()));
				};
				const auto& G=Native->AggGeom;
				Append(G.SphereElems); Append(G.BoxElems); Append(G.SphylElems); Append(G.ConvexElems);
				for (int I=Enabled.Num()-1;I>=0;--I) if (!Enabled[I]) Body.Shapes.RemoveAt(I);
				Body.Mass=0.;
				Body.Id=TEXT("surface");
				Template=&Templates.Add(Native,MoveTemp(Body));
			}
			if (Template->Shapes.IsEmpty()) continue;
			auto* Instances=Cast<UInstancedStaticMeshComponent>(C);
			const int Count=Instances?Instances->GetInstanceCount():1;
			Input::FNativePhase::Observe(C);
			for (int J=0;J<Count;++J)
			{
				if (!(J&255) && Input::FNativePhase::Cancelled()) return;
				FTransform Frame=C->GetComponentTransform();
				if (Instances && !Instances->GetInstanceTransform(J,Frame,true)) { Uncovered.AddUnique(Path); continue; }
				if (!Frame.IsValid() || Frame.GetScale3D().GetAbsMin()<=UE_DOUBLE_SMALL_NUMBER) continue;
				auto& B=Environment.AddDefaulted_GetRef();
				B.Component=Path;
				B.Instance=Instances?Path+TEXT("[")+FString::FromInt(J)+TEXT("]"):Path;
				Frame.ScaleTranslation(.01);
				B.Frame=Frame;
				B.Body=*Template;
				const auto* Instance=C->GetBodyInstance(NAME_None,false,Instances?J:INDEX_NONE);
				if (auto* M=Instance?Instance->GetSimplePhysicalMaterial():nullptr)
				{
					Input::FNativePhase::Observe(M);
					ReadMaterial(*M,B.Body.Material);
				}
			}
		}
	}
	Environment.Sort([](const FBoundary& A,const FBoundary& B){return A.Instance<B.Instance;});
}
}
