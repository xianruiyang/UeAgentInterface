#pragma once

#include "CoreMinimal.h"
#include "Serialization/CompactBinaryWriter.h"

namespace UE::UAI::StateSemantic { class FUeAgentCanonicalValue; }
namespace UE::UAI::ContextResource { class FUeAgentResourceTracker; }
namespace UE::UAI::HjsonWorkspace
{
class FHjsonNode;
class FWorkspaceError;

bool IsMachineBucketPath(const FString& RelativePath);
FString MachineInventoryPath(const FString& EnvelopePath);
FString MachineBaselinePath(const FString& InventoryPath);

// An immutable, bounded view into a single published file. Row and field
// positions refer to physical bytes of that file, including after a refresh.
class FMachineBucketView
{
public:
    bool Open(TConstArrayView<uint8> Bytes, const FString& SourcePath, FWorkspaceError& Error, bool bVerifyAllOffsets = true, uint8 ExpectedVersion = 0);
    int32 Num() const { return Rows; }
    uint8 GetVersion() const { return Version; }
    FIntPoint Section(int32 Ordinal, bool bCaptured) const;
    bool Visit(FIntPoint Section, bool bCaptured,
        TFunctionRef<bool(const TCHAR*, TConstArrayView<uint8>, FIntPoint)> Visitor, FWorkspaceError& Error) const;
    bool ReadObject(FIntPoint Section, bool bCaptured, ContextResource::FUeAgentResourceTracker& Resources,
        TSharedPtr<const FHjsonNode>& Out, FWorkspaceError& Error, const FString& Pointer = {},
        TFunctionRef<bool(const FString&, const FString&)>* Include = nullptr) const;
private:
    FString Path;
    TConstArrayView<uint8> Data;
    int32 Rows = 0, Atoms = 0, RowTable = 0, AtomTable = 0;
    uint8 Version = 0, OffsetWidth = 4, IndexWidth = 4;
};

class FMachineBucketWriter
{
public:
    FMachineBucketWriter(const FString& SourcePath, const TOptional<FString>& InPropertyWorld, uint8 InVersion = 1)
        : Path(SourcePath), PropertyWorld(InPropertyWorld), Version(InVersion) {}
    static bool EncodeValue(const StateSemantic::FUeAgentCanonicalValue& Value, const FString& SourcePath, TArray<uint8>& Bytes, FWorkspaceError& Error);
    bool AddCompleteRow(const StateSemantic::FUeAgentCanonicalValue& Row, FWorkspaceError& Error);
    bool AddRow(const StateSemantic::FUeAgentCanonicalValue& Metadata,
        const StateSemantic::FUeAgentCanonicalValue& Captured, FWorkspaceError& Error);
    // Fresh unmetered export supplies these same schema fields in wire order.
    bool BeginFields(bool bCaptured, FWorkspaceError& Error);
    bool StringField(const TCHAR* Name, const FString& Value, FWorkspaceError& Error);
    bool StringsField(const TCHAR* Name, const TArray<FString>& Value, FWorkspaceError& Error);
    bool ValueField(const TCHAR* Name, const StateSemantic::FUeAgentCanonicalValue& Value, FWorkspaceError& Error);
    bool TargetIdentityField(const FString& Value, const FString& Type, const FString& FieldSet, FWorkspaceError& Error);
    bool CopyRow(const FMachineBucketView& Old, FIntPoint Metadata, FIntPoint Captured, FWorkspaceError& Error);
    bool Finish(TArray<uint8>& OutBytes, TArray<FIntPoint>& OutMetadata, TArray<FIntPoint>& OutCaptured, FWorkspaceError& Error);
private:
    bool AddObject(const StateSemantic::FUeAgentCanonicalValue& Object, bool bCaptured, FWorkspaceError& Error);
    bool CopySection(const FMachineBucketView& Old, FIntPoint Section, bool bCaptured, FWorkspaceError& Error);
    bool Intern(TConstArrayView<uint8> Value, uint32& Index, FWorkspaceError& Error, bool bHashSlot = false);
    bool CommitField(const TCHAR* Name, FWorkspaceError& Error);
    FCbWriter FieldWriter;
    TArray<uint8> FieldBytes;
    int32 NextSlot = 0;
    bool bWritingCapture = false;
    const FString Path;
    const TOptional<FString> PropertyWorld;
    const uint8 Version;
    int32 CompactHashCount = 0;
    TArray<uint8> Values, Records;
    TArray<int32> ValueStarts, SectionStarts;
    TMultiMap<uint32, int32> HashToValue;
};
}
