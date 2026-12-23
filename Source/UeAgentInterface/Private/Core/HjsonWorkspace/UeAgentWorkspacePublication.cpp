#include "Core/HjsonWorkspace/UeAgentWorkspacePublication.h"

#include "Core/HjsonWorkspace/UeAgentSemanticLayout.h"
#include "Core/HjsonWorkspace/UeAgentSemanticWorkspaceResolver.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "String/LexFromString.h"
#include "Misc/Paths.h"
#include <filesystem>

namespace UE::UAI::HjsonWorkspace
{
    const TCHAR* GetMachineBucketOrganizationName(EMachineBucketOrganization Organization)
    {
        switch (Organization) {
        case EMachineBucketOrganization::OwnerPath: return TEXT("owner_path_v1");
        case EMachineBucketOrganization::OwnerHash: return TEXT("owner_scope_v1");
        default: return TEXT("document_prefix_v1");
        }
    }
    const TCHAR* GetGenerationWorkspaceSchemaId() { return TEXT("uai.authoring.workspace/3"); }
    const TCHAR* GetDirectWorkspaceSchemaId(bool bSharedInventoryPaths, bool bPropertyIdentities, bool bSharedExampleBodies, uint8 MachineRecordVersion)
    {
        if (!bPropertyIdentities)
            return bSharedInventoryPaths ? TEXT("uai.authoring.workspace/5") : TEXT("uai.authoring.workspace/4");
        return MachineRecordVersion == 2 ? TEXT("uai.authoring.workspace/6.3") : MachineRecordVersion == 1 ? TEXT("uai.authoring.workspace/6.2") : bSharedExampleBodies ? TEXT("uai.authoring.workspace/6.1") : TEXT("uai.authoring.workspace/6");
    }
    bool UsesLevelPropertyKeySchema(const FString& Schema)
    { return Schema == GetDirectWorkspaceSchemaId(true, true) || Schema == GetDirectWorkspaceSchemaId(true, true, true) || Schema == GetDirectWorkspaceSchemaId(true, true, true, 1) || Schema == GetDirectWorkspaceSchemaId(true, true, true, 2); }
    bool IsDirectWorkspaceSchema(const FString& Schema)
    { return Schema == GetDirectWorkspaceSchemaId(false) || Schema == GetDirectWorkspaceSchemaId(true) || UsesLevelPropertyKeySchema(Schema); }
    const TCHAR* GetWorkspaceFormatName(const FWorkspacePublication& Publication)
    {
        if (Publication.PropertyWorldPath.IsSet()) return TEXT("v6");
        if (Publication.bSharedInventoryPaths) return TEXT("v5");
        if (Publication.bDirectDataflow) return TEXT("v4");
        return Publication.bGenerationPublication ? TEXT("v3") : TEXT("v2");
    }
    bool IsGenerationWorkspaceSchema(const FString& Schema)
    { return Schema == GetGenerationWorkspaceSchemaId() || IsDirectWorkspaceSchema(Schema); }
    bool IsSupportedSemanticWorkspaceSchema(const FString& Schema)
    { return Schema == GetSemanticWorkspaceSchemaId() || IsGenerationWorkspaceSchema(Schema); }

    namespace
    {
        struct FLevelPropertyKeyShape
        {
            TCHAR Tag;
            const TCHAR* SemanticType;
            const TCHAR* Prefix;
            const TCHAR* ActorSeparator;
        };

        // /6 wire constants. Other capture identities remain literal, including future variants.
        constexpr FLevelPropertyKeyShape PropertyKeyShapes[] = {
            { 'c', TEXT("uai.semantic.level.component.property"), TEXT("level_component_property_identity|level_component_property|owner_guid_name_property|world_path="), TEXT("&owner_actor_guid=") },
            { 'a', TEXT("uai.semantic.level.actor.property"), TEXT("level_actor_property_identity|level_actor_property|guid_property|world_path="), TEXT("&actor_guid=") },
            { 'w', TEXT("uai.semantic.level.world.property"), TEXT("level_world_property_identity|level_world_property|world_property|world_path="), nullptr }
        };

        const FLevelPropertyKeyShape* GetPropertyKeyShape(const FString& Type)
        {
            for (const auto& Shape : PropertyKeyShapes)
                if (Type.Equals(Shape.SemanticType, ESearchCase::CaseSensitive)) return &Shape;
            return nullptr;
        }
    }

    bool TryDecodeLevelPropertyKey(const FString& Parts, const FString& Type, const FString& Field,
        const FString& SharedWorld, FString& OutKey)
    {
        const auto* Shape = GetPropertyKeyShape(Type);
        if (!Shape || Field.IsEmpty() || Parts.Len() < 2 || Parts[0] != Shape->Tag || Parts[1] != '|') return false;
        int32 Offset = 2;
        auto TakePart = [&](bool bMore, FString& Out) {
            const int32 End = Parts.Find(TEXT("|"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Offset);
            if ((End != INDEX_NONE) != bMore) return false;
            Out = End == INDEX_NONE ? Parts.Mid(Offset) : Parts.Mid(Offset, End - Offset);
            Offset = End == INDEX_NONE ? Parts.Len() : End + 1;
            return true;
        };
        FString World, Actor, Component;
        if (!TakePart(Shape->ActorSeparator != nullptr, World)) return false;
        if (World.IsEmpty()) World = SharedWorld;
        if (World.IsEmpty()) return false;
        if (Shape->ActorSeparator && (!TakePart(Shape->Tag == 'c', Actor) || Actor.IsEmpty())) return false;
        if (Shape->Tag == 'c' && (!TakePart(false, Component) || Component.IsEmpty())) return false;
        OutKey = Shape->Prefix;
        OutKey += World;
        if (Shape->ActorSeparator) { OutKey += Shape->ActorSeparator; OutKey += Actor; }
        if (Shape->Tag == 'c') { OutKey += TEXT("&component_name="); OutKey += Component; }
        OutKey += TEXT("&property_path=");
        OutKey += Field;
        return true;
    }

    bool TryEncodeLevelPropertyKey(const FString& Key, const FString& Type, const FString& Field, const FString& SharedWorld,
        FString& OutParts, FString* OutSourceWorld)
    {
        const auto* Shape = GetPropertyKeyShape(Type);
        if (!Shape || Field.IsEmpty() || !Key.StartsWith(Shape->Prefix, ESearchCase::CaseSensitive)) return false;
        int32 Offset = FCString::Strlen(Shape->Prefix);
        auto TakeUntil = [&](const TCHAR* Separator, FString& Out) {
            const int32 End = Key.Find(Separator, ESearchCase::CaseSensitive, ESearchDir::FromStart, Offset);
            if (End <= Offset) return false;
            Out = Key.Mid(Offset, End - Offset);
            Offset = End + FCString::Strlen(Separator);
            return !Out.Contains(TEXT("|"));
        };
        constexpr const TCHAR* Property = TEXT("&property_path=");
        FString World, Actor, Component;
        if (!TakeUntil(Shape->ActorSeparator ? Shape->ActorSeparator : Property, World)) return false;
        if (Shape->ActorSeparator && !TakeUntil(Shape->Tag == 'c' ? TEXT("&component_name=") : Property, Actor)) return false;
        if (Shape->Tag == 'c' && !TakeUntil(Property, Component)) return false;
        if (Key.Len() - Offset != Field.Len() || FCString::Strcmp(*Key + Offset, *Field) != 0) return false;
        OutParts.Reset();
        OutParts.AppendChar(Shape->Tag);
        OutParts.AppendChar('|');
        if (!World.Equals(SharedWorld, ESearchCase::CaseSensitive)) OutParts += World;
        if (Shape->ActorSeparator) { OutParts.AppendChar('|'); OutParts += Actor; }
        if (Shape->Tag == 'c') { OutParts.AppendChar('|'); OutParts += Component; }
        FString Reconstructed;
        if (!TryDecodeLevelPropertyKey(OutParts, Type, Field, SharedWorld, Reconstructed)
            || !Reconstructed.Equals(Key, ESearchCase::CaseSensitive)) return false;
        if (OutSourceWorld) *OutSourceWorld = MoveTemp(World);
        return true;
    }

    bool FailWorkspaceDataflowHandoff(FWorkspaceError& Error, const FString& Stage,
        const FString& Missing, const FString& SourceUnit, const FString& Actual,
        const FString& Expected, const FString& Producer)
    {
        auto Diagnostic = Contract::FDiagnostic::Failure(TEXT("workspace_dataflow_handoff_missing"), FString::Printf(
            TEXT("Stage=%s; missing=%s; actual=%s; expected=%s; producer=%s. "
                "Implicit complete/legacy reconstruction is disabled in this development tree; "
                "this request stopped at the missing handoff."),
            *Stage, *Missing, *Actual, *Expected, *Producer), Stage);
        Error.SetFailure(MoveTemp(Diagnostic), SourceUnit);
        return false;
    }

    bool TryReadWorkspacePublication(const FHjsonNode& Manifest, const FString& Path,
        FWorkspacePublication& Out, FWorkspaceError& Error)
    {
        Out = {};
        const auto* Schema = Manifest.Get(TEXT("workspace_schema"));
        if (!Schema || Schema->GetKind() != EHjsonNodeKind::String || !IsSupportedSemanticWorkspaceSchema(Schema->GetText())) {
            Error.SetSourceFailure(TEXT("workspace_format_unsupported"), TEXT("The workspace is not a supported semantic workspace (/2 through /6.3)."), Path);
            return false;
        }
        Out.bGenerationPublication = IsGenerationWorkspaceSchema(Schema->GetText());
        Out.bDirectDataflow = IsDirectWorkspaceSchema(Schema->GetText());
        Out.MachineRecordVersion = Schema->GetText() == GetDirectWorkspaceSchemaId(true, true, true, 2) ? 2
                : Schema->GetText() == GetDirectWorkspaceSchemaId(true, true, true, 1) ? 1 : 0;
        Out.bSharedExampleBodies = Out.MachineRecordVersion || Schema->GetText() == GetDirectWorkspaceSchemaId(true, true, true);
        if (UsesLevelPropertyKeySchema(Schema->GetText())) {
            const auto* World = Manifest.Get(TEXT("property_world_path"));
            if (!World || World->GetKind() != EHjsonNodeKind::String) {
                Error.SetSourceFailure(TEXT("workspace_publication_invalid"), TEXT("The /6 property identity world dictionary must be a string."), Path);
                return false;
            }
            Out.PropertyWorldPath = World->GetText();
        }
        Out.bSharedInventoryPaths = Out.PropertyWorldPath.IsSet() || Schema->GetText() == GetDirectWorkspaceSchemaId(true);
        // Owner-path buckets use the same packed-v2 ABI in every public layout.
        // /2 has no generation or world dictionary but still publishes its organization.
        if (const auto* Organization = Manifest.Get(TEXT("machine_bucket_organization"));
            Organization && Organization->GetKind() == EHjsonNodeKind::String) {
            if (Organization->GetText() == TEXT("owner_path_v1") && (!Out.PropertyWorldPath.IsSet() || Out.MachineRecordVersion == 2)) {
                Out.BucketOrganization = EMachineBucketOrganization::OwnerPath;
                Out.MachineRecordVersion = 2;
            } else if (Organization->GetText() == TEXT("owner_scope_v1")) Out.BucketOrganization = EMachineBucketOrganization::OwnerHash;
            else if (Organization->GetText() == TEXT("document_prefix_v1")) Out.BucketOrganization = EMachineBucketOrganization::DocumentPrefix;
        }
        if (Out.bGenerationPublication) {
            const auto* Generation = Manifest.Get(TEXT("publication_generation"));
            const auto* State = Manifest.Get(TEXT("publication_state"));
            if (!Generation || Generation->GetKind() != EHjsonNodeKind::String || Generation->GetText().IsEmpty()
                || !State || State->GetKind() != EHjsonNodeKind::String) {
                Error.SetSourceFailure(TEXT("workspace_publication_invalid"), TEXT("A generation workspace requires a publication generation and state."), Path);
                return false;
            }
            Out.Generation = Generation->GetText(); Out.State = State->GetText();
            if (const auto* Count = Manifest.Get(TEXT("published_unit_count")); Count && Count->GetKind() == EHjsonNodeKind::Integer) {
                int32 Value = 0;
                if (LexTryParseString(Value, *Count->GetLexeme()) && Value >= 0) Out.PublishedUnitCount = Value;
            }
            if (const auto* Expanded = Manifest.Get(TEXT("expanded_author_documents"));
                Expanded && Expanded->GetKind() == EHjsonNodeKind::Array) {
                TArray<FString> Paths;
                bool bValid = true;
                for (const auto& Entry : Expanded->GetItems()) {
                    if (Entry->GetKind() != EHjsonNodeKind::String) { bValid = false; break; }
                    Paths.Add(Entry->GetText());
                }
                if (bValid) Out.ExpandedAuthorDocuments = MoveTemp(Paths);
            }
            if (Out.State != TEXT("committed")) {
                Error.SetSourceFailure(TEXT("workspace_publication_busy"), TEXT("The workspace publication is incomplete; retry after publication or recover its transaction before importing."), Path);
                return false;
            }
        }
        return true;
    }

    bool TryReadWorkspacePublication(const FString& Root, FWorkspacePublication& Out,
        FWorkspaceError& Error, FString* OutManifestText)
    {
        Out = {};
        const FString Path = Root / TEXT(".uai/workspace.hjson");
        FString Text;
        if (!FFileHelper::LoadFileToString(Text, *Path)) {
            // Classify only failed reads. Access denied, a locked file or an
            // unknown filesystem status does not establish that a path is absent.
            std::error_code Ec;
            const auto RootStatus = std::filesystem::status(std::filesystem::path(*Root), Ec);
            if (RootStatus.type() == std::filesystem::file_type::not_found) {
                Error.SetSourceFailure(TEXT("workspace_source_directory_missing"), TEXT("The workspace source directory does not exist."), Root);
            } else if (std::filesystem::is_directory(RootStatus)
                && std::filesystem::status(std::filesystem::path(*Path), Ec).type() == std::filesystem::file_type::not_found) {
                Error.SetSourceFailure(TEXT("semantic_workspace_manifest_missing"), TEXT("The workspace directory exists but has no publication metadata."), Path);
            } else {
                Error.SetSourceFailure(TEXT("workspace_manifest_read_failed"), TEXT("Could not read the workspace publication metadata."), Path);
            }
            return false;
        }
        auto Resources = MakeSemanticWorkspaceResourceTracker();
        FHjsonDocumentPtr Document;
        if (!TryParseHjsonDocument(Text, Path, Resources, Document, Error)
            || !TryReadWorkspacePublication(Document->GetRoot().Get(), Path, Out, Error)) return false;
        if (OutManifestText) *OutManifestText = MoveTemp(Text);
        return true;
    }

    bool TrySelectWorkspacePublication(const FString& Root, const FString& RequestedFormat,
        bool bInitialize, FWorkspacePublication& Out, FWorkspaceError& Error)
    {
        if (!RequestedFormat.IsEmpty() && RequestedFormat != TEXT("v2") && RequestedFormat != TEXT("v3") && RequestedFormat != TEXT("v4") && RequestedFormat != TEXT("v5") && RequestedFormat != TEXT("v6")) {
            Error.SetSourceFailure(TEXT("workspace_format_invalid"), TEXT("workspace_format must be v2, v3, v4, v5 or v6."), Root);
            return false;
        }
        if (!bInitialize) {
            if (!TryReadWorkspacePublication(Root, Out, Error)) return false;
        }
        // Format migration is a publication concern. The existing source-byte,
        // namespace and rename transaction preserves edits in this directory;
        // an old schema is not a reason to require another author workspace.
        // Keep established machine encodings, including the historical /2-/3 default upgrade to /4.
        const bool bPropertyIdentities = RequestedFormat.IsEmpty() ? (bInitialize || Out.PropertyWorldPath.IsSet()) : RequestedFormat == TEXT("v6");
        const bool bShared = bPropertyIdentities || (RequestedFormat.IsEmpty() ? Out.bSharedInventoryPaths : RequestedFormat == TEXT("v5"));
        if (!bInitialize && (bShared != Out.bSharedInventoryPaths || bPropertyIdentities != Out.PropertyWorldPath.IsSet())) {
            Error.SetSourceFailure(TEXT("workspace_format_migration_unsupported"),
                TEXT("Switching the /5 or /6 machine encoding requires an empty destination. The current workspace was preserved."), Root);
            return false;
        }
        if (bInitialize && bPropertyIdentities) { Out.PropertyWorldPath = FString(); Out.bSharedExampleBodies = true; }
        Out.bSharedInventoryPaths = bShared;
        Out.bGenerationPublication = RequestedFormat != TEXT("v2");
        Out.bDirectDataflow = RequestedFormat.IsEmpty() || RequestedFormat == TEXT("v4") || bShared;
#if !PLATFORM_WINDOWS
        if (Out.bGenerationPublication) {
            Error.SetSourceFailure(TEXT("workspace_generation_backend_unavailable"),
                    TEXT("Generation publication requires the Windows file-proof backend. Use workspace_format=v2 on this platform."), Root);
            return false;
        }
#endif
        Out.Generation = Out.bGenerationPublication ? FGuid::NewGuid().ToString(EGuidFormats::Digits) : FString();
        Out.State = TEXT("committed");
        return true;
    }

    bool FWorkspacePublicationReadFence::Begin(const FString& Root, FWorkspaceError& Error)
    {
        FWorkspacePublication Publication;
        if (!TryReadWorkspacePublication(Root, Publication, Error, &ManifestText)) return false;
        RootPath = Root;
        bActive = Publication.bGenerationPublication;
        return true;
    }
    bool FWorkspacePublicationReadFence::End(FWorkspaceError& Error) const
    {
        if (!bActive) return true;
        FWorkspacePublication Publication; FString Current;
        if (!TryReadWorkspacePublication(RootPath, Publication, Error, &Current)) return false;
        if (!Publication.bGenerationPublication || Current != ManifestText) {
            Error.SetSourceFailure(TEXT("workspace_publication_changed"), TEXT("The workspace publication changed while it was being read; this read result cannot be used."), RootPath);
            return false;
        }
        return true;
    }
}
