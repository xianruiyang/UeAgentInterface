#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationSource.h"
#include "UeAgentJsonFields.h"

#include "Bindings/MovieSceneSpawnableBinding.h"
#include "Components/SkeletalMeshComponent.h"
#include "DomainAdapters/Sequence/UeAgentSequenceAnimationData.h"
#include "Editor.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "MovieSceneBindingReferences.h"
#include "Utilities/AuthoringCore/UeAgentMovieSceneBindingName.h"
#include "UniversalObjectLocatorResolveParams.h"

namespace UE::UAI::BoneAuthoring::Source
{
FBindings::FBindings(ULevelSequence& InSequence) : Sequence(InSequence)
{
	const auto* Scene = Sequence.GetMovieScene();
	if (!Scene)
		return;
	const auto* Saved =
	    Cast<UUeAgentSequenceAnimationData>(Sequence.GetAssetUserDataOfClass(UUeAgentSequenceAnimationData::StaticClass()));
	TMap<FGuid, FString> Existing;
	TSet<FString> Taken;
	if (Saved)
		for (const auto& Pair : Saved->BoneBindingIds)
		{
			Existing.Add(Pair.Value, Pair.Key);
			Taken.Add(Pair.Key);
		}
	for (const auto& Binding : Scene->GetBindings())
		Entries.Add({UeAgentTimeline::NativeBindingName(*Scene, Binding), Binding.GetObjectGuid()});
	Entries.Sort([](const FBinding& A, const FBinding& B) { return A.Id < B.Id; });
	for (int32 I = 0; I < Entries.Num(); ++I)
	{
		auto& Entry = Entries[I];
		if (const auto* Old = Existing.Find(Entry.Id))
			Entry.Alias = *Old;
		else
		{
			const FString Base = Entry.Alias;
			for (int32 N = 2; Taken.Contains(Entry.Alias); ++N)
				Entry.Alias = FString::Printf(TEXT("%s #%d"), *Base, N);
		}
		Taken.Add(Entry.Alias);
		ByAlias.Add(Entry.Alias, I);
	}
}
UObject* ResolveBoundObject(ULevelSequence& Sequence, FGuid Id, UWorld& World, TSet<FGuid>& Seen, bool bAllowTemplate)
{
	if (Seen.Contains(Id))
		return nullptr;
	Seen.Add(Id);
	auto* Scene = Sequence.GetMovieScene();
	if (!Scene)
		return nullptr;
	if (auto* Refs = bAllowTemplate ? Sequence.GetBindingReferences() : nullptr)
	{
		auto Native = Refs->GetReferences(Id);
		if (Native.Num() > 1)
			return nullptr;
		if (Native.Num() == 1)
			if (auto* Spawn = Cast<UMovieSceneSpawnableBindingBase>(Native[0].CustomBinding.Get()))
				return Spawn->GetObjectTemplate();
	}
	if (bAllowTemplate)
		if (auto* Spawn = Scene->FindSpawnable(Id))
			return Spawn->GetObjectTemplate();
	auto* Possessed = Scene->FindPossessable(Id);
	if (!Possessed)
		return nullptr;
	UObject* Context = &World;
	if (Possessed->GetParent().IsValid())
	{
		Context = ResolveBoundObject(Sequence, Possessed->GetParent(), World, Seen, bAllowTemplate);
		if (!Context)
			return nullptr;
	}
	TArray<UObject*, TInlineAllocator<1>> Objects;
	Sequence.LocateBoundObjects(Id, UE::UniversalObjectLocator::FResolveParams(Context), nullptr, Objects);
	return Objects.Num() == 1 ? Objects[0] : nullptr;
}
USkeletalMeshComponent* BoundMeshComponent(UObject* Object)
{
	if (auto* Component = Cast<USkeletalMeshComponent>(Object)) return Component;
	if (auto* Actor = Cast<AActor>(Object))
	{
		TInlineComponentArray<USkeletalMeshComponent*> Components(Actor);
		if (Components.Num() == 1) return Components[0];
	}
	return nullptr;
}
void FBindings::Resolve(FBinding& Binding)
{
	if (Binding.bResolved)
		return;
	Binding.bResolved = true;
	auto* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	if (!World)
		return;
	TSet<FGuid> Seen;
	Binding.Object = ResolveBoundObject(Sequence, Binding.Id, *World, Seen);
	Binding.Component = BoundMeshComponent(Binding.Object);
	if (Binding.Component)
		Binding.Mesh = Binding.Component->GetSkeletalMeshAsset();
}
FBinding* FBindings::Find(const FString& Name)
{
	const int32* Id = ByAlias.Find(Name);
	if (!Id)
		return nullptr;
	Resolve(Entries[*Id]);
	return &Entries[*Id];
}
void FBindings::CollectTrackBindings(const FBinding& Bound, TArray<FGuid>& Out)
{
	auto *Movie = Sequence.GetMovieScene();
	const auto *Poss = Movie->FindPossessable(Bound.Id);
	const FGuid Parent = Poss ? Poss->GetParent() : FGuid{};
	for (auto &Entry : Entries)
	{
		const auto *Child = Movie->FindPossessable(Entry.Id);
		if (Entry.Id != Bound.Id && Entry.Id != Parent && (!Child || Child->GetParent() != Bound.Id))
			continue;
		Resolve(Entry);
		if (Entry.Component == Bound.Component)
			Out.Add(Entry.Id);
	}
}
void CaptureIds(ULevelSequence& Sequence, FJsonObject& Workspace)
{
	auto BoneIds = MakeShared<FJsonObject>();
	FBindings Bindings(Sequence);
	for (const auto& B : Bindings.Entries)
		BoneIds->SetStringField(B.Alias, B.Id.ToString());
	Workspace.SetObjectField(TEXT("bone_animation"), BoneIds);
}
namespace
{
template <typename F> bool VisitReferences(const FString& Owner, const FJsonObject& Row, F&& Visit)
{
	if (!Visit(Owner, FPath{TEXT("bone_animation"), Owner}))
		return false;
	for (const auto& Names : {TPair<FString, FString>{TEXT("targets"), TEXT("reference")},
	                          TPair<FString, FString>{TEXT("contacts"), TEXT("target")}})
	{
		const FObject* Items = nullptr;
		if (!Row.TryGetObjectField(Names.Key, Items))
			continue;
		for (const auto& Item : (*Items)->Values)
		{
			const FObject* Ref = nullptr;
			FString Alias;
			if (Item.Value->Type == EJson::Object && Item.Value->AsObject()->TryGetObjectField(Names.Value, Ref) &&
			    (*Ref)->TryGetStringField(TEXT("binding"), Alias) &&
			    !Visit(Alias, FPath{TEXT("bone_animation"), Owner, Names.Key, UaiJson::Name(Item.Key), Names.Value, TEXT("binding")}))
				return false;
		}
	}
	return true;
}
} // namespace
bool CheckOpenedBindings(TConstArrayView<AssetEdit::FDocumentEdit> Edits, const FJsonObject& Doc, const FObject& Current,
                         AssetEdit::FIssue& Issue)
{
	const FObject *Map = nullptr, *Now = nullptr;
	if (!Doc.TryGetObjectField(TEXT("bone_animation"), Map) || !Current ||
	    !Current->TryGetObjectField(TEXT("bone_animation"), Now))
		return true;
	TSet<FString> Checked;
	for (const auto& Edit : Edits)
	{
		const FObject* Opened = nullptr;
		if (Edit.File != TEXT("animation.hjson") || Edit.Key.IsEmpty() || Edit.Key[0] != TEXT("bone_animation") ||
		    !Edit.Bindings || !Edit.Bindings->TryGetObjectField(TEXT("bone_animation"), Opened))
			continue;
		auto CheckRole = [&](const FString& Alias) {
			const FObject* Row = nullptr;
			if (Checked.Contains(Alias) || !(*Map)->TryGetObjectField(Alias, Row))
				return true;
			Checked.Add(Alias);
			return VisitReferences(Alias, **Row, [&](const FString& Name, const FPath& Path) {
				FString Was, Is;
				if (!(*Opened)->TryGetStringField(Name, Was) || ((*Now)->TryGetStringField(Name, Is) && Was == Is))
					return true;
				Issue = {
				    TEXT("animation_binding_changed"),
				    TEXT("The opened binding now resolves to a different native identity. Reopen its current location."),
				    Path};
				Issue.File = TEXT("animation.hjson");
				return false;
			});
		};
		if (Edit.Key.Num() > 1)
		{
			if (!CheckRole(Edit.Key[1]))
				return false;
		}
		else
			for (const auto& Pair : (*Map)->Values)
				if (!CheckRole(UaiJson::Name(Pair.Key)))
					return false;
	}
	return true;
}
void StoreIds(ULevelSequence& Sequence, const FJsonObject& Doc, TMap<FString, FGuid>& Ids)
{
	const auto* Map = UaiJson::Find(Doc.Values, TEXT("bone_animation"));
	if (!Map || (*Map)->Type != EJson::Object)
	{
		Ids.Reset();
		return;
	}
	FBindings Bindings(Sequence);
	TMap<FString, FGuid> Used;
	auto Add = [&](const FString& Name, const FPath&) {
		if (const int32* Id = Bindings.ByAlias.Find(Name))
			Used.Add(Name, Bindings.Entries[*Id].Id);
		return true;
	};
	for (const auto& Pair : (*Map)->AsObject()->Values)
	{
		if (Pair.Value->Type == EJson::Object)
			VisitReferences(UaiJson::Name(Pair.Key), *Pair.Value->AsObject(), Add);
	}
	Ids = MoveTemp(Used);
}
} // namespace UE::UAI::BoneAuthoring::Source
