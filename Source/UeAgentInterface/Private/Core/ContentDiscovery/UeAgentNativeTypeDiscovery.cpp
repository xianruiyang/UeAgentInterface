#include "Core/ContentDiscovery/UeAgentNativeTypeDiscovery.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "Dom/JsonValue.h"
#include "EditorClassUtils.h"
#include "Engine/Blueprint.h"
#include "Misc/PackageName.h"
#include "Modules/ModuleManager.h"

#include "UObject/UObjectHash.h"

namespace UE::UAI::ContentDiscovery
{
    bool TryEnsureAssetDiscovery(Contract::FDiagnostic& OutError)
    {
        auto& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
        if (!Registry.IsSearchAllAssets()) Registry.SearchAllAssets(true);
        Registry.WaitForCompletion();
        if (Registry.IsSearchAllAssets() && !Registry.IsLoadingAssets()) return true;
        OutError = Contract::FDiagnostic::Failure(TEXT("candidate_registry_incomplete"),
            TEXT("Asset discovery did not finish; the complete candidate catalog could not be collected."),
            TEXT("candidate_discovery"));
        OutError.SourceKind = TEXT("native_result");
        OutError.ActualValue = MakeShared<FJsonValueString>(Registry.IsLoadingAssets()
            ? TEXT("loading") : TEXT("full search incomplete"));
        OutError.ExpectedValue = MakeShared<FJsonValueString>(TEXT("completed asset registry discovery"));
        return false;
    }

    bool TryCollectTypeAssets(UClass& AssetClass, TArray<FAssetData>& OutAssets,
        Contract::FDiagnostic& OutError)
    {
        OutAssets.Reset();
        if (!TryEnsureAssetDiscovery(OutError)) return false;
        auto& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
        Registry.GetAssetsByClass(AssetClass.GetClassPathName(), OutAssets, true);
        return true;
    }

    bool TryCollectDerivedClassPaths(UClass& BaseClass, TSet<FTopLevelAssetPath>& OutPaths,
        Contract::FDiagnostic& OutError)
    {
        OutPaths.Reset();
        if (!TryEnsureAssetDiscovery(OutError)) return false;
        auto& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
        Registry.GetDerivedClassNames({BaseClass.GetClassPathName()}, {}, OutPaths);
        return true;
    }

    FTopLevelAssetPath ReadAssetPathTag(const FAssetData& Asset, FName Tag)
    {
        FString Value;
        if (!Asset.GetTagValue(Tag, Value) || Value.IsEmpty() || Value == TEXT("None")) return {};
        return FTopLevelAssetPath(FPackageName::ExportTextPathToObjectPath(Value));
    }

    TArray<UClass*> LoadedClassHierarchy(UClass& BaseClass)
    {
        TArray<UClass*> Result;
        GetDerivedClasses(&BaseClass, Result, true);
        Result.AddUnique(&BaseClass);
        Result.RemoveAll([](UClass* Class) { return !IsValid(Class); });
        return Result;
    }

    FClassMetadata ReadLoadedClassMetadata(const UClass& Class)
    {
        FClassMetadata Result;
        Result.Path = Class.GetClassPathName();
        Result.Flags = static_cast<uint32>(Class.GetClassFlags());
        Result.DisplayName = Class.GetDisplayNameText().ToString();
        Result.SourceName = Class.ClassGeneratedBy ? Class.ClassGeneratedBy->GetName()
            : FPackageName::GetShortName(Class.GetOutermost()->GetName());
        const UClass* Parent = &Class;
        while (Parent && !Parent->HasAnyClassFlags(CLASS_Native)) Parent = Parent->GetSuperClass();
        if (Parent) Result.NativeParent = Parent->GetClassPathName();
        return Result;
    }

    FClassMetadata ReadBlueprintMetadata(const FAssetData& Asset, const FTopLevelAssetPath& ClassPath)
    {
        if (const UClass* Loaded = FindObject<UClass>(nullptr, *ClassPath.ToString()))
            return ReadLoadedClassMetadata(*Loaded);
        FClassMetadata Result;
        Result.Path = ClassPath;
        int32 Flags;
        if (Asset.GetTagValue(FBlueprintTags::ClassFlags, Flags)) Result.Flags = static_cast<uint32>(Flags);
        Result.NativeParent = ReadAssetPathTag(Asset, FBlueprintTags::NativeParentClassPath);
        Result.SourceName = Asset.IsValid() ? Asset.AssetName.ToString() : FPackageName::GetShortName(ClassPath.GetPackageName());
        if (Asset.AssetName == ClassPath.GetAssetName()) Result.SourceName.RemoveFromEnd(TEXT("_C"));
        if (!Asset.GetTagValue(FBlueprintTags::BlueprintDisplayName, Result.DisplayName) || Result.DisplayName.IsEmpty())
            Result.DisplayName = FName::NameToDisplayString(Result.SourceName, false);
        return Result;
    }

    FAssetData FindClassAsset(const FTopLevelAssetPath& Path)
    {
        auto& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
        // Look up the actual export, including editor-filtered BPGCs. Some packages
        // only publish the source Blueprint, which may have a different object name.
        const FAssetData Generated = Registry.GetAssetByObjectPath(FSoftObjectPath(Path), false, false);
        if (Generated.IsValid() && Generated.TagsAndValues.Contains(FBlueprintTags::ClassFlags))
            return Generated;
        TArray<FAssetData> Assets;
        Registry.GetAssetsByPackageName(Path.GetPackageName(), Assets);
        for (const FAssetData& Asset : Assets)
            if (FEditorClassUtils::GetClassPathNameFromAssetTag(Asset) == Path)
                return Asset;
        return Generated;
    }

    FClassMetadata ReadClassMetadata(const FTopLevelAssetPath& Path)
    {
        return ReadBlueprintMetadata(FindClassAsset(Path), Path);
    }

    bool TryCollectUnloadedBlueprintMetadata(UClass& BaseClass, TArray<FClassMetadata>& OutClasses,
        Contract::FDiagnostic& OutError)
    {
        OutClasses.Reset();
        TSet<FTopLevelAssetPath> Paths;
        if (!TryCollectDerivedClassPaths(BaseClass, Paths, OutError)) return false;
        for (const FTopLevelAssetPath& Path : Paths)
        {
            if (Path.GetPackageName().ToString().StartsWith(TEXT("/Script/"))
                || FindObject<UClass>(nullptr, *Path.ToString())) continue;
            OutClasses.Add(ReadClassMetadata(Path));
        }
        return true;
    }

    UClass* ResolveSelectedClass(UClass& BaseClass, const FString& Path, Contract::FDiagnostic& OutError)
    {
        UClass* Class = FindObject<UClass>(nullptr, *Path);
        if (!Class) Class = LoadObject<UClass>(nullptr, *Path);
        if (Class && Class->IsChildOf(&BaseClass)) return Class;
        OutError = Contract::FDiagnostic::Failure(TEXT("candidate_class_load_failed"),
            TEXT("The selected class could not be resolved as the required type."), TEXT("candidate_discovery"));
        OutError.SourceKind = TEXT("native_result");
        OutError.TargetPath = Path;
        OutError.SubjectId = BaseClass.GetPathName();
        OutError.ActualValue = MakeShared<FJsonValueString>(Path);
        OutError.ExpectedValue = MakeShared<FJsonValueString>(BaseClass.GetPathName());
        return nullptr;
    }
}
