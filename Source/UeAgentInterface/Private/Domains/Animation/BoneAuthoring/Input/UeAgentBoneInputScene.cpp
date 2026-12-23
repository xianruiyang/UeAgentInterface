#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputScene.h"
#include "DomainAdapters/Sequence/UeAgentSequenceAnimationEvaluation.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationSource.h"
#include "Components/SceneComponent.h"
#include "Engine/Engine.h"
#include "Engine/Level.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "LevelSequence.h"
#include "MovieScene.h"

namespace UE::UAI::BoneAuthoring::Input
{
FInputScene::~FInputScene()
{
	if (!World)
		return;
	World->DestroyWorld(false);
	GEngine->DestroyWorldContext(World);
}
AActor* FInputScene::MirrorActor(AActor& Original)
{
	if (auto* Existing = Actors.Find(&Original))
		return *Existing;
	FActorSpawnParameters P;
	P.Template = &Original;
	P.ObjectFlags = RF_Transient;
	P.bTemporaryEditorActor = true;
	P.bHideFromSceneOutliner = true;
	P.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	P.TransformScaleMethod = ESpawnActorScaleMethod::OverrideRootScale;
	const FTransform At = Original.GetActorTransform();
	auto* New = World->SpawnActor(Original.GetClass(), &At, P);
	if (!New)
		return nullptr;
	Actors.Add(&Original, New);
	Objects.Add(&Original, New);
	if (auto* Root = Original.GetRootComponent())
	{
		if (auto* CopyRoot = New->GetRootComponent())
		{
			Objects.Add(Root, CopyRoot);
			if (auto* Parent = Root->GetAttachParent())
			{
				if (Parent->GetOwner() != &Original)
					AttachmentParents.Add(Parent->GetOwner());
				auto* Other = Cast<USceneComponent>(Mirror(*Parent));
				if (!Other)
					return nullptr;
				CopyRoot->AttachToComponent(Other, FAttachmentTransformRules::KeepWorldTransform,
				                            Root->GetAttachSocketName());
			}
			CopyRoot->SetWorldTransform(Root->GetComponentTransform());
		}
	}
	return New;
}
UObject* FInputScene::Mirror(UObject& Original)
{
	if (auto* Prior = Objects.Find(&Original))
		return *Prior;
	if (auto* A = Cast<AActor>(&Original))
		return MirrorActor(*A);
	auto* Component = Cast<USceneComponent>(&Original);
	if (!Component || !Component->GetOwner())
		return nullptr;
	auto* Actor = MirrorActor(*Component->GetOwner());
	if (!Actor)
		return nullptr;
	if (auto* Prior = Objects.Find(&Original))
		return *Prior;
	auto* Copy = FindObjectFast<USceneComponent>(Actor, Component->GetFName());
	if (!Copy)
	{
		Copy = NewObject<USceneComponent>(Actor, Component->GetClass(), Component->GetFName(), RF_Transient, Component);
		Actor->AddInstanceComponent(Copy);
	}
	if (!Copy || Copy->GetClass() != Component->GetClass())
		return nullptr;
	Objects.Add(Component, Copy);
	if (auto* Parent = Component->GetAttachParent())
	{
		if (Parent->GetOwner() != Component->GetOwner())
			AttachmentParents.Add(Parent->GetOwner());
		auto* Other = Cast<USceneComponent>(Mirror(*Parent));
		if (!Other)
			return nullptr;
		Copy->AttachToComponent(Other, FAttachmentTransformRules::KeepRelativeTransform, Component->GetAttachSocketName());
		Copy->SetRelativeTransform(Component->GetRelativeTransform());
	}
	else
		Copy->SetWorldTransform(Component->GetComponentTransform());
	if (!Copy->IsRegistered())
		Copy->RegisterComponentWithWorld(World);
	return Copy;
}
bool FInputScene::Bind(ULevelSequence& Sequence, Source::FBindings& Bound, const TSet<FGuid>& Required,
                       DomainAdapters::Sequence::Animation::FSequenceEvaluation& Player, FString& Error)
{
	auto Init = UWorld::InitializationValues()
	                .AllowAudioPlayback(false)
	                .RequiresHitProxies(false)
	                .CreatePhysicsScene(false)
	                .CreateNavigation(false)
	                .CreateAISystem(false)
	                .ShouldSimulatePhysics(false)
	                .SetTransactional(false)
	                .CreateFXSystem(false);
	const FName Name = MakeUniqueObjectName(GetTransientPackage(), UWorld::StaticClass(), TEXT("UaiBoneInput"));
	World = UWorld::CreateWorld(EWorldType::EditorPreview, false, Name, GetTransientPackage(), true, ERHIFeatureLevel::Num,
	                            &Init);
	if (!World)
	{
		Error = TEXT("Unable to create the native input preview world.");
		return false;
	}
	GEngine->CreateNewWorldContext(EWorldType::EditorPreview).SetCurrentWorld(World);
	World->InitializeActorsForPlay(FURL{});
	if (!Player.Open(World))
	{
		Error = TEXT("Unable to open the native player in its input world.");
		return false;
	}
	TSet<FGuid> Used = Required;
	TArray<FGuid> Roots = Used.Array();
	for (FGuid Id : Roots)
	{
		for (auto* Child = Sequence.GetMovieScene()->FindPossessable(Id); Child && Child->GetParent().IsValid();)
		{
			if (Used.Contains(Child->GetParent()))
				break;
			Used.Add(Child->GetParent());
			Child = Sequence.GetMovieScene()->FindPossessable(Child->GetParent());
		}
	}
	TMap<FGuid, UObject*> Rebound;
	TSet<const UObject*> Identified;
	for (auto& B : Bound.Entries)
	{
		if (!Used.Contains(B.Id))
			continue;
		Bound.Resolve(B);
		if (!B.Object)
		{
			Error = TEXT("Could not resolve original binding ") + B.Alias;
			return false;
		}
		// Spawnable templates stay under the native player's spawn register.
		if (auto* OriginalWorld = B.Object->GetWorld(); OriginalWorld && OriginalWorld->WorldType == EWorldType::Editor)
		{
			auto* Copy = Mirror(*B.Object);
			if (!Copy || Copy->GetWorld() != World)
			{
				Error = TEXT("Could not isolate the bound scene object ") + B.Alias;
				return false;
			}
			Rebound.Add(B.Id, Copy);
			Identified.Add(B.Object);
		}
	}
	bool HasUnboundParent = false;
	for (const auto* Parent : AttachmentParents)
		if (!Identified.Contains(Parent))
			HasUnboundParent = true;
	// Resolve only potential separate bindings on a mirrored attachment or a child of a selected actor.
	for (auto& B : Bound.Entries)
	{
		if (Used.Contains(B.Id))
			continue;
		auto* Poss = Sequence.GetMovieScene()->FindPossessable(B.Id);
		if (!Poss || (!HasUnboundParent && !Used.Contains(Poss->GetParent())))
			continue;
		const auto* NativeBinding = Sequence.GetMovieScene()->FindBinding(B.Id);
		if (!NativeBinding || NativeBinding->GetTracks().IsEmpty())
			continue;
		Bound.Resolve(B);
		if (auto* Copy = Objects.Find(B.Object))
		{
			Used.Add(B.Id);
			Rebound.Add(B.Id, *Copy);
		}
	}
	// An empty binding override falls through to the asset. The preview level cannot act as an actor or scene component.
	for (const auto& B : Bound.Entries)
	{
		auto* Override = Rebound.Find(B.Id);
		if (!Override && Used.Contains(B.Id))
			continue;
		if (!Player.OverrideObject(B.Id, Override ? **Override : *World->PersistentLevel))
		{
			Error = TEXT("Could not isolate binding ") + B.Alias;
			return false;
		}
	}
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Input
