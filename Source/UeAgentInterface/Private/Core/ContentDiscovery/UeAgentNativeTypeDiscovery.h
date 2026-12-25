#pragma once

#include "CoreMinimal.h"
#include "Core/Contract/UeAgentDiagnostic.h"
#include "UObject/Class.h"

struct FAssetData;

namespace UE::UAI::ContentDiscovery
{
    /** Finish registry discovery before taking a candidate catalog snapshot. */
    bool TryEnsureAssetDiscovery(Contract::FDiagnostic& OutError);

    /** Registry paths only, including unloaded classes. */
    bool TryCollectDerivedClassPaths(UClass& BaseClass, TSet<FTopLevelAssetPath>& OutPaths,
        Contract::FDiagnostic& OutError);

    /** The registry stores both export-text and plain object paths. Never resolve the object here. */
    FTopLevelAssetPath ReadAssetPathTag(const FAssetData& Asset, FName Tag);

    /** Snapshot for discovery. The current loaded class wins over potentially stale saved tags. */
    struct FClassMetadata
    {
        FTopLevelAssetPath Path;
        FTopLevelAssetPath NativeParent;
        TOptional<uint32> Flags;
        FString DisplayName;
        FString SourceName;

        bool MatchesFlags(uint32 Excluded, uint32 Required = 0) const
        {
            return !Flags.IsSet() || (!(Flags.GetValue() & Excluded) && (Flags.GetValue() & Required) == Required);
        }
    };

    /** No generated class, default object or dependency is loaded by these functions. */
    FAssetData FindClassAsset(const FTopLevelAssetPath& Path);
    /** Query the resident hierarchy index, including the base if it is selectable. */
    TArray<UClass*> LoadedClassHierarchy(UClass& BaseClass);
    FClassMetadata ReadLoadedClassMetadata(const UClass& Class);
    FClassMetadata ReadBlueprintMetadata(const FAssetData& Asset, const FTopLevelAssetPath& ClassPath);
    FClassMetadata ReadClassMetadata(const FTopLevelAssetPath& Path);
    bool TryCollectUnloadedBlueprintMetadata(UClass& BaseClass, TArray<FClassMetadata>& OutClasses,
        Contract::FDiagnostic& OutError);

    /** Load only the resolved selection. Native domain-specific eligibility still applies. */
    UClass* ResolveSelectedClass(UClass& BaseClass, const FString& Path, Contract::FDiagnostic& OutError);

    /** Collect asset-backed types without losing declarations that have not been loaded. */
    bool TryCollectTypeAssets(UClass& AssetClass, TArray<FAssetData>& OutAssets,
        Contract::FDiagnostic& OutError);
}
