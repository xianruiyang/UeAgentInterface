#include "AssetEditChanges.h"
#include "Misc/PackageName.h"
#include "Misc/TransactionObjectEvent.h"
#include "UObject/ObjectKey.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

namespace UE::UAI::AssetEdit
{
	namespace
	{
		struct FPackageEvents
		{
			uint64 Unknown = 0;
			uint64 Rebound = 0;
			uint64 Replaced = 0;
			TMap<FName,uint64> Fields;
			TMap<FName,TMap<FString,uint64>> Removed;
			TMap<FObjectKey,uint64> PendingModified;
			TWeakObjectPtr<UObject> Root;
			FGuid PackageIdentity;
		};
		struct FWorkspaceMark
		{
			FString Package;
			uint64 Sequence;
		};
		TMap<FName,FPackageEvents> PackageEvents;
		TMap<FString,FWorkspaceMark> Marks;
		uint64 Sequence = 0;
		FDelegateHandle Modified, Changed, Transacted;

		UObject* Resident(const FString& Package)
		{
			return FindObject<UObject>(nullptr, *(Package + TEXT(".") + FPackageName::GetLongPackageAssetName(Package)));
		}

		void Bind(FPackageEvents& Log, const FString& Package)
		{
			UObject* Current = Resident(Package);
			Log.Root = Current;
			if (Current) Log.PackageIdentity = Current->GetOutermost()->GetPersistentGuid();
		}

		FPackageEvents* Watched(UObject* Object)
		{
			return IsInGameThread() && Object ? PackageEvents.Find(Object->GetOutermost()->GetFName()) : nullptr;
		}

		void PropertyEvent(UObject* Object, const TArray<FName>& Names, bool bUnscoped)
		{
			auto* Log = Watched(Object);
			if (!Log) return;
			Log->PendingModified.Remove(FObjectKey(Object));
			const uint64 Revision = ++Sequence;
			if (Object != Log->Root.Get() || bUnscoped || Names.IsEmpty()) Log->Unknown = Revision;
			else for (FName Name : Names) Log->Fields.Add(Name,Revision);
		}
	}

	void ObserveAssetEvents()
	{
		if (Changed.IsValid()) return;
		Modified = FCoreUObjectDelegates::OnObjectModified.AddLambda([](UObject* Object)
		{
			if (auto* Log = Watched(Object)) Log->PendingModified.Add(FObjectKey(Object), ++Sequence);
		});
		Changed = FCoreUObjectDelegates::OnObjectPropertyChanged.AddLambda([](UObject* Object, FPropertyChangedEvent& E)
		{
			FProperty* P = E.MemberProperty ? E.MemberProperty : E.Property;
			PropertyEvent(Object, P ? TArray<FName>{P->GetFName()} : TArray<FName>{}, !P);
		});
		Transacted = FCoreUObjectDelegates::OnObjectTransacted.AddLambda([](UObject* Object, const FTransactionObjectEvent& E)
		{
			PropertyEvent(Object, E.GetChangedProperties(), E.HasNonPropertyChanges());
		});
	}

	void ReleaseAssetEvents()
	{
		FCoreUObjectDelegates::OnObjectModified.Remove(Modified);
		FCoreUObjectDelegates::OnObjectPropertyChanged.Remove(Changed);
		FCoreUObjectDelegates::OnObjectTransacted.Remove(Transacted);
		Modified.Reset(); Changed.Reset(); Transacted.Reset();
		PackageEvents.Reset(); Marks.Reset();
	}

	FNativeChanges UnpublishedChanges(const FString& Package, const FString& Directory)
	{
		FNativeChanges Result;
		auto* Log = PackageEvents.Find(FName(*Package));
		const auto* Mark = Marks.Find(Directory);
		if (!Log || !Mark || Mark->Package != Package)
		{
			// New Editor session or a second workspace: only this bound root requires adoption.
			Result.bObserveRoot = true;
			Result.bColdAdoption = true;
			return Result;
		}
		UObject* Current = Resident(Package);
		if (Current && Current != Log->Root.Get())
		{
			// A normal persistent reload creates a new UObject for the same package.
			// Ordinary root fields survive that transition; instance bindings need
			// independent lifetime evidence if the reload came from outside this editor.
			Log->Rebound = ++Sequence;
			if (Log->PackageIdentity.IsValid() && Current->GetOutermost()->GetPersistentGuid() != Log->PackageIdentity) Log->Replaced = Sequence;
			Bind(*Log,Package);
		}
		Result.bMemberLifetimeUnknown = !Current || Log->Rebound > Mark->Sequence;
		Result.bRootReplaced = Log->Replaced > Mark->Sequence;
		Result.bObserveRoot = Result.bMemberLifetimeUnknown || Log->Unknown > Mark->Sequence;
		for (const auto& E : Log->PendingModified) Result.bObserveRoot |= E.Value > Mark->Sequence;
		for (const auto& E : Log->Fields) if (E.Value > Mark->Sequence) Result.Fields.Add(E.Key);
		for (const auto& Field : Log->Removed) for (const auto& Member : Field.Value)
			if (Member.Value > Mark->Sequence) Result.RetiredMembers.FindOrAdd(Field.Key).Add(Member.Key);
		return Result;
	}

	uint64 AssetEventBoundary() { return Sequence; }

	void MarkObserved(const FString& Package, const FString& Directory, uint64 Through)
	{
		Bind(PackageEvents.FindOrAdd(FName(*Package)),Package);
		Marks.Add(Directory,{Package,Through});
	}

	void MarkNativeSave(const FString& Package, const TSet<FName>& Fields)
	{
		auto& Log = PackageEvents.FindOrAdd(FName(*Package));
		Bind(Log,Package);
		for (FName Field : Fields) Log.Fields.Add(Field,++Sequence);
	}

	void MarkMemberRemoved(const FString& Package, FName Field, const FString& Member)
	{
		PackageEvents.FindOrAdd(FName(*Package)).Removed.FindOrAdd(Field).Add(Member,++Sequence);
	}
}
