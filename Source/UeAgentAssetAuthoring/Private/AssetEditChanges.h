#pragma once

#include "CoreMinimal.h"

namespace UE::UAI::AssetEdit
{
	struct FNativeChanges
	{
		TSet<FName> Fields;
		TMap<FName,TSet<FString>> RetiredMembers;
		bool bObserveRoot = false;
		bool bRootReplaced = false;
		bool bMemberLifetimeUnknown = false;
		bool bColdAdoption = false;
	};

	void ObserveAssetEvents();
	void ReleaseAssetEvents();
	FNativeChanges UnpublishedChanges(const FString& Package, const FString& Directory);
	uint64 AssetEventBoundary();
	void MarkObserved(const FString& Package, const FString& Directory, uint64 Through);
	void MarkNativeSave(const FString& Package, const TSet<FName>& Fields);
	void MarkMemberRemoved(const FString& Package, FName Field, const FString& Member);
}
