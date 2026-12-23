#include "Core/HjsonWorkspace/UeAgentMachineBucket.h"
#include "Core/HjsonWorkspace/UeAgentHjsonProjection.h"

#include "Core/HjsonWorkspace/UeAgentSemanticLayout.h"
#include "Core/HjsonWorkspace/UeAgentWorkspacePublication.h"
#include "Misc/Crc.h"
#include "Serialization/CompactBinary.h"
#include "Serialization/CompactBinaryValidation.h"
#include "Serialization/CompactBinaryWriter.h"
#include "Utilities/UeAgentStructuredHjsonFormatter.h"

namespace UE::UAI::HjsonWorkspace
{
using namespace StateSemantic;
bool IsMachineBucketPath(const FString& Path)
{
    constexpr TCHAR Prefix[] = TEXT(".uai/records/");
    if (!Path.StartsWith(Prefix, ESearchCase::CaseSensitive) || !Path.EndsWith(TEXT(".uair"), ESearchCase::CaseSensitive)) return false;
    const int32 Start = UE_ARRAY_COUNT(Prefix)-1, Digits = Path.Len()-Start-5;
    const FStringView Scope = FStringView(Path).Mid(Start, Digits);
    if (Scope.Contains(TEXT("/")) || Scope.EndsWith(TEXT(".hjson"), ESearchCase::CaseSensitive)) {
        int32 Segment = 0;
        for (int32 I = 0; I <= Scope.Len(); ++I) {
            if (I == Scope.Len() || Scope[I] == TEXT('/')) {
                const auto Part = Scope.Mid(Segment, I - Segment);
                if (Part.IsEmpty() || Part == TEXT(".") || Part == TEXT("..")) return false;
                Segment = I + 1;
            } else if (Scope[I] < TEXT(' ') || FCString::Strchr(TEXT("\\:*?\"<>|"), Scope[I])) return false;
        }
        return true;
    }
    if (Digits != 64 && Digits != 2) return false;
    for (int32 I = Start; I < Start+Digits; ++I)
        if (!((Path[I] >= '0' && Path[I] <= '9') || (Path[I] >= 'a' && Path[I] <= 'f'))) return false;
    return true;
}
FString MachineInventoryPath(const FString& Path)
{
    constexpr TCHAR Prefix[] = TEXT(".uai/baselines/");
    return Path.StartsWith(Prefix, ESearchCase::CaseSensitive)
        ? TEXT(".uai/inventory/") + Path.Mid(UE_ARRAY_COUNT(Prefix)-1) : Path;
}
FString MachineBaselinePath(const FString& Path)
{
    constexpr TCHAR Prefix[] = TEXT(".uai/inventory/");
    return Path.StartsWith(Prefix, ESearchCase::CaseSensitive)
        ? TEXT(".uai/baselines/") + Path.Mid(UE_ARRAY_COUNT(Prefix)-1) : Path;
}
namespace
{
constexpr uint32 Magic = 0x31424d55; // UMB1, little endian
constexpr uint32 CompactMagic = 0x32424d55; // UMB2
constexpr int32 HeaderBytes = 12;
constexpr const TCHAR* MetaFields[] = {
    TEXT("content_files"), TEXT("content_hash"), TEXT("document_path"), TEXT("edit_hash"), TEXT("logical_path"),
    TEXT("public_ref"), TEXT("unit_id"), TEXT("unit_kind"), TEXT("unit_pointer")};
constexpr const TCHAR* CaptureFields[] = {
    TEXT("captured_definition"), TEXT("captured_type"), TEXT("captured_values"), TEXT("category_path"),
    TEXT("dependency_refs"), TEXT("field_set_ref"), TEXT("item_refs"), TEXT("layout_ref"), TEXT("ordering_ref"),
    TEXT("owner_ref"), TEXT("profile_visibility"), TEXT("relation_refs"), TEXT("role"), TEXT("semantic_type_ref"),
    TEXT("source_provenance"), TEXT("target_identity_key"), TEXT("target_key_parts")};

TConstArrayView<const TCHAR*> FieldNames(bool bCaptured)
{
    if (bCaptured) return MakeArrayView(CaptureFields);
    return MakeArrayView(MetaFields);
}

bool Invalid(FWorkspaceError& Error, const FString& Path, const TCHAR* Reason)
{
    Error.SetSourceFailure(TEXT("workspace_machine_record_invalid"), Reason, Path); return false;
}

uint32 Word(TConstArrayView<uint8> Bytes, int32 Pos)
{
    return uint32(Bytes[Pos]) | (uint32(Bytes[Pos+1]) << 8) | (uint32(Bytes[Pos+2]) << 16) | (uint32(Bytes[Pos+3]) << 24);
}
void AddWord(TArray<uint8>& Bytes, uint32 Value)
{
    Bytes.Add(uint8(Value)); Bytes.Add(uint8(Value >> 8)); Bytes.Add(uint8(Value >> 16)); Bytes.Add(uint8(Value >> 24));
}

uint32 ReadWidth(TConstArrayView<uint8> Data, int32 Pos, int32 Width)
{
    uint32 Value = Data[Pos];
    if (Width > 1) Value |= uint32(Data[Pos+1]) << 8;
    if (Width > 2) Value |= uint32(Data[Pos+2]) << 16;
    if (Width > 3) Value |= uint32(Data[Pos+3]) << 24;
    return Value;
}
void AppendWidth(TArray<uint8>& Data, uint32 Value, int32 Width)
{
    Data.Add(uint8(Value));
    if (Width > 1) Data.Add(uint8(Value >> 8));
    if (Width > 2) Data.Add(uint8(Value >> 16));
    if (Width > 3) Data.Add(uint8(Value >> 24));
}
int32 AtomIndexWidth(int32 Count) { return Count <= 256 ? 1 : Count <= 65536 ? 2 : 4; }
int32 OffsetSize(int64 Size) { return Size <= 0xffff ? 2 : Size <= 0xffffff ? 3 : 4; }
constexpr int32 MaskWidth(bool bCaptured)
{
    return bCaptured ? (UE_ARRAY_COUNT(CaptureFields)+7)/8 : (UE_ARRAY_COUNT(MetaFields)+7)/8;
}
bool DigestSlot(const TCHAR* Field)
{
    return FCString::Strcmp(Field, TEXT("content_hash")) == 0 || FCString::Strcmp(Field, TEXT("edit_hash")) == 0;
}
constexpr uint8 DigestTextHeader[] = {uint8(ECbFieldType::String), 71,'s','h','a','2','5','6',':'};
constexpr uint8 DigestBinaryTag = uint8(ECbFieldType::Binary);
constexpr int32 TextDigestSize = sizeof(DigestTextHeader) + 64, BinaryDigestSize = 34;
int32 LowerNibble(uint8 Ch)
{
    if (Ch >= '0' && Ch <= '9') return Ch-'0';
    if (Ch >= 'a' && Ch <= 'f') return Ch-'a'+10;
    return -1;
}
bool CanPackDigest(TConstArrayView<uint8> Text)
{
    if (Text.Num() != TextDigestSize || FMemory::Memcmp(Text.GetData(), DigestTextHeader, sizeof(DigestTextHeader))) return false;
    for (int32 I = sizeof(DigestTextHeader); I < TextDigestSize; ++I) if (LowerNibble(Text[I]) < 0) return false;
    return true;
}
bool IsPackedDigest(TConstArrayView<uint8> Data)
{
    return Data.Num() == BinaryDigestSize && Data[0] == DigestBinaryTag && Data[1] == 32;
}
void ExpandDigest(TConstArrayView<uint8> Digest, uint8 (&Out)[TextDigestSize])
{
    static constexpr uint8 Hex[] = "0123456789abcdef";
    FMemory::Memcpy(Out, DigestTextHeader, sizeof(DigestTextHeader));
    for (int32 I = 0; I < 32; ++I) {
        const uint8 Byte = Digest[I+2]; Out[sizeof(DigestTextHeader)+2*I] = Hex[Byte >> 4]; Out[sizeof(DigestTextHeader)+2*I+1] = Hex[Byte & 15];
    }
}
// Negative starts mark deduplicated, validated digest strings used exclusively by hash fields.
int32 RawStart(int32 Start) { return Start < 0 ? ~Start : Start; }

// Compact Binary object names must be nonempty. Escape only the empty key and
// a literal leading exclamation mark. Embedded NULs keep their explicit length.
void Name(FCbWriter& Writer, const FString& Key)
{
    const FString Escaped = Key.IsEmpty() || Key[0] == TEXT('!') ? TEXT("!") + Key : Key;
    const FTCHARToUTF8 Utf8(*Escaped, Escaped.Len());
    Writer.SetName(FUtf8StringView(reinterpret_cast<const UTF8CHAR*>(Utf8.Get()), Utf8.Length()));
}

void WriteText(FCbWriter& Writer, const FString& Value)
{
    const FTCHARToUTF8 Utf8(*Value, Value.Len());
    Writer.AddString(FUtf8StringView(reinterpret_cast<const UTF8CHAR*>(Utf8.Get()), Utf8.Length()));
}

bool SaveAtom(FCbWriter& Writer, TArray<uint8>& Output, const FString& Path, FWorkspaceError& Error)
{
    const uint64 Size = Writer.GetSaveSize();
    if (Size == 0 || Size > MAX_int32) return Invalid(Error, Path, TEXT("Compact field exceeds the file byte address space."));
    Output.SetNumUninitialized(static_cast<int32>(Size), EAllowShrinking::No);
    Writer.Save(MakeMemoryView(Output.GetData(), Output.Num()));
    return true;
}

enum class EFixedMachineAtom { Null, False, True, EmptyArray, EmptyObject, LiteralFalse, LiteralTrue };

template <EFixedMachineAtom Shape>
TConstArrayView<uint8> FixedMachineAtom(const FUeAgentCanonicalValue& Value, const FString& Path)
{
    // Each shape has exactly one encoding. The original writer supplies the
    // constant on its first use, without retaining the input or its path.
    static const TArray<uint8> Bytes = [&Value, &Path] {
        TArray<uint8> Encoded;
        FWorkspaceError Error;
        if (!FMachineBucketWriter::EncodeValue(Value, Path, Encoded, Error)) Encoded.Reset();
        return Encoded;
    }();
    return MakeArrayView(Bytes);
}

TConstArrayView<uint8> FindFixedMachineAtom(const FUeAgentCanonicalValue& Value, const FString& Path)
{
    switch (Value.GetKind()) {
    case EUeAgentValueKind::Null:
        return FixedMachineAtom<EFixedMachineAtom::Null>(Value, Path);
    case EUeAgentValueKind::Boolean:
        return Value.GetBoolean() ? FixedMachineAtom<EFixedMachineAtom::True>(Value, Path)
                                  : FixedMachineAtom<EFixedMachineAtom::False>(Value, Path);
    case EUeAgentValueKind::Array:
        if (Value.GetArrayItems().IsEmpty()) return FixedMachineAtom<EFixedMachineAtom::EmptyArray>(Value, Path);
        break;
    case EUeAgentValueKind::Object: {
        const auto& Fields = Value.GetObjectItems();
        if (Fields.IsEmpty()) return FixedMachineAtom<EFixedMachineAtom::EmptyObject>(Value, Path);
        static constexpr TCHAR Literal[] = TEXT("literal");
        static constexpr int32 LiteralLength = UE_ARRAY_COUNT(Literal) - 1;
        if (Fields.Num() == 1 && Fields[0].Value->GetKind() == EUeAgentValueKind::Boolean) {
            const FString& Key = Fields[0].Key;
            if (Key.Len() == LiteralLength && FMemory::Memcmp(*Key, Literal, LiteralLength * sizeof(TCHAR)) == 0)
                return Fields[0].Value->GetBoolean() ? FixedMachineAtom<EFixedMachineAtom::LiteralTrue>(Value, Path)
                                                     : FixedMachineAtom<EFixedMachineAtom::LiteralFalse>(Value, Path);
        }
        break;
    }
    default: break;
    }
    return {};
}

template <typename FIntern>
bool CommitMachineField(const TCHAR* Name, bool bCaptured, int32& NextSlot, const TArray<int32>& SectionStarts,
    TArray<uint8>& Records, const FString& Path, FWorkspaceError& Error, FIntern&& InternField)
{
    const auto Names = FieldNames(bCaptured);
    while (Names.IsValidIndex(NextSlot) && FCString::Strcmp(Names[NextSlot], Name) < 0) ++NextSlot;
    if (!Names.IsValidIndex(NextSlot) || FCString::Strcmp(Names[NextSlot], Name) != 0)
        return Invalid(Error, Path, TEXT("An unknown or unordered field cannot be omitted from a machine record."));
    if (Records.Num() > MAX_int32 - 4) return Invalid(Error, Path, TEXT("Machine record directory exceeds byte addressing."));
    uint32 Id;
    if (!InternField(Id)) return false;
    Records[SectionStarts.Last() + NextSlot / 8] |= uint8(1u << (NextSlot % 8));
    ++NextSlot;
    AddWord(Records, Id);
    return true;
}

}

bool FMachineBucketWriter::EncodeValue(const FUeAgentCanonicalValue& Root, const FString& Path, TArray<uint8>& Output, FWorkspaceError& Error)
{
    FCbWriter Writer;
    struct FVisit { const FUeAgentCanonicalValue* Node; int32 Next = INDEX_NONE; };
    TArray<FVisit, TInlineAllocator<16>> Stack; Stack.Add({&Root});
    while (!Stack.IsEmpty()) {
        FVisit& Visit = Stack.Last(); const auto& Value = *Visit.Node;
        const auto Kind = Value.GetKind();
        if (Kind == EUeAgentValueKind::Object || Kind == EUeAgentValueKind::Array) {
            const bool bObject = Kind == EUeAgentValueKind::Object;
            if (Visit.Next == INDEX_NONE) {
                if (bObject) Writer.BeginObject(); else Writer.BeginArray();
                Visit.Next = 0;
            }
            if (Visit.Next == (bObject ? Value.GetObjectItems().Num() : Value.GetArrayItems().Num())) {
                if (bObject) Writer.EndObject(); else Writer.EndArray();
                Stack.Pop(EAllowShrinking::No); continue;
            }
            const int32 Index = Visit.Next++;
            if (bObject) {
                const auto& Field = Value.GetObjectItems()[Index]; Name(Writer, Field.Key); Stack.Add({&Field.Value.Get()});
            } else Stack.Add({&Value.GetArrayItems()[Index].Get()});
            continue;
        }
        switch (Kind) {
        case EUeAgentValueKind::Null: Writer.AddNull(); break;
        case EUeAgentValueKind::Boolean: Writer.AddBool(Value.GetBoolean()); break;
        case EUeAgentValueKind::String: {
            WriteText(Writer, Value.GetText()); break;
        }
        case EUeAgentValueKind::Integer:
        case EUeAgentValueKind::Decimal: {
            const auto& Lexeme = Value.GetLexeme(); const FTCHARToUTF8 Utf8(*Lexeme, Lexeme.Len());
            Writer.AddCustom(Kind == EUeAgentValueKind::Integer ? 1 : 2, MakeMemoryView(Utf8.Get(), Utf8.Length())); break;
        }
        case EUeAgentValueKind::Temporal:
        case EUeAgentValueKind::Spatial: {
            // Preserve the original semantic projection for these domain values.
            // The payload is independently addressable and has no JSON-number conversion.
            static const FString Key(TEXT("value"));
            FUeAgentStructuredHjsonObjectFieldView Field(Key, Value);
            FUeAgentStructuredHjsonObjectView Wrapped; Wrapped.Fields = MakeArrayView(&Field, 1);
            TArray<uint8> Bytes;
            if (!TrySerializeSemanticHjsonObject(Wrapped, Bytes, Error, Path)) return false;
            Writer.AddCustom(3, MakeMemoryView(Bytes.GetData(), Bytes.Num())); break;
        }
        default: return Invalid(Error, Path, TEXT("Unknown canonical value in an immutable machine record."));
        }
        Stack.Pop(EAllowShrinking::No);
    }
    return SaveAtom(Writer, Output, Path, Error);
}

bool FMachineBucketWriter::Intern(TConstArrayView<uint8> Value, uint32& Index, FWorkspaceError& Error, bool bHashSlot)
{
    if (Value.IsEmpty()) return Invalid(Error, Path, TEXT("A machine record field is empty."));
    const uint32 Hash = FCrc::MemCrc32(Value.GetData(), Value.Num());
    for (auto It = HashToValue.CreateConstKeyIterator(Hash); It; ++It) {
        const int32 Id = It.Value(); const int32 Begin = RawStart(ValueStarts[Id]);
        const int32 End = ValueStarts.IsValidIndex(Id + 1) ? RawStart(ValueStarts[Id + 1]) : Values.Num();
        if (End - Begin == Value.Num() && FMemory::Memcmp(Values.GetData() + Begin, Value.GetData(), Value.Num()) == 0) {
            if (!bHashSlot && ValueStarts[Id] < 0) { ValueStarts[Id] = Begin; --CompactHashCount; }
            Index = Id; return true;
        }
    }
    if (Value.Num() > MAX_int32 - Values.Num() || ValueStarts.Num() >= MAX_int32/4)
        return Invalid(Error, Path, TEXT("Machine field storage exceeds the file byte address space."));
    const bool bPack = Version == 2 && bHashSlot && CanPackDigest(Value);
    Index = ValueStarts.Add(bPack ? ~Values.Num() : Values.Num());
    if (bPack) ++CompactHashCount;
    HashToValue.Add(Hash, Index); Values.Append(Value.GetData(), Value.Num()); return true;
}

bool FMachineBucketWriter::BeginFields(bool bCaptured, FWorkspaceError& Error)
{
    if (Records.Num() > MAX_int32 - 4) return Invalid(Error, Path, TEXT("Machine record directory exceeds byte addressing."));
    SectionStarts.Add(Records.Num());
    AddWord(Records, 0);
    bWritingCapture = bCaptured;
    NextSlot = 0;
    return true;
}

bool FMachineBucketWriter::CommitField(const TCHAR* Name, FWorkspaceError& Error)
{
    return CommitMachineField(Name, bWritingCapture, NextSlot, SectionStarts, Records, Path, Error,
        [&](uint32& Id) { return Intern(FieldBytes, Id, Error, Version == 2 && !bWritingCapture && DigestSlot(Name)); });
}

bool FMachineBucketWriter::StringField(const TCHAR* Name, const FString& Value, FWorkspaceError& Error)
{
    FieldWriter.Reset();
    WriteText(FieldWriter, Value);
    return SaveAtom(FieldWriter, FieldBytes, Path, Error) && CommitField(Name, Error);
}

bool FMachineBucketWriter::StringsField(const TCHAR* Name, const TArray<FString>& Value, FWorkspaceError& Error)
{
    FieldWriter.Reset();
    FieldWriter.BeginArray();
    for (const FString& Text : Value) WriteText(FieldWriter, Text);
    FieldWriter.EndArray();
    return SaveAtom(FieldWriter, FieldBytes, Path, Error) && CommitField(Name, Error);
}

bool FMachineBucketWriter::ValueField(const TCHAR* Name, const FUeAgentCanonicalValue& Value, FWorkspaceError& Error)
{
    const auto Fixed = FindFixedMachineAtom(Value, Path);
    if (!Fixed.IsEmpty())
        return CommitMachineField(Name, bWritingCapture, NextSlot, SectionStarts, Records, Path, Error,
            [&](uint32& Id) { return Intern(Fixed, Id, Error); });
    return EncodeValue(Value, Path, FieldBytes, Error) && CommitField(Name, Error);
}

bool FMachineBucketWriter::TargetIdentityField(const FString& Value, const FString& Type, const FString& FieldSet, FWorkspaceError& Error)
{
    FString Parts;
    return PropertyWorld.IsSet() && TryEncodeLevelPropertyKey(Value, Type, FieldSet, PropertyWorld.GetValue(), Parts)
        ? StringField(TEXT("target_key_parts"), Parts, Error) : StringField(TEXT("target_identity_key"), Value, Error);
}

bool FMachineBucketWriter::AddObject(const FUeAgentCanonicalValue& Object, bool bCaptured, FWorkspaceError& Error)
{
    if (Object.GetKind() != EUeAgentValueKind::Object) return Invalid(Error, Path, TEXT("A machine record must contain an object."));
    const auto Names = FieldNames(bCaptured); uint32 Mask = 0;
    TArray<uint32, TInlineAllocator<16>> Indices; TArray<uint8> Encoded;
    // Canonical objects and the fixed ABI names are both exact-case ordinal sorted.
    int32 Slot = 0;
    const FString *Type = nullptr, *FieldSet = nullptr;
    for (const auto& Field : Object.GetObjectItems()) {
        if (!bCaptured && (Field.Key == TEXT("envelope") || Field.Key == TEXT("envelope_ref") || Field.Key == TEXT("envelope_span"))) continue;
        while (Slot < Names.Num() && Field.Key.Compare(Names[Slot], ESearchCase::CaseSensitive) > 0) ++Slot;
        if (!Names.IsValidIndex(Slot) || !Field.Key.Equals(Names[Slot], ESearchCase::CaseSensitive))
            return Invalid(Error, Path, TEXT("An unknown field cannot be omitted from a machine record."));
        if (bCaptured && Field.Value->GetKind() == EUeAgentValueKind::String) {
            if (Field.Key == TEXT("semantic_type_ref")) Type = &Field.Value->GetText();
            else if (Field.Key == TEXT("field_set_ref")) FieldSet = &Field.Value->GetText();
        }
        FString Parts;
        if (bCaptured && Type && FieldSet && Field.Key == TEXT("target_identity_key")
            && Field.Value->GetKind() == EUeAgentValueKind::String
            && PropertyWorld.IsSet() && TryEncodeLevelPropertyKey(Field.Value->GetText(), *Type, *FieldSet, PropertyWorld.GetValue(), Parts)) {
            ++Slot; // target_key_parts, decoded by the same versioned Level identity owner
            FCbWriter Writer; Writer.AddString(FStringView(Parts)); Encoded.SetNumUninitialized(int32(Writer.GetSaveSize()));
            Writer.Save(MakeMemoryView(Encoded.GetData(),Encoded.Num()));
        } else if (!EncodeValue(*Field.Value, Path, Encoded, Error)) return false;
        uint32 Index;
        if (!Intern(Encoded, Index, Error, Version == 2 && !bCaptured && DigestSlot(Names[Slot]))) return false;
        Mask |= uint32(1) << Slot++; Indices.Add(Index);
    }
    if (Records.Num() > MAX_int32 - 4*(Indices.Num()+1)) return Invalid(Error, Path, TEXT("Machine record directory exceeds byte addressing."));
    SectionStarts.Add(Records.Num()); AddWord(Records, Mask); for (uint32 Id : Indices) AddWord(Records, Id);
    return true;
}

bool FMachineBucketWriter::AddCompleteRow(const FUeAgentCanonicalValue& Row, FWorkspaceError& Error)
{
    const auto* Capture = Row.GetObjectItems().FindByPredicate([](const auto& Field) { return Field.Key == TEXT("envelope"); });
    if (!Capture) return Invalid(Error, Path, TEXT("Missing captured semantic envelope."));
    return AddRow(Row, *Capture->Value, Error);
}

bool FMachineBucketWriter::AddRow(const FUeAgentCanonicalValue& Metadata, const FUeAgentCanonicalValue& Captured, FWorkspaceError& Error)
{
    return AddObject(Metadata, false, Error) && AddObject(Captured, true, Error);
}

bool FMachineBucketWriter::CopySection(const FMachineBucketView& Old, FIntPoint Section, bool bCaptured, FWorkspaceError& Error)
{
    const auto Names = FieldNames(bCaptured); uint32 Mask = 0;
    TArray<uint32, TInlineAllocator<16>> Indices;
    if (!Old.Visit(Section, bCaptured, [&](const TCHAR* Key, TConstArrayView<uint8> Bytes, FIntPoint) {
        const int32 Slot = Names.IndexOfByPredicate([&](const TCHAR* Name) { return Name == Key; });
        uint32 Index;
        if (Slot == INDEX_NONE) return false;
        const bool bHash = Version == 2 && !bCaptured && DigestSlot(Key);
        if (Bytes[0] == DigestBinaryTag) {
            if (!bHash || !IsPackedDigest(Bytes)) return Invalid(Error, Path, TEXT("Unexpected packed field in retained machine row."));
            uint8 Text[TextDigestSize]; ExpandDigest(Bytes, Text);
            if (!Intern(Text, Index, Error, true)) return false;
        } else if (!Intern(Bytes, Index, Error, bHash)) return false;
        Mask |= uint32(1) << Slot; Indices.Add(Index); return true;
    }, Error)) return false;
    if (Records.Num() > MAX_int32 - 4*(Indices.Num()+1)) return Invalid(Error, Path, TEXT("Machine record directory exceeds byte addressing."));
    SectionStarts.Add(Records.Num()); AddWord(Records, Mask); for (uint32 Id : Indices) AddWord(Records, Id);
    return true;
}

bool FMachineBucketWriter::CopyRow(const FMachineBucketView& Old, FIntPoint Metadata, FIntPoint Captured, FWorkspaceError& Error)
{
    if (Old.GetVersion() != Version) return Invalid(Error, Path, TEXT("Cannot copy a row across machine record versions."));
    if (Metadata.Y != Captured.X) return Invalid(Error, Path, TEXT("Metadata and captured sections belong to different compact records."));
    return CopySection(Old, Metadata, false, Error) && CopySection(Old, Captured, true, Error);
}

bool FMachineBucketWriter::Finish(TArray<uint8>& Bytes, TArray<FIntPoint>& Metadata, TArray<FIntPoint>& Captured, FWorkspaceError& Error)
{
    if ((SectionStarts.Num() & 1) || (Version != 1 && Version != 2))
        return Invalid(Error, Path, TEXT("Incomplete or unsupported machine record file."));
    const bool Compact = Version == 2;
    const int32 Count = SectionStarts.Num()/2, Atoms = ValueStarts.Num();
    const int32 IndexWidth = Compact ? AtomIndexWidth(Atoms) : 4;
    const int32 MetaMask = Compact ? MaskWidth(false) : 4, CaptureMask = Compact ? MaskWidth(true) : 4;
    auto RecordPosition = [&](int32 SectionIndex) -> int64 {
        const int32 Raw = SectionIndex == SectionStarts.Num() ? Records.Num() : SectionStarts[SectionIndex];
        return int64(SectionIndex/2)*(MetaMask+CaptureMask)+(SectionIndex%2)*MetaMask
            + int64(Raw/4-SectionIndex)*IndexWidth;
    };
    const int64 RecordSize = RecordPosition(SectionStarts.Num());
    const int64 ValueSize = Values.Num() - int64(CompactHashCount)*(TextDigestSize-BinaryDigestSize);
    const int64 TableEntries = (Compact ? Count : SectionStarts.Num()) + int64(Atoms) + 2;
    int32 Width = Compact ? 2 : 4;
    auto FileSize = [&](int32 W) { return HeaderBytes + W*TableEntries + RecordSize + ValueSize; };
    if (Compact && FileSize(Width) > 0xffff) Width = 3;
    if (Compact && FileSize(Width) > 0xffffff) Width = 4;
    if (FileSize(Width) > MAX_int32) return Invalid(Error, Path, TEXT("Oversized machine record file."));
    const int32 RecordsAt = int32(HeaderBytes + Width*TableEntries), ValuesAt = int32(RecordsAt + RecordSize);
    const int32 End = int32(FileSize(Width));
    Bytes.Reset(End); Metadata.Reset(Count); Captured.Reset(Count);
    AddWord(Bytes, Compact ? CompactMagic : Magic); AddWord(Bytes, Count); AddWord(Bytes, Atoms);
    for (int32 I = 0; I < SectionStarts.Num(); I += 2) {
        const int32 Start = RecordsAt+int32(RecordPosition(I)), Split = RecordsAt+int32(RecordPosition(I+1));
        AppendWidth(Bytes, Start, Width);
        if (!Compact) AppendWidth(Bytes, Split, Width);
        Metadata.Emplace(Start,Split); Captured.Emplace(Split,RecordsAt+int32(RecordPosition(I+2)));
    }
    AppendWidth(Bytes, ValuesAt, Width);
    int32 Saved = 0;
    for (int32 Pos : ValueStarts) {
        AppendWidth(Bytes, ValuesAt + (RawStart(Pos) - Saved), Width);
        if (Pos < 0) Saved += TextDigestSize-BinaryDigestSize;
    }
    AppendWidth(Bytes, End, Width);
    if (!Compact) { Bytes.Append(Records); Bytes.Append(Values); return true; }
    for (int32 I = 0; I < SectionStarts.Num(); ++I) {
        const int32 Begin = SectionStarts[I], Stop = SectionStarts.IsValidIndex(I+1) ? SectionStarts[I+1] : Records.Num();
        AppendWidth(Bytes, Word(Records,Begin), I%2 ? CaptureMask : MetaMask);
        for (int32 Pos = Begin+4; Pos < Stop; Pos += 4) AppendWidth(Bytes,Word(Records,Pos),IndexWidth);
    }
    int32 Unchanged = 0;
    for (int32 Marked : ValueStarts) {
        if (Marked >= 0) continue;
        const int32 Start = RawStart(Marked);
        Bytes.Append(Values.GetData()+Unchanged, Start-Unchanged);
        Bytes.Add(DigestBinaryTag); Bytes.Add(32);
        const uint8* Hex = Values.GetData()+Start+sizeof(DigestTextHeader);
        for (int32 I = 0; I < 64; I += 2) Bytes.Add(uint8((LowerNibble(Hex[I]) << 4) | LowerNibble(Hex[I+1])));
        Unchanged = Start + TextDigestSize;
    }
    if (Unchanged < Values.Num()) Bytes.Append(Values.GetData()+Unchanged,Values.Num()-Unchanged);
    return true;
}

bool FMachineBucketView::Open(TConstArrayView<uint8> Bytes, const FString& SourcePath, FWorkspaceError& Error,
    bool bVerifyAllOffsets, uint8 ExpectedVersion)
{
    Data = {}; Rows = 0; Atoms = 0; Version = 0; Path = SourcePath;
    if (Bytes.Num() < HeaderBytes) return Invalid(Error, Path, TEXT("Missing compact machine file header."));
    const uint32 Tag = Word(Bytes,0);
    const uint8 Actual = Tag == Magic ? 1 : Tag == CompactMagic ? 2 : 0;
    if (!Actual || (ExpectedVersion && Actual != ExpectedVersion))
        return Invalid(Error, Path, TEXT("Unknown machine file version or mismatch with the publication schema."));
    const uint32 Count = Word(Bytes,4), ValueCount = Word(Bytes,8);
    const int32 Width = Actual == 2 ? OffsetSize(Bytes.Num()) : 4;
    const int64 Second = HeaderBytes + ((Actual == 2 ? int64(Count) : 2ll*Count)+1)*Width;
    const int64 Begin = Second + (int64(ValueCount)+1)*Width;
    if (Begin > Bytes.Num() || ReadWidth(Bytes,HeaderBytes,Width) != Begin ||
        ReadWidth(Bytes,int32(Second)-Width,Width) != ReadWidth(Bytes,int32(Second),Width) ||
        ReadWidth(Bytes,int32(Begin)-Width,Width) != Bytes.Num())
        return Invalid(Error,Path,TEXT("Invalid physical offset table in compact machine file."));
    const uint32 ValueStart = ReadWidth(Bytes,int32(Second),Width);
    if (ValueStart < Begin || ValueStart > uint32(Bytes.Num())) return Invalid(Error,Path,TEXT("Invalid compact value table start."));
    if (bVerifyAllOffsets) {
        for (int32 Pos = HeaderBytes; Pos < Second-Width; Pos += Width) {
            if (ReadWidth(Bytes,Pos+Width,Width) <= ReadWidth(Bytes,Pos,Width)) return Invalid(Error,Path,TEXT("Nonascending compact row positions."));
        }
        for (int32 Pos = int32(Second); Pos < Begin-Width; Pos += Width) {
            if (ReadWidth(Bytes,Pos+Width,Width) <= ReadWidth(Bytes,Pos,Width)) return Invalid(Error,Path,TEXT("Nonascending compact field positions."));
        }
    }
    Data = Bytes; Rows = int32(Count); Atoms = int32(ValueCount); Version = Actual;
    OffsetWidth = uint8(Width); IndexWidth = uint8(Actual == 2 ? AtomIndexWidth(Atoms) : 4);
    RowTable = HeaderBytes; AtomTable = int32(Second);
    return true;
}

FIntPoint FMachineBucketView::Section(int32 Ordinal, bool bCaptured) const
{
    if (Ordinal < 0 || Ordinal >= Rows) return {-1,-1};
    if (Version == 1) {
        const int32 Pos = RowTable + (2*Ordinal + int32(bCaptured))*4;
        return {int32(Word(Data,Pos)),int32(Word(Data,Pos+4))};
    }
    const int32 Pos = RowTable+Ordinal*OffsetWidth;
    const uint32 Start = ReadWidth(Data,Pos,OffsetWidth), End = ReadWidth(Data,Pos+OffsetWidth,OffsetWidth);
    if (Start < ReadWidth(Data,RowTable,OffsetWidth) || End > ReadWidth(Data,AtomTable,OffsetWidth)
        || int64(Start)+MaskWidth(false)+MaskWidth(true) > End) return {-1,-1};
    const uint32 Mask = ReadWidth(Data,int32(Start),MaskWidth(false));
    const int64 Split = int64(Start)+MaskWidth(false)+int64(FMath::CountBits(Mask))*IndexWidth;
    if ((Mask >> UE_ARRAY_COUNT(MetaFields)) != 0 || Split+MaskWidth(true) > End) return {-1,-1};
    return bCaptured ? FIntPoint(int32(Split),int32(End)) : FIntPoint(int32(Start),int32(Split));
}

bool FMachineBucketView::Visit(FIntPoint Range, bool bCaptured,
    TFunctionRef<bool(const TCHAR*, TConstArrayView<uint8>, FIntPoint)> Visitor, FWorkspaceError& Error) const
{
    const int32 MaskBytes = Version == 2 ? MaskWidth(bCaptured) : 4;
    if (Data.IsEmpty() || Range.X < int32(ReadWidth(Data,RowTable,OffsetWidth)) || Range.Y > int32(ReadWidth(Data,AtomTable,OffsetWidth)) ||
        int64(Range.X)+MaskBytes > Range.Y) return Invalid(Error, Path, TEXT("Machine row is outside the accepted record directory."));
    int32 First = 0, Last = Rows;
    while (First < Last) {
        const int32 Mid = First + (Last-First)/2;
        if (Section(Mid,bCaptured).X < Range.X) First = Mid+1; else Last = Mid;
    }
    if (First == Rows || Section(First,bCaptured) != Range)
        return Invalid(Error, Path, TEXT("Machine row span does not address the requested kind of section."));
    const auto Names = FieldNames(bCaptured); const uint32 Mask = ReadWidth(Data,Range.X,MaskBytes);
    if ((Mask >> Names.Num()) != 0 || int64(Range.X)+MaskBytes+int64(IndexWidth)*FMath::CountBits(Mask) != Range.Y)
        return Invalid(Error, Path, TEXT("Invalid presence mask or size in compact machine row."));
    int32 Pos = Range.X+MaskBytes;
    for (int32 Field = 0; Field < Names.Num(); ++Field) {
        if (!(Mask & (uint32(1) << Field))) continue;
        const uint32 Id = ReadWidth(Data,Pos,IndexWidth); Pos += IndexWidth;
        if (Id >= uint32(Atoms)) return Invalid(Error, Path, TEXT("Machine field index is outside its value table."));
        const int32 At = AtomTable + int32(Id)*OffsetWidth;
        const uint32 Begin = ReadWidth(Data,At,OffsetWidth), End = ReadWidth(Data,At+OffsetWidth,OffsetWidth);
        if (Begin < ReadWidth(Data,AtomTable,OffsetWidth) || End > uint32(Data.Num()) || End <= Begin)
            return Invalid(Error, Path, TEXT("Machine field is outside the accepted value bytes."));
        if (!Visitor(Names[Field], Data.Slice(int32(Begin), int32(End-Begin)), {int32(Begin),int32(End)})) return false;
    }
    return true;
}

namespace
{
bool DecodeText(FMemoryView View, FString& Out)
{
    if (View.GetSize() > MAX_int32) return false;
    if (View.IsEmpty()) { Out.Reset(); return true; }
    const auto* Utf8 = static_cast<const UTF8CHAR*>(View.GetData());
    const auto Converted = StringCast<TCHAR>(Utf8, int32(View.GetSize()));
    Out = FString(Converted.Length(), Converted.Get());
    const FTCHARToUTF8 RoundTrip(*Out, Out.Len());
    return RoundTrip.Length() == View.GetSize() && FMemory::Memcmp(RoundTrip.Get(), Utf8, View.GetSize()) == 0;
}

bool DecodeAtom(TConstArrayView<uint8> Bytes, FSourceProvenance Source, FUeAgentResourceTracker& Resources,
    FHjsonNodePtr& Out, FWorkspaceError& Error, TFunctionRef<bool(const FString&, const FString&)>* Include, bool bAllowRootDigest)
{
    const auto View = MakeMemoryView(Bytes.GetData(), Bytes.Num());
    if (ValidateCompactBinary(View, ECbValidateMode::Default | ECbValidateMode::Names | ECbValidateMode::Padding) != ECbValidateError::None)
        return Invalid(Error, Source.GetSourceUnit(), TEXT("Invalid compact field bytes."));
    struct FEntry
    {
        FCbFieldView Field;
        FSourceProvenance Origin;
        FCbFieldViewIterator Children;
        TArray<FHjsonNodeRef> Items;
        TArray<TPair<FString,FHjsonNodeRef>> Members;
        bool bStarted = false;
        int32 ChildIndex = 0;
        FEntry(FCbFieldView InField, FSourceProvenance InOrigin) : Field(InField), Origin(MoveTemp(InOrigin)) {}
    };
    TArray<FEntry,TInlineAllocator<12>> Stack;
    Stack.Emplace(FCbFieldView(Bytes.GetData()), MoveTemp(Source));
    while (!Stack.IsEmpty()) {
        auto& E = Stack.Last(); const bool bContainer = E.Field.IsArray() || E.Field.IsObject();
        if (!E.bStarted) {
            ContextResource::FUeAgentResourceChargeError Charge;
            if (Resources.CollectsUsage() && !Resources.TryChargeMany({
                {ContextResource::EUeAgentResourceDimension::Nodes, 1},
                {ContextResource::EUeAgentResourceDimension::EstimatedMemoryBytes, sizeof(FHjsonNode)}
            }, E.Origin.GetSourceUnit(), Charge)) { Error.SetFailure(Charge); return false; }
            E.bStarted = true;
            if (bContainer) E.Children = E.Field.CreateViewIterator();
        }
        if (bContainer && E.Children) {
            FCbFieldView Child = *E.Children; ++E.Children;
            FString Key;
            if (E.Field.IsObject()) {
                const auto NameView = Child.GetName();
                if (!DecodeText(MakeMemoryView(NameView.GetData(),NameView.Len()), Key))
                    return Invalid(Error, E.Origin.GetSourceUnit(), TEXT("Invalid compact field name encoding."));
                if (Key.StartsWith(TEXT("!"), ESearchCase::CaseSensitive)) {
                    if (Key.Len() > 1 && Key[1] != TEXT('!')) return Invalid(Error, E.Origin.GetSourceUnit(), TEXT("Invalid escaped compact field name."));
                    Key.RightChopInline(1,EAllowShrinking::No);
                }
            } else Key = FString::FromInt(E.ChildIndex++);
            int64 Begin = E.Origin.GetByteStart(), End = E.Origin.GetByteEnd();
            FMemoryView ChildBytes;
            if (Child.TryGetView(ChildBytes)) {
                Begin = Stack[0].Origin.GetByteStart() + (static_cast<const uint8*>(ChildBytes.GetData()) - Bytes.GetData());
                End = Begin + int64(ChildBytes.GetSize());
            }
            FSourceProvenance ChildOrigin(E.Origin.GetSourceUnitBacking(), E.Origin.GetJsonPointer() + TEXT("/") + EscapeJsonPointerSegment(Key),
                0, 0, Begin, End, Key);
            if (Include && !(*Include)(ChildOrigin.GetJsonPointer(), Key)) continue;
            Stack.Emplace(Child, MoveTemp(ChildOrigin)); continue;
        }
        FString Lexeme, Text; bool bBoolean = false; FHjsonNodePtr Built; EHjsonNodeKind Kind;
        if (E.Field.IsNull()) Kind = EHjsonNodeKind::Null;
        else if (E.Field.IsBool()) { Kind = EHjsonNodeKind::Boolean; bBoolean = E.Field.AsBool(); }
        else if (bAllowRootDigest && Stack.Num() == 1 && IsPackedDigest(Bytes)) {
            uint8 Encoded[TextDigestSize]; ExpandDigest(Bytes, Encoded);
            if (!DecodeText(MakeMemoryView(Encoded+2,TextDigestSize-2),Text)) return Invalid(Error,E.Origin.GetSourceUnit(),TEXT("Invalid packed digest."));
            Kind = EHjsonNodeKind::String;
        } else if (E.Field.IsString()) {
            Kind = EHjsonNodeKind::String; const auto StringView = E.Field.AsString();
            if (!DecodeText(MakeMemoryView(StringView.GetData(),StringView.Len()), Text))
                return Invalid(Error, E.Origin.GetSourceUnit(), TEXT("Invalid compact string encoding."));
        } else if (E.Field.IsObject()) Kind = EHjsonNodeKind::Object;
        else if (E.Field.IsArray()) Kind = EHjsonNodeKind::Array;
        else if (E.Field.IsCustomById()) {
            const auto Custom = E.Field.AsCustomById();
            if (Custom.Id == 1 || Custom.Id == 2) {
                FString Normalized;
                if (!DecodeText(Custom.Data, Lexeme) || !TryNormalizeNumberLexeme(Lexeme, Normalized)
                    || (Custom.Id == 1 && !IsIntegralNumberLexeme(Lexeme)))
                    return Invalid(Error, E.Origin.GetSourceUnit(), TEXT("Invalid exact numeric machine field."));
                Kind = Custom.Id == 1 ? EHjsonNodeKind::Integer : EHjsonNodeKind::Decimal;
            } else if (Custom.Id == 3) {
                FString WrappedText;
                if (!DecodeText(Custom.Data, WrappedText)) return Invalid(Error,E.Origin.GetSourceUnit(),TEXT("Invalid typed field encoding."));
                const int64 Start = Stack[0].Origin.GetByteStart() + (static_cast<const uint8*>(Custom.Data.GetData()) - Bytes.GetData());
                const FSourceProvenance Wrapped(E.Origin.GetSourceUnitBacking(), E.Origin.GetJsonPointer(), 0, 0,
                    Start, Start + int64(Custom.Data.GetSize()), E.Origin.GetOriginalKey());
                const TConstArrayView<uint8> Actual(static_cast<const uint8*>(Custom.Data.GetData()), int32(Custom.Data.GetSize()));
                if (!TryConsumeGeneratedHjsonFragment(Actual,Wrapped,Resources,[&](const FHjsonNode& Root,FWorkspaceError& Failure) {
                    const auto& Fields = Root.GetEntries();
                    if (Fields.Num()!=1 || Fields[0].Key!=TEXT("value")) return Invalid(Failure,Wrapped.GetSourceUnit(),TEXT("Invalid typed field projection."));
                    Built=Fields[0].Value; return true;
                },Error)) return false;
                Kind = Built->GetKind();
            } else return Invalid(Error,E.Origin.GetSourceUnit(),TEXT("Unknown compact field type."));
        } else return Invalid(Error,E.Origin.GetSourceUnit(),TEXT("Unexpected compact field type."));
        FString Member = E.Origin.GetOriginalKey();
        if (!Built) Built = MakeShared<FHjsonNode>(Kind, MoveTemp(E.Origin), MoveTemp(Lexeme), MoveTemp(Text), bBoolean, MoveTemp(E.Items), MoveTemp(E.Members));
        Stack.Pop(EAllowShrinking::No);
        if (Stack.IsEmpty()) { Out = MoveTemp(Built); break; }
        if (Stack.Last().Field.IsObject()) Stack.Last().Members.Emplace(MoveTemp(Member),Built.ToSharedRef());
        else Stack.Last().Items.Add(Built.ToSharedRef());
    }
    return Out.IsValid();
}
}

bool FMachineBucketView::ReadObject(FIntPoint Range, bool bCaptured, FUeAgentResourceTracker& Resources,
    FHjsonNodePtr& Out, FWorkspaceError& Error, const FString& Pointer,
    TFunctionRef<bool(const FString&, const FString&)>* Include) const
{
    TArray<TPair<FString,FHjsonNodeRef>> Fields;
    const auto Source = MakeShared<const FString>(Path);
    if (!Visit(Range,bCaptured,[&](const TCHAR* Key, TConstArrayView<uint8> Payload, FIntPoint At) {
        FHjsonNodePtr Value;
        const FString ChildPointer = Pointer + TEXT("/") + Key;
        if (Include && !(*Include)(ChildPointer, Key)) return true;
        if (!DecodeAtom(Payload,FSourceProvenance(Source,ChildPointer,0,0,At.X,At.Y,Key),Resources,Value,Error,Include,Version == 2 && !bCaptured && DigestSlot(Key))) return false;
        Fields.Emplace(Key,Value.ToSharedRef()); return true;
    },Error)) return false;
    Out = MakeShared<FHjsonNode>(EHjsonNodeKind::Object, FSourceProvenance(Source,Pointer,0,0,Range.X,Range.Y,FString()),
        FString(),FString(),false,TArray<FHjsonNodeRef>{},MoveTemp(Fields));
    return true;
}
}
