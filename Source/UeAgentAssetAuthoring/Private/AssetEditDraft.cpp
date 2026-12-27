#include "AssetEditDraft.h"
#include "UObject/PackageFileSummary.h"
#include "Runtime/Launch/Resources/Version.h"
#include "UeAgentJsonFields.h"
#include "AssetEditMerge.h"
#include "UeAgentPublicationRename.h"

#include "Async/ParallelFor.h"
#include "Containers/StringConv.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformFileManager.h"
#include "Hash/Blake3.h"
#include "IO/IoHash.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Serialization/CompactBinary.h"
#include "Serialization/CompactBinaryValidation.h"
#include "Serialization/CompactBinaryWriter.h"
#include "Tasks/Task.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

namespace UE::UAI::AssetEdit
{
	namespace
	{
		const TCHAR* BaselineFile = TEXT(".uai/base.bin");
		const TCHAR* SavedFile = TEXT(".uai/saved.bin");

		bool FileIssue(FIssue& Issue, const TCHAR* Code, const FString& Message)
		{
			Issue.Code = Code;
			Issue.Message = Message;
			return false;
		}

		bool PublishDraft(IPlatformFile& Files, const FString& Stage, const FString& Directory, FIssue& Issue)
		{
			FPublicationRename Move;
			if (Move.Install(Files, Stage, Directory)) return true;
			return FileIssue(Issue, TEXT("draft_publish_failed"), FString::Printf(
				TEXT("Could not publish the completed draft. Attempts=%d source_exists=%d destination_exists=%d platform_error=%u directory=%s"),
				Move.Attempts, Move.bSourceExists, Move.bDestinationExists, Move.PlatformError, *Directory));
		}

		void WriteValue(FCbWriter& Writer, const FJsonValue& Value);

		void WriteObject(FCbWriter& Writer, const FJsonObject& Object)
		{
			Writer.BeginObject();
			for (const auto& Member : Object.Values)
			{
				// Compact Binary requires a nonempty field name. Escape just that case and
				// original keys that already begin with the escape character.
				FString Escaped;
				FStringView Name(*Member.Key, Member.Key.Len());
				if (Name.IsEmpty() || Name[0] == TEXT('!'))
				{
					Escaped.Reserve(Name.Len() + 1);
					Escaped.AppendChar(TEXT('!'));
					Escaped.Append(Name);
					Name = Escaped;
				}
				const FTCHARToUTF8 Utf8(Name.GetData(), Name.Len());
				Writer.SetName(FUtf8StringView(reinterpret_cast<const UTF8CHAR*>(Utf8.Get()), Utf8.Length()));
				WriteValue(Writer, *Member.Value);
			}
			Writer.EndObject();
		}

		void WriteValue(FCbWriter& Writer, const FJsonValue& Value)
		{
			switch (Value.Type)
			{
			case EJson::Object: WriteObject(Writer, *Value.AsObject()); break;
			case EJson::Array:
				Writer.BeginArray();
				for (const auto& Item : Value.AsArray()) WriteValue(Writer, *Item);
				Writer.EndArray();
				break;
			case EJson::String: Writer.AddString(FStringView(Value.AsString())); break;
			case EJson::Number:
				if (Value.PreferStringRepresentation())
				{
					// Preserve the exact numeric literal, including 64-bit integer precision.
					const FString Number = Value.AsString();
					const FTCHARToUTF8 Utf8(*Number);
					Writer.AddBinary(Utf8.Get(), Utf8.Length());
				}
				else Writer.AddFloat(Value.AsNumber());
				break;
			case EJson::Boolean: Writer.AddBool(Value.AsBool()); break;
			default: Writer.AddNull(); break;
			}
		}

		TSharedPtr<FJsonValue> ReadValue(FCbFieldView Field)
		{
			if (Field.IsObject())
			{
				auto Object = MakeShared<FJsonObject>();
				for (auto Member : Field.AsObjectView())
				{
					auto Value = ReadValue(Member);
					if (!Value) return nullptr;
					FString Name(Member.GetName());
					if (Name.StartsWith(TEXT("!"))) Name.RightChopInline(1);
					Object->SetField(Name, MoveTemp(Value));
				}
				return MakeShared<FJsonValueObject>(Object);
			}
			if (Field.IsArray())
			{
				TArray<TSharedPtr<FJsonValue>> Items;
				for (auto Item : Field.AsArrayView())
				{
					auto Value = ReadValue(Item);
					if (!Value) return nullptr;
					Items.Add(MoveTemp(Value));
				}
				return MakeShared<FJsonValueArray>(MoveTemp(Items));
			}
			if (Field.IsString()) return MakeShared<FJsonValueString>(FString(Field.AsString()));
			if (Field.IsBool()) return MakeShared<FJsonValueBoolean>(Field.AsBool());
			if (Field.IsFloat() || Field.IsInteger()) return MakeShared<FJsonValueNumber>(Field.AsDouble());
			if (Field.IsBinary())
			{
				const FMemoryView Data = Field.AsBinaryView();
				if (Data.GetSize() > MAX_int32) return nullptr;
				const FUTF8ToTCHAR Number(static_cast<const ANSICHAR*>(Data.GetData()), static_cast<int32>(Data.GetSize()));
				return MakeShared<FJsonValueNumberString>(FString(Number.Length(), Number.Get()));
			}
			if (Field.IsNull()) return MakeShared<FJsonValueNull>();
			return nullptr;
		}

		bool EncodeBase(const FDraft& Draft, const FObservation& Observation, TArray<uint8>& Bytes)
		{
			FCbWriter Writer;
			Writer.BeginObject();
			Writer.AddInteger(UTF8TEXT("format"), 2);
			Writer.AddInteger(UTF8TEXT("engine"), ENGINE_MAJOR_VERSION * 100 + ENGINE_MINOR_VERSION);
			if (Observation.FieldContracts && !Observation.FieldContracts->Values.IsEmpty())
			{
				Writer.SetName(UTF8TEXT("fields"));
				WriteObject(Writer,*Observation.FieldContracts);
			}
			Writer.AddString(UTF8TEXT("package"), FStringView(Draft.Target.Package));
			Writer.AddString(UTF8TEXT("provider"), FStringView(Draft.Provider));
			if (!Draft.Target.ProfileId.IsEmpty()) Writer.AddString(UTF8TEXT("profile"), FStringView(Draft.Target.ProfileId));
			if (!Draft.Target.SourcePackages.IsEmpty())
			{
				Writer.BeginObject(UTF8TEXT("packages"));
				for (const auto& Pair : Draft.Target.SourcePackages)
				{
					const FTCHARToUTF8 Name(*Pair.Key);
					Writer.AddHash(FUtf8StringView(reinterpret_cast<const UTF8CHAR*>(Name.Get()),Name.Length()),Pair.Value);
				}
				Writer.EndObject();
			}
			if (!Draft.DocumentHashes.IsEmpty())
			{
				Writer.BeginObject(UTF8TEXT("documents"));
				for (const auto& Pair : Draft.DocumentHashes)
				{
					const FTCHARToUTF8 Name(*Pair.Key);
					Writer.AddHash(FUtf8StringView(reinterpret_cast<const UTF8CHAR*>(Name.Get()),Name.Length()),Pair.Value);
				}
				Writer.EndObject();
			}
			if (Draft.Target.Create) { Writer.SetName(UTF8TEXT("create")); WriteObject(Writer, *Draft.Target.Create); }
			Writer.SetName(UTF8TEXT("opened"));
			WriteObject(Writer, *Observation.Properties);
			if (Observation.NativeBindings && !Observation.NativeBindings->Values.IsEmpty())
			{
				Writer.SetName(UTF8TEXT("bindings")); WriteObject(Writer,*Observation.NativeBindings);
				const auto Proof = Draft.DocumentHashes.IsEmpty() ? NativeMemberProof(Draft.Target.Package) : TArray<uint8>{};
				if (!Proof.IsEmpty()) Writer.AddBinary(UTF8TEXT("memberProof"),Proof.GetData(),Proof.Num());
			}
			Writer.EndObject();
			const uint64 Size = Writer.GetSaveSize();
			if (Size > MAX_int32) return false;
			Bytes.SetNumUninitialized(static_cast<int32>(Size));
			Writer.Save(MakeMemoryView(Bytes.GetData(), Bytes.Num()));
			return true;
		}

		bool WriteText(const FString& Directory, const TCHAR* Filename, const TSharedPtr<FJsonObject>& Object,
			const IDraftServices& Codec, FIssue& Issue)
		{
			FString Text;
			if (!Codec.Encode(Object.ToSharedRef(), Text, Issue)) return false;
			if (!FFileHelper::SaveStringToFile(Text, *(Directory / Filename), FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
				return FileIssue(Issue, TEXT("draft_write_failed"), FString::Printf(TEXT("Could not write %s."), Filename));
			return true;
		}
	}

	FString DraftRoot()
	{
		return FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / TEXT("tmp/uai-drafts"));
	}

	FString DraftPath(const FString& Package)
	{
		return DraftRoot() / Package.RightChop(1);
	}

	bool TryResolveDraftPath(const FString& Input, FString& Full)
	{
		if (Input.IsEmpty()) return false;
		// The client and the editor can have different working directories.
		// Only draft paths below this project's workspace are filesystem addresses.
		FString Path = FPaths::ConvertRelativePathToFull(FPaths::IsRelative(Input) ? FPaths::ProjectDir() / Input : Input);
		FPaths::NormalizeDirectoryName(Path);
		if (!FPaths::CollapseRelativeDirectories(Path) || !FPaths::IsUnderDirectory(Path, DraftRoot())) return false;
		Full = MoveTemp(Path);
		return true;
	}

	void RememberDraftEntry(const FString& Directory, const TCHAR* ShardedEntry)
	{
		// Cross-process local SDK reads need just the entry name, never the
		// baseline or the list of documents. A selected file is not the entry.
		const FString Path = Directory / TEXT(".uai/entry.bin");
		const FTCHARToUTF8 Utf8(ShardedEntry ? ShardedEntry : PropertyFile);
		TArray<uint8> Entry;
		Entry.Add(1);
		Entry.Append(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length());
		TArray<uint8> Previous;
		if (IFileManager::Get().FileSize(*Path) == Entry.Num() &&
			FFileHelper::LoadFileToArray(Previous, *Path) && Previous == Entry) return;
		if (!FFileHelper::SaveArrayToFile(Entry, *Path))
			UE_LOG(LogTemp, Warning, TEXT("Could not cache draft entry for %s. Use asset.open's explicit file."), *Directory);
	}

	TArray<uint8> NativeMemberProof(const FString& Package)
	{
		TArray<uint8> Bytes;
		const UPackage* P = FindPackage(nullptr,*Package);
		if (!P || P->IsDirty()) return Bytes;
		// With native staged saves the resident package can retain its previous
		// hash until reload. Use the persisted header for both sides of the
		// cross-session comparison. Only owned collections need this witness.
		FString Filename;
		if (!FPackageName::DoesPackageExist(Package,&Filename)) return Bytes;
		TUniquePtr<FArchive> File(IFileManager::Get().CreateFileReader(*Filename));
		if (!File) return Bytes;
		FPackageFileSummary Header;
		*File << Header;
		if (File->IsError()) return Bytes;
		const auto SavedHash=Header.GetSavedHash();
		if (!SavedHash.IsZero())
		{
			Bytes.Append(SavedHash.GetBytes(),sizeof(SavedHash.GetBytes()));
			return Bytes;
		}
		File->Seek(0);
		FBlake3 Hasher;
		TArray<uint8> Chunk; Chunk.SetNumUninitialized(64 * 1024);
		for (int64 Left = File->TotalSize(); Left > 0; )
		{
			const int32 Count = static_cast<int32>(FMath::Min<int64>(Left,Chunk.Num()));
			File->Serialize(Chunk.GetData(),Count);
			if (File->IsError()) return {};
			Hasher.Update(Chunk.GetData(),Count);
			Left -= Count;
		}
		const auto Hash = Hasher.Finalize();
		Bytes.Append(Hash.GetBytes(),sizeof(Hash.GetBytes()));
		return Bytes;
	}

	bool ReadDraft(const FString& Directory, FDraft& Draft, const IDraftServices& Services, FIssue& Issue, bool bRecover)
	{
		FString Full;
		if (!TryResolveDraftPath(Directory, Full))
			return FileIssue(Issue, TEXT("draft_not_found"), TEXT("Choose a directory returned by asset.open."));
		if (bRecover)
		{
			if (!Services.Recover(Full, Issue)) return false;
		}
		else
		{
			const FString Stage = Full / TEXT(".uai/publishing");
			auto& Files = IFileManager::Get();
			if (Files.FileExists(*(Stage / TEXT("moving"))) && !Files.FileExists(*(Stage / TEXT("done"))))
				return FileIssue(Issue, TEXT("draft_refresh_pending"), TEXT("Draft publication is incomplete. Reopen the draft to recover its files."));
		}
		Draft = FDraft{};
		TArray<uint8> Bytes;
		if (!FFileHelper::LoadFileToArray(Bytes, *(Full / BaselineFile)) || Bytes.IsEmpty())
			return FileIssue(Issue, TEXT("baseline_missing"), TEXT("The saved opening state is missing. The editable files have been preserved."));
		if (ValidateCompactBinary(MakeMemoryView(Bytes.GetData(), Bytes.Num()), ECbValidateMode::Default | ECbValidateMode::Names | ECbValidateMode::Padding)
			!= ECbValidateError::None)
			return FileIssue(Issue, TEXT("baseline_invalid"), TEXT("The saved opening state cannot be decoded."));
		const FCbObjectView Root(Bytes.GetData());
	for (auto Field : Root[UTF8TEXT("packages")].AsObjectView())
		if (Field.IsHash()) Draft.Target.SourcePackages.Add(FString(Field.GetName()),Field.AsHash());
	for (auto Field : Root[UTF8TEXT("documents")].AsObjectView())
		if (Field.IsHash()) Draft.DocumentHashes.Add(FString(Field.GetName()),Field.AsHash());
		Draft.Target.Package = FString(Root[UTF8TEXT("package")].AsString());
		Draft.Target.ProfileId = FString(Root[UTF8TEXT("profile")].AsString());
		Draft.Provider = FString(Root[UTF8TEXT("provider")].AsString());
		auto Opened = ReadValue(Root[UTF8TEXT("opened")]);
		if (Root[UTF8TEXT("format")].AsInt32() != 2 || Draft.Provider.IsEmpty() || !Opened || Opened->Type != EJson::Object
			|| !FPackageName::IsValidLongPackageName(Draft.Target.Package))
			return FileIssue(Issue, TEXT("baseline_invalid"), TEXT("The opening state does not identify this draft."));
		auto Create = ReadValue(Root[UTF8TEXT("create")]);
		Draft.Target.Create = Create && Create->Type == EJson::Object ? Create->AsObject() : nullptr;
		auto Bindings = ReadValue(Root[UTF8TEXT("bindings")]);
		Draft.Target.Bindings = Bindings && Bindings->Type == EJson::Object ? Bindings->AsObject() : nullptr;
		const auto MemberProof = Root[UTF8TEXT("memberProof")].AsBinaryView();
		if (MemberProof.GetSize() > 0 && MemberProof.GetSize() <= 32)
			Draft.NativeMemberProof.Append(static_cast<const uint8*>(MemberProof.GetData()),static_cast<int32>(MemberProof.GetSize()));
		Draft.Baseline = Opened->AsObject();
		Draft.bEngineChanged=Root[UTF8TEXT("engine")].AsInt32()!=ENGINE_MAJOR_VERSION*100+ENGINE_MINOR_VERSION;
		auto Contracts=ReadValue(Root[UTF8TEXT("fields")]);
		if (Contracts && Contracts->Type==EJson::Object) Draft.FieldContracts=Contracts->AsObject();
		Draft.Directory = MoveTemp(Full);
		Draft.Target.DraftDirectory=Draft.Directory;
		Draft.BaselineBytes = MoveTemp(Bytes);
		if (IFileManager::Get().FileExists(*(Draft.Directory / SavedFile)))
		{
			if (!FFileHelper::LoadFileToArray(Draft.SavedReceipt, *(Draft.Directory / SavedFile)) || Draft.SavedReceipt.IsEmpty() ||
				ValidateCompactBinary(MakeMemoryView(Draft.SavedReceipt.GetData(),Draft.SavedReceipt.Num()),ECbValidateMode::Default | ECbValidateMode::Padding) != ECbValidateError::None)
				return FileIssue(Issue,TEXT("saved_receipt_invalid"),TEXT("The recorded save could not be confirmed. The draft is intact."));
			const FCbObjectView Saved(Draft.SavedReceipt.GetData());
			const auto Intent = ReadValue(Saved[UTF8TEXT("intent")]);
			UPackage* P = FindPackage(nullptr,*Draft.Target.Package);
			if (!P) P = LoadPackage(nullptr,*Draft.Target.Package,LOAD_None);
			if (!P || P->GetPersistentGuid() != Saved[UTF8TEXT("package")].AsUuid() || !Intent || Intent->Type != EJson::Object)
				return FileIssue(Issue,TEXT("saved_target_unconfirmed"),TEXT("The saved native package no longer matches this draft. Select its current object before continuing."));
			Draft.Target.Create.Reset();
			Draft.SavedIntent = Intent->AsObject();
			const auto Bound = ReadValue(Saved[UTF8TEXT("documents")]);
			if (Bound && Bound->Type == EJson::Object)
			{
				if (!Draft.Target.Bindings) Draft.Target.Bindings = MakeShared<FJsonObject>();
				for (const auto& File : Bound->AsObject()->Values)
					Draft.Target.Bindings->SetField(File.Key, File.Value);
			}
		}
		return true;
	}

	bool ResolveDocumentPath(const FString& Input,FString& Directory,FString& File,FIssue& Issue)
	{
		FString Full;
		if (!TryResolveDraftPath(Input, Full))
			return FileIssue(Issue, TEXT("draft_not_found"), TEXT("Choose an open draft in this project's tmp/uai-drafts, or its HJSON document."));
		if (!IFileManager::Get().FileExists(*Full)) { Directory=MoveTemp(Full); return true; }
		if (!FPaths::GetExtension(Full).Equals(TEXT("hjson"),ESearchCase::IgnoreCase))
			return FileIssue(Issue,TEXT("draft_file_required"),TEXT("Select an editable HJSON file in the opened draft."));
		Directory=FPaths::GetPath(Full);
		while (FPaths::IsUnderDirectory(Directory,DraftRoot()))
		{
			if (IFileManager::Get().FileExists(*(Directory / BaselineFile)))
			{
				File=Full.Mid(Directory.Len()+1);
				return true;
			}
			Directory=FPaths::GetPath(Directory);
		}
		return FileIssue(Issue,TEXT("draft_not_found"),TEXT("Select a file in a workspace returned by asset.open."));
	}

	bool SelectDocument(const FDraft& Draft, const TCHAR* ShardedEntry, const FString& Selection, FString& File, FIssue& Issue)
	{
		File = Selection.IsEmpty() ? FString(ShardedEntry ? ShardedEntry : PropertyFile) : Selection;
		if (ShardedEntry)
		{
			const TSharedPtr<FJsonObject>* Documents = nullptr;
			if (!Draft.Baseline || !Draft.Baseline->TryGetObjectField(TEXT("documents"), Documents) || !(*Documents)->HasField(File))
				return FileIssue(Issue, TEXT("file_not_found"), TEXT("The selected file is not part of this asset."));
		}
		else if (File != PropertyFile && File != DefinitionFile)
			return FileIssue(Issue, TEXT("file_not_found"), TEXT("The selected file is not part of this asset."));
		return true;
	}

	namespace
	{
		FString MachineDocument(const FString& File)
		{
			return TEXT(".uai/values") / FPaths::ChangeExtension(File, TEXT("bin"));
		}

		bool ReadOpeningValues(const FDraft& Draft, const FString& File, TArray<uint8>& Bytes,
			TSharedPtr<FJsonObject>& Opened, FIssue& Issue,bool DeferTree=false)
		{
			const FString Path = Draft.Directory / MachineDocument(File);
			if (!FFileHelper::LoadFileToArray(Bytes, *Path) || Bytes.IsEmpty() ||
				ValidateCompactBinary(MakeMemoryView(Bytes.GetData(), Bytes.Num()), ECbValidateMode::Default | ECbValidateMode::Padding) != ECbValidateError::None)
				return FileIssue(Issue, TEXT("baseline_missing"), TEXT("The opening values for this document are missing."));
			const auto Values=FCbObjectView(Bytes.GetData())[UTF8TEXT("values")];
			if (DeferTree && Values.IsObject()) return true;
			const auto Value = ReadValue(Values);
			if (!Value || Value->Type != EJson::Object) return FileIssue(Issue, TEXT("baseline_invalid"), File);
			Opened = Value->AsObject();
			return true;
		}
	}

	bool ReadDocument(const FDraft& Draft, const FString& File, const IDraftServices& Codec,
		TSharedPtr<FJsonObject>& Content, FIssue& Issue, TSharedPtr<FJsonObject>* OutOpened, TArray<uint8>* CompactIfClean)
	{
		// Read-only lookup. Reuse the opening values only for a verified clean file.
		// Never alias an editable document with its three-way merge baseline.
		if (OutOpened) OutOpened->Reset();
		if (CompactIfClean) CompactIfClean->Reset();
		const auto* Accepted = Draft.DocumentHashes.Find(File);
		if (Accepted || OutOpened)
		{
			TOptional<TArray<uint8>> ChangedBytes;
			if (!Codec.ReadCandidate(Draft.Directory, File, Accepted ? *Accepted : FIoHash{}, ChangedBytes, Issue)) return false;
			if (ChangedBytes)
			{
				FString Text;
				FFileHelper::BufferToString(Text, ChangedBytes->GetData(), ChangedBytes->Num());
				if (!Codec.Decode(Text, File, Content, Issue)) return false;
				if (!OutOpened) return true;
			}
			TArray<uint8> Machine;
			TSharedPtr<FJsonObject> Opened;
			FIssue ReadIssue;
			const bool bCompact = CompactIfClean && !ChangedBytes;
			if (ReadOpeningValues(Draft, File, Machine, Opened, ReadIssue, bCompact))
			{
				if (bCompact) *CompactIfClean = MoveTemp(Machine);
				else if (!ChangedBytes) Content = Opened;
				else *OutOpened = Opened;
				return true;
			}
			if (OutOpened) { Issue = MoveTemp(ReadIssue); Issue.File = File; return false; }
			// A value-only query remains usable from the authored file alone.
		}
		FString Text;
		if (!FFileHelper::LoadFileToString(Text, *(Draft.Directory / File)))
			return FileIssue(Issue, TEXT("file_missing"), TEXT("The selected draft file could not be read."));
		return Codec.Decode(Text, File, Content, Issue);
	}

	bool ReadProperties(FDraft& Draft, const IDraftServices& Codec, TSharedPtr<FJsonObject>& Properties, FIssue& Issue)
	{
		if (!FFileHelper::LoadFileToArray(Draft.AuthorBytes, *(Draft.Directory / PropertyFile)))
			return FileIssue(Issue, TEXT("file_missing"), TEXT("The selected property file could not be read."));
		FString Text;
		FFileHelper::BufferToString(Text, Draft.AuthorBytes.GetData(), Draft.AuthorBytes.Num());
		if (!Codec.Decode(Text, PropertyFile, Properties, Issue)) return false;
		Draft.Authored = Properties;
		return true;
	}

	bool ReadShardBindings(const FDraft& Draft, const FString& File, TSharedPtr<FJsonObject>& Bindings, FIssue& Issue)
	{
		if (Draft.Target.Bindings)
		{
			const TSharedPtr<FJsonObject>* Selected = nullptr;
			if (Draft.Target.Bindings->TryGetObjectField(File,Selected)) Bindings = *Selected;
			return true;
		}
		TArray<uint8> Bytes;
		const FString Path = Draft.Directory / MachineDocument(File);
		if (!FFileHelper::LoadFileToArray(Bytes, *Path) || Bytes.IsEmpty() ||
			ValidateCompactBinary(MakeMemoryView(Bytes.GetData(), Bytes.Num()), ECbValidateMode::Default | ECbValidateMode::Padding) != ECbValidateError::None)
			return FileIssue(Issue, TEXT("baseline_invalid"), TEXT("The selected document's native bindings could not be read."));
		const auto Field = FCbObjectView(Bytes.GetData())[UTF8TEXT("bindings")];
		if (!Field) return true;
		const auto Value = ReadValue(Field);
		if (!Value || Value->Type != EJson::Object)
			return FileIssue(Issue, TEXT("baseline_invalid"), TEXT("The selected document's native bindings are invalid."));
		Bindings = Value->AsObject();
		return true;
	}

	bool Publish(const FDraft& Draft, const FObservation& Observation, const IDraftServices& Codec, FIssue& Issue)
	{
		auto& Files = IFileManager::Get();
		auto& Platform = FPlatformFileManager::Get().GetPlatformFile();
		// Initial publication swaps the newly constructed directory into place. Refresh replaces
		// only managed files so other files in the user's working directory survive.
		const FString Stage = Draft.Directory + TEXT(".publishing");
		if (Files.DirectoryExists(*Stage))
			return FileIssue(Issue, TEXT("draft_publication_pending"), TEXT("An earlier publication has staged files that can be recovered."));
		if (!Files.MakeDirectory(*(Stage / TEXT(".uai")), true))
			return FileIssue(Issue, TEXT("draft_write_failed"), TEXT("The draft staging directory could not be created."));
		ON_SCOPE_EXIT { Files.DeleteDirectory(*Stage, false, true); };
		TArray<uint8> Bytes;
		const double Started = FPlatformTime::Seconds();
		if (!EncodeBase(Draft, Observation, Bytes) || !FFileHelper::SaveArrayToFile(Bytes, *(Stage / BaselineFile)))
			return FileIssue(Issue, TEXT("draft_write_failed"), TEXT("The opening state could not be saved."));
		const double BaselineSaved = FPlatformTime::Seconds();
		if (!WriteText(Stage, PropertyFile, Observation.Properties, Codec, Issue)) return false;
		const bool bDefinitions = Observation.Definitions && !Observation.Definitions->Values.IsEmpty();
		if (bDefinitions && !WriteText(Stage, DefinitionFile, Observation.Definitions, Codec, Issue)) return false;
		const double AuthorSaved = FPlatformTime::Seconds();
		if (!PublishDraft(Platform, Stage, Draft.Directory, Issue)) return false;
		UE_LOG(LogTemp, Display, TEXT("Asset edit publish baseline_encode_write=%.6fs author_encode_write=%.6fs install=%.6fs baseline_bytes=%d files=%d"),
			BaselineSaved - Started, AuthorSaved - BaselineSaved, FPlatformTime::Seconds() - AuthorSaved,
			Bytes.Num(), bDefinitions ? 3 : 2);
		return true;
	}

	bool RefreshFiles(FDraft& Draft, const FObservation& Native, const TSharedPtr<FJsonObject>& Merged, const IDraftServices& Services, FIssue& Issue)
	{
		TArray<FFileChange> Changes;
		const auto AddText = [&](const FString& File, const TSharedPtr<FJsonObject>& Value, TOptional<TArray<uint8>> Before)
		{
			FString Text;
			if (!Services.Encode(Value.ToSharedRef(), Text, Issue)) return false;
			FTCHARToUTF8 Encoded(*Text, Text.Len());
			TArray<uint8> Bytes;
			Bytes.Append(reinterpret_cast<const uint8*>(Encoded.Get()), Encoded.Length());
			Changes.Add({File, MoveTemp(Before), MoveTemp(Bytes)});
			return true;
		};
		if (!SameDocumentValue(FJsonValueObject(Draft.Authored), FJsonValueObject(Merged)) &&
			!AddText(PropertyFile, Merged, Draft.AuthorBytes)) return false;
		if (Native.Definitions && !Native.Definitions->Values.IsEmpty())
		{
			TArray<uint8> Previous;
			const bool bHad = FFileHelper::LoadFileToArray(Previous, *(Draft.Directory / DefinitionFile));
			if (!AddText(DefinitionFile, Native.Definitions, bHad ? TOptional<TArray<uint8>>(MoveTemp(Previous)) : TOptional<TArray<uint8>>())) return false;
		}
		TArray<uint8> Base;
		if (!EncodeBase(Draft, Native, Base)) return FileIssue(Issue, TEXT("draft_write_failed"), TEXT("Could not encode the opening state."));
		Changes.Add({BaselineFile, Draft.BaselineBytes, MoveTemp(Base)});
		if (!Draft.SavedReceipt.IsEmpty()) Changes.Add({SavedFile, Draft.SavedReceipt, {}});
		const double Start = FPlatformTime::Seconds();
		if (!Services.Install(Draft.Directory, Changes, Issue)) return false;
		int32 AuthorFiles = 0;
		for (const auto& C : Changes) if (C.File.EndsWith(TEXT(".hjson"))) ++AuthorFiles;
		UE_LOG(LogTemp,Display,TEXT("Asset edit refresh author_files_changed=%d machine_files_changed=%d publish_s=%.6f"),
			AuthorFiles,Changes.Num()-AuthorFiles,FPlatformTime::Seconds()-Start);
		return true;
	}

static TArray<uint8> EncodeSaved(const FGuid& PackageIdentity,const FJsonObject& Intent,const FJsonObject* DocumentBindings)
	{
		FCbWriter W;
		W.BeginObject();
		W.AddUuid(UTF8TEXT("package"), PackageIdentity);
		if (DocumentBindings && !DocumentBindings->Values.IsEmpty())
		{
			W.SetName(UTF8TEXT("documents"));
			WriteObject(W, *DocumentBindings);
		}
		W.SetName(UTF8TEXT("intent"));
	WriteObject(W, Intent);
		W.EndObject();
		TArray<uint8> Bytes;
		Bytes.SetNumUninitialized(static_cast<int32>(W.GetSaveSize()));
		W.Save(MakeMemoryView(Bytes.GetData(),Bytes.Num()));
	return Bytes;
}

bool RecordNativeSave(FDraft& Draft, const TSharedRef<FJsonObject>& Intent, const IDraftServices& Services, FIssue& Issue,
	FGuid PackageIdentity, const FJsonObject* DocumentBindings)
{
	const UPackage* P=FindPackage(nullptr,*Draft.Target.Package);
	if (!PackageIdentity.IsValid() && P) PackageIdentity=P->GetPersistentGuid();
	if (!PackageIdentity.IsValid()) return FileIssue(Issue,TEXT("saved_target_unconfirmed"),TEXT("The saved package could not be bound for draft recovery."));
	auto Pending=Draft.SavedIntent ? MakeShared<FJsonObject>(*Draft.SavedIntent) : MakeShared<FJsonObject>();
	for (const auto& File:Intent->Values) Pending->SetField(File.Key,File.Value);
	FJsonObject Bindings;
	if (!Draft.SavedReceipt.IsEmpty())
	{
		const FCbObjectView Previous(Draft.SavedReceipt.GetData());
		if (Previous[UTF8TEXT("package")].AsUuid()!=PackageIdentity)
			return FileIssue(Issue,TEXT("saved_target_unconfirmed"),TEXT("The pending files belong to a different saved package."));
		const auto PreviousBindings=ReadValue(Previous[UTF8TEXT("documents")]);
		if (PreviousBindings && PreviousBindings->Type==EJson::Object) Bindings.Values=PreviousBindings->AsObject()->Values;
	}
	if (DocumentBindings) for (const auto& Row:DocumentBindings->Values) Bindings.SetField(Row.Key,Row.Value);
	TArray<uint8> Bytes=EncodeSaved(PackageIdentity,*Pending,&Bindings);
	TArray<FFileChange> One{{SavedFile,Draft.SavedReceipt.IsEmpty() ? TOptional<TArray<uint8>>{} : TOptional<TArray<uint8>>(Draft.SavedReceipt),Bytes}};
		if (!Services.Install(Draft.Directory,One,Issue)) return false;
		Draft.SavedReceipt = MoveTemp(Bytes);
	Draft.SavedIntent = Pending;
		Draft.Target.Create.Reset();
		return true;
	}

	namespace
	{
		bool EncodeShard(const FJsonObject& Content, const TSharedPtr<FJsonObject>& Bindings, TArray<uint8>& Bytes)
		{
			FCbWriter Binary;
			Binary.BeginObject();
			Binary.SetName(UTF8TEXT("values")); WriteObject(Binary, Content);
			if (Bindings) { Binary.SetName(UTF8TEXT("bindings")); WriteObject(Binary, *Bindings); }
			Binary.EndObject();
			if (Binary.GetSaveSize() > MAX_int32) return false;
			Bytes.SetNumUninitialized(int32(Binary.GetSaveSize()));
			Binary.Save(MakeMemoryView(Bytes.GetData(),Bytes.Num()));
			return true;
		}
	}

	bool ObserveSourcePackages(FTarget& Target,const IDraftServices& Services,TSet<FString>& ChangedPackages,FIssue& Issue)
	{
		for (auto& Pair : Target.SourcePackages)
		{
			FString Filename;
			if (!FPackageName::DoesPackageExist(Pair.Key,&Filename))
				return FileIssue(Issue,TEXT("source_unavailable"),TEXT("The saved level package is no longer available: ")+Pair.Key);
			Filename=FPaths::ConvertRelativePathToFull(Filename);
			TOptional<TArray<uint8>> Bytes;
			FIoHash Digest;
			if (!Services.ReadCandidate(FPaths::GetPath(Filename),FPaths::GetCleanFilename(Filename),Pair.Value,Bytes,Issue,&Digest)) return false;
			if (Bytes) { ChangedPackages.Add(Pair.Key); Pair.Value=Digest; }
		}
		return true;
	}

	bool AdoptShardIndex(FDraft& Draft,const IDraftServices& Services,FIssue& Issue)
	{
		const TSharedPtr<FJsonObject>* Files=nullptr;
		if (!Draft.Baseline->TryGetObjectField(TEXT("documents"),Files)) return false;
		if (!Draft.Target.Bindings)
		{
			auto Aggregate=MakeShared<FJsonObject>();
			for (const auto& F : (*Files)->Values)
			{
				TSharedPtr<FJsonObject> Identities;
				if (!ReadShardBindings(Draft,UaiJson::Name(F.Key),Identities,Issue)) return false;
				if (Identities) Aggregate->SetObjectField(F.Key,Identities);
			}
			Draft.Target.Bindings=Aggregate;
		}
		const FString Entry=Draft.Baseline->GetStringField(TEXT("entry"));
		TArray<uint8> Bytes;
		if (!FFileHelper::LoadFileToArray(Bytes,*(Draft.Directory / MachineDocument(Entry))) || Bytes.IsEmpty() ||
			ValidateCompactBinary(MakeMemoryView(Bytes.GetData(),Bytes.Num()),ECbValidateMode::Default|ECbValidateMode::Padding)!=ECbValidateError::None)
			return FileIssue(Issue,TEXT("baseline_invalid"),Entry);
		const auto Levels=FCbObjectView(Bytes.GetData())[UTF8TEXT("values")][UTF8TEXT("levels")].AsObjectView();
		for (const auto& Row : Levels)
		{
			const FString Name(Row[UTF8TEXT("package")].AsString());
			if (FPackageName::IsValidLongPackageName(Name)) Draft.Target.SourcePackages.Add(Name,{});
		}
		// The input has no durable independent package observations from before this session.
		// Use the stored selection and compare the actual world layout before accepting it.
		return true;
	}

	// Read through the validated shard. Do not serialize a second copy of
	// a large live document just to compare its numeric arrays. Ambiguous
	// leaves delegate to the same typed comparison as the three-way merge.
	struct FOpeningPart
	{
		FCbFieldView Field;
		const FJsonValue* Live;
		bool Same=false;
	};
	static bool MatchesOpening(FCbFieldView Field,const FJsonValue& Live,TArray<FOpeningPart>* Parts=nullptr)
	{
		// Collect disjoint subtrees of a large, already validated opening.
		// Member names, cardinalities and small leaves stay on the caller.
		// Only immutable values are read until all parts have joined.
		if (Parts && (Field.IsObject() || Field.IsArray()))
		{
			const uint64 Size=Field.GetSize();
			if (Size<(32u<<10) || Parts->Num()>=2048) Parts=nullptr;
			else if (Size<=(1u<<20))
			{
				Parts->Add({Field,&Live});
				return true;
			}
		}
		if (Field.IsArray())
		{
			if (Live.Type!=EJson::Array) return false;
			const auto& Items=Live.AsArray();
			int32 Index=0;
			for (auto Child : Field.AsArrayView())
			{
				if (!Items.IsValidIndex(Index) || !Items[Index] || !MatchesOpening(Child,*Items[Index],Parts)) return false;
				++Index;
			}
			return Index==Items.Num();
		}
		if (Field.IsObject())
		{
			if (Live.Type!=EJson::Object) return false;
			const auto& Object=Live.AsObject();
			if (!Object) return false;
			const auto& Members=Object->Values;
			// Dense value arrays often contain single-member wrappers.
			// Compare the one name without allocating a string or a set.
			if (Members.Num()==1)
			{
				const auto It=Members.CreateConstIterator();
				if (!It.Value()) return false;
				const auto& Name=It.Key();
				const FTCHARToUTF8 Utf8(*Name,Name.Len());
				bool Found=false;
				for (auto Child : Field.AsObjectView())
				{
					auto Key=Child.GetName();
					if (!Key.IsEmpty() && Key[0]==UTF8CHAR('!')) Key.RightChopInline(1);
					if (Found || Key.Len()!=Utf8.Length() ||
						(Key.Len() && FMemory::Memcmp(Key.GetData(),Utf8.Get(),Key.Len())!=0) ||
						!MatchesOpening(Child,*It.Value(),Parts)) return false;
					Found=true;
				}
				return Found;
			}
			TSet<const TSharedPtr<FJsonValue>*,DefaultKeyFuncs<const TSharedPtr<FJsonValue>*>,TInlineSetAllocator<8>> Seen;
			for (auto Child : Field.AsObjectView())
			{
				FString Key(Child.GetName());
				if (Key.StartsWith(TEXT("!"))) Key.RightChopInline(1);
				const auto* Value=Members.FindByHash(GetTypeHash(FStringView(Key)),FStringView(Key));
				if (!Value || !*Value || Seen.Contains(Value) || !MatchesOpening(Child,**Value,Parts)) return false;
				Seen.Add(Value);
			}
			return Seen.Num()==Members.Num();
		}
		if ((Field.IsFloat() || Field.IsInteger()) && Live.Type==EJson::Number && !Live.PreferStringRepresentation())
		{
			double Number;
			return Live.TryGetNumber(Number) && Number==Field.AsDouble();
		}
		const auto Stored=ReadValue(Field);
		return Stored && SameDocumentValue(*Stored,Live);
	}

	bool CompareCleanOpening(FEditedDocument& Doc,const FString& File,const FJsonObject& Current,bool& Same,FIssue& Issue)
	{
		auto Values=FCbObjectView(Doc.MachineBytes.GetData())[UTF8TEXT("values")];
		if (!Doc.Opened && Same)
		{
			const FJsonValueObject Root(MakeShared<FJsonObject>(Current));
			TArray<FOpeningPart> Parts;
			if (MatchesOpening(Values,Root,Doc.MachineBytes.Num()>(2<<20) ? &Parts : nullptr))
			{
				if (Parts.IsEmpty()) return true;
				ParallelFor(TEXT("UaiCompareOpening"),Parts.Num(),1,[&](int32 Index) {
					auto& Part=Parts[Index];
					Part.Same=MatchesOpening(Part.Field,*Part.Live);
				},EParallelForFlags::Unbalanced);
				if (!Parts.ContainsByPredicate([](const auto& Part){ return !Part.Same; })) return true;
			}
		}
		// Different field order or numeric representation still uses the
		// normal typed comparison. A real change takes the three-way merge.
		if (!Doc.Opened)
		{
			const auto Value=ReadValue(Values);
			if (!Value || Value->Type!=EJson::Object) return FileIssue(Issue,TEXT("baseline_invalid"),File);
			Doc.Opened=Value->AsObject();
		}
		Same=Same && SameDocumentValue(FJsonValueObject(Doc.Opened),FJsonValueObject(MakeShared<FJsonObject>(Current)));
		return true;
	}

	bool DecodeEditedDocument(FEditedDocument& Doc,const FString& File,const IDraftServices& Services,FIssue& Issue)
	{
		FString Text;
		FFileHelper::BufferToString(Text,Doc.AuthorBytes.GetData(),Doc.AuthorBytes.Num());
		if (!Services.Decode(Text,File,Doc.Authored,Issue)) { Issue.File=File; return false; }
		Doc.bCleanBytes=false;
		return true;
	}

	bool ReadEditedDocuments(FDraft& Draft, const IDraftServices& Services, TMap<FString,FEditedDocument>& Documents, FIssue& Issue,const TSet<FString>* Selected,bool bObserveClean)
	{
		const TSharedPtr<FJsonObject>* Files = nullptr;
		if (!Draft.Baseline->TryGetObjectField(TEXT("documents"),Files))
			return FileIssue(Issue,TEXT("baseline_invalid"),TEXT("The draft's document index is missing."));
		for (const auto& File : (*Files)->Values)
		{
			const FString& FileName = UaiJson::Name(File.Key);
			if (Selected && !Selected->Contains(FileName)) continue;
			TOptional<TArray<uint8>> SourceBytes;
			const auto Accepted = Selected ? FIoHash{} : Draft.DocumentHashes.FindRef(FileName);
			FIoHash Actual;
			if (!Services.ReadCandidate(Draft.Directory,FileName,Accepted,SourceBytes,Issue,&Actual)) return false;
			if (!SourceBytes) continue;
			Issue.File = FileName;
			FEditedDocument Doc;
			Doc.AuthorBytes = MoveTemp(SourceBytes.GetValue());
			Doc.bCleanBytes=bObserveClean && Selected && !Draft.SavedIntent && !Actual.IsZero() &&
				Draft.DocumentHashes.FindRef(FileName)==Actual;
			if (!Doc.bCleanBytes && !DecodeEditedDocument(Doc,FileName,Services,Issue)) return false;
			if (!ReadOpeningValues(Draft, FileName, Doc.MachineBytes, Doc.Opened, Issue,Doc.bCleanBytes)) return false;
			const FCbObjectView Record(Doc.MachineBytes.GetData());
			if (Draft.Target.Bindings)
			{
				if (!ReadShardBindings(Draft,FileName,Doc.Bindings,Issue)) return false;
			}
			else if (const auto Bindings = ReadValue(Record[UTF8TEXT("bindings")]); Bindings && Bindings->Type == EJson::Object)
				Doc.Bindings = Bindings->AsObject();
			Documents.Add(FileName,MoveTemp(Doc));
		}
		if (!Draft.Target.Bindings && !Selected && Documents.Num()==(*Files)->Values.Num())
		{
			Draft.Target.Bindings=MakeShared<FJsonObject>();
			for (const auto& D : Documents) if (D.Value.Bindings) Draft.Target.Bindings->SetObjectField(D.Key,D.Value.Bindings);
		}
		Issue.File.Reset();
		return true;
	}

bool RefreshEditedDocuments(FDraft& Draft, TMap<FString,FEditedDocument>& Documents, const IDraftServices& Services, FIssue& Issue,
	const TSet<FString>& AcknowledgedFiles,bool bAcknowledge)
	{
		TArray<FFileChange> Changes;
		for (auto& Pair : Documents)
		{
			auto& Doc = Pair.Value;
		if (Doc.bRetire)
		{
			Changes.Add({Pair.Key,MoveTemp(Doc.AuthorBytes),{}});
			Changes.Add({MachineDocument(Pair.Key),MoveTemp(Doc.MachineBytes),{}});
			Draft.Baseline->GetObjectField(TEXT("documents"))->RemoveField(Pair.Key);
			if (Draft.Target.Bindings) Draft.Target.Bindings->RemoveField(Pair.Key);
			Draft.DocumentHashes.Remove(Pair.Key);
			continue;
		}
			TArray<uint8> Machine;
			// The baseline and the authored view are frozen here. Build the
			// binary shard alongside text formatting, then join before the
			// optimistic install. Neither encoder calls into the other.
			UE::Tasks::FTask PendingShard;
			bool Encoded=true;
			// Still pass the original bytes to Commit for its optimistic check.
			// Only the clean sync path can have an unchanged, observed document
			// with no authored tree. Edited and recovered files are re-encoded.
			if (Doc.bCleanBytes && !Doc.bNew && !Doc.bAuthorChanged && !Doc.Authored)
				Machine=Doc.MachineBytes;
			else if (Doc.bAuthorChanged)
				PendingShard=UE::Tasks::Launch(UE_SOURCE_LOCATION,
					[Root=Doc.Opened,Bindings=Draft.Target.Bindings ? nullptr : Doc.Bindings,&Machine,&Encoded] {
						Encoded=EncodeShard(*Root,Bindings,Machine);
					});
			else if (!EncodeShard(*Doc.Opened,Draft.Target.Bindings ? nullptr : Doc.Bindings,Machine)) return FileIssue(Issue,TEXT("shard_too_large"),Pair.Key);
			FString Text;
			const bool TextReady=!Doc.bAuthorChanged || Services.Encode(Doc.Authored.ToSharedRef(),Text,Issue);
			if (PendingShard.IsValid()) PendingShard.Wait();
			if (!Encoded) return FileIssue(Issue,TEXT("shard_too_large"),Pair.Key);
			if (!TextReady) return false;
			Changes.Add({MachineDocument(Pair.Key),Doc.bNew ? TOptional<TArray<uint8>>{} : TOptional<TArray<uint8>>(MoveTemp(Doc.MachineBytes)),MoveTemp(Machine)});
			const bool bPending = !Doc.bCleanBytes && !SameDocumentValue(FJsonValueObject(Doc.Opened),FJsonValueObject(Doc.Authored));
			if (Doc.bAuthorChanged)
			{
				const FTCHARToUTF8 Utf8(*Text,Text.Len());
				TArray<uint8> Bytes;
				Bytes.Append(reinterpret_cast<const uint8*>(Utf8.Get()),Utf8.Length());
				if (!bPending) Draft.DocumentHashes.Add(Pair.Key,FIoHash::HashBuffer(Bytes.GetData(),Bytes.Num()));
				Changes.Add({Pair.Key,Doc.bNew && Doc.AuthorBytes.IsEmpty() ? TOptional<TArray<uint8>>{} : TOptional<TArray<uint8>>(MoveTemp(Doc.AuthorBytes)),MoveTemp(Bytes)});
			}
			else if (!bPending) Draft.DocumentHashes.Add(Pair.Key,FIoHash::HashBuffer(Doc.AuthorBytes.GetData(),Doc.AuthorBytes.Num()));
			if (bPending) Draft.DocumentHashes.Remove(Pair.Key);
		}
		TArray<uint8> Index;
		if (!EncodeBase(Draft,{Draft.Baseline,nullptr,Draft.Target.Bindings},Index)) return FileIssue(Issue,TEXT("draft_write_failed"),TEXT("Could not encode the document index."));
		Changes.Add({BaselineFile,Draft.BaselineBytes,Index});
	TArray<uint8> RemainingReceipt;
	TSharedPtr<FJsonObject> RemainingIntent;
	if (!Draft.SavedReceipt.IsEmpty() && bAcknowledge)
	{
		if (!AcknowledgedFiles.IsEmpty())
		{
			const FCbObjectView Previous(Draft.SavedReceipt.GetData());
			RemainingIntent=MakeShared<FJsonObject>(*Draft.SavedIntent);
			for (const FString& File:AcknowledgedFiles) RemainingIntent->RemoveField(File);
			if (RemainingIntent->Values.IsEmpty()) RemainingIntent.Reset();
			else
			{
				const auto Before=ReadValue(Previous[UTF8TEXT("documents")]);
				FJsonObject Bindings;
				if (Before && Before->Type==EJson::Object) Bindings.Values=Before->AsObject()->Values;
				for (const FString& File:AcknowledgedFiles) Bindings.RemoveField(File);
				RemainingReceipt=EncodeSaved(Previous[UTF8TEXT("package")].AsUuid(),*RemainingIntent,&Bindings);
			}
		}
		Changes.Add({SavedFile,Draft.SavedReceipt,RemainingReceipt.IsEmpty() ? TOptional<TArray<uint8>>{} : TOptional<TArray<uint8>>(RemainingReceipt)});
	}
		if (!Services.Install(Draft.Directory,Changes,Issue)) return false;
		// A second edit in this open call must compare against the index just published.
		Draft.BaselineBytes = MoveTemp(Index);
	if (bAcknowledge)
	{
		Draft.SavedReceipt=MoveTemp(RemainingReceipt);
		Draft.SavedIntent=MoveTemp(RemainingIntent);
	}
		return true;
	}

	bool PublishShards(FDraft& Draft, const IRootProvider& Provider, const IDraftServices& Codec, FIssue& Issue)
	{
		const bool bExpandProperties=Draft.Baseline.IsValid() && !Draft.Baseline->HasField(TEXT("documents"));
		const auto PreviousProperties=Draft.Baseline;
		const auto PreviousBindings=Draft.Target.Bindings;
		struct FWriter final : IShardWriter
		{
			const FString Stage;
			const IDraftServices& Codec;
			TSharedRef<FJsonObject> Files = MakeShared<FJsonObject>();
			TSharedRef<FJsonObject> FileBindings = MakeShared<FJsonObject>();
			TMap<FString,FIoHash> Hashes;
			TSet<FString> Packages;
			double AuthorSeconds = 0, MachineSeconds = 0, WriteSeconds = 0;
			int64 AuthorBytes = 0, MachineBytes = 0;
			FWriter(FString InStage, const IDraftServices& InCodec) : Stage(MoveTemp(InStage)), Codec(InCodec) {}
			void TrackPackage(const FString& Package) override { Packages.Add(Package); }

			// One detached shard at a time: never queue an entire level of live JSON.
			// The worker owns the file/index fields until Drain. TrackPackage is GT-only.
			UE::Tasks::FTask Pending;
			FIssue PendingIssue;
			bool bSucceeded = true;
			~FWriter() override { if (Pending.IsValid()) Pending.Wait(); }

			bool Drain(FIssue& Error)
			{
				if (!Pending.IsValid()) return true;
				Pending.Wait();
				Pending = {};
				if (!bSucceeded) Error = MoveTemp(PendingIssue);
				return bSucceeded;
			}

			bool PutOwned(const FString& File, TSharedRef<FJsonObject>&& Content,
				const TSharedPtr<FJsonObject>& Bindings, FIssue& Error) override
			{
				if (!Drain(Error)) return false;
				Pending = UE::Tasks::Launch(UE_SOURCE_LOCATION, [this, File, Content = MoveTemp(Content), Bindings]()
				{
					bSucceeded = Write(File, Content, Bindings, PendingIssue);
				});
				return true;
			}

			bool Put(const FString& File, const TSharedRef<FJsonObject>& Content,
				const TSharedPtr<FJsonObject>& Bindings, FIssue& Error) override
			{
				return Drain(Error) && Write(File, Content, Bindings, Error);
			}

			bool Write(const FString& File, const TSharedRef<FJsonObject>& Content,
				const TSharedPtr<FJsonObject>& Bindings, FIssue& Error)
			{
				if (File.IsEmpty() || !File.EndsWith(TEXT(".hjson")) || !FPaths::IsRelative(File)
					|| File.Contains(TEXT("..")) || Files->HasField(File))
					return FileIssue(Error, TEXT("ambiguous_shard"), TEXT("The document requires a unique relative business filename."));
				FString Text;
				const double Started = FPlatformTime::Seconds();
				if (!Codec.Encode(Content, Text, Error)) return false;
				AuthorSeconds += FPlatformTime::Seconds() - Started;
				const double BeforeMachine = FPlatformTime::Seconds();
				TArray<uint8> Bytes;
				if (!EncodeShard(*Content,nullptr,Bytes)) return FileIssue(Error,TEXT("shard_too_large"),File);
				if (Bindings) FileBindings->SetObjectField(File,Bindings);
				const double Encoded = FPlatformTime::Seconds();
				MachineSeconds += Encoded - BeforeMachine;
				auto& Disk = IFileManager::Get();
				const FString AuthorPath = Stage / File;
				const FString MachinePath = Stage / MachineDocument(File);
				const FTCHARToUTF8 EncodedText(*Text,Text.Len());
				const auto Author = MakeArrayView(reinterpret_cast<const uint8*>(EncodedText.Get()),EncodedText.Length());
				if (!Disk.MakeDirectory(*FPaths::GetPath(AuthorPath), true) || !Disk.MakeDirectory(*FPaths::GetPath(MachinePath), true)
					|| !FFileHelper::SaveArrayToFile(Author,*AuthorPath)
					|| !FFileHelper::SaveArrayToFile(Bytes, *MachinePath))
					return FileIssue(Error, TEXT("draft_write_failed"), File);
				WriteSeconds += FPlatformTime::Seconds() - Encoded;
				AuthorBytes += Author.Num();
				MachineBytes += Bytes.Num();
				Files->SetBoolField(File, true);
				Hashes.Add(File,FIoHash::HashBuffer(Author.GetData(),Author.Num()));
				return true;
			}
		};
		auto& Disk = IFileManager::Get();
		const FString Stage = Draft.Directory + TEXT(".publishing");
		if (Disk.DirectoryExists(*Stage) || !Disk.MakeDirectory(*(Stage / TEXT(".uai")), true))
			return FileIssue(Issue, TEXT("draft_stage_unavailable"), TEXT("The local publication directory is unavailable."));
		ON_SCOPE_EXIT { Disk.DeleteDirectory(*Stage, false, true); };
		const double Started = FPlatformTime::Seconds();
		FWriter Writer(Stage, Codec);
		if (!Provider.ObserveShards(Draft.Target, Writer, Issue) || !Writer.Drain(Issue)) return false;
		if (!Writer.Files->HasField(Provider.ShardedEntry()))
			return FileIssue(Issue, TEXT("entry_missing"), TEXT("The selected asset did not produce its opening document."));
		auto Index = MakeShared<FJsonObject>();
		Index->SetStringField(TEXT("entry"), Provider.ShardedEntry());
		Index->SetObjectField(TEXT("documents"), Writer.Files);
		if (const int32 Revision=Provider.DocumentRevision(); Revision>0) Index->SetNumberField(TEXT("projection"),Revision);
		TArray<uint8> Base;
		Draft.DocumentHashes = MoveTemp(Writer.Hashes);
		for (const auto& Package : Writer.Packages) Draft.Target.SourcePackages.Add(Package,{});
		TSet<FString> SourceChanges;
		if (!ObserveSourcePackages(Draft.Target,Codec,SourceChanges,Issue)) return false;
		const double CommitStarted = FPlatformTime::Seconds();
		Draft.Target.Bindings = Writer.FileBindings;
		if (bExpandProperties)
		{
			// An existing author file may contain hours of local edits. Keep its exact
			// bytes and its original observation while adding the new native documents.
			if (!Writer.Files->HasField(PropertyFile)) return FileIssue(Issue,TEXT("draft_layout_changed"),TEXT("The new editor could not locate the previously authored properties."));
			if (PreviousBindings) Writer.FileBindings->SetObjectField(PropertyFile,PreviousBindings);
			Draft.DocumentHashes.Remove(PropertyFile);
			Draft.Target.SourcePackages.FindOrAdd(Draft.Target.Package)=FIoHash();
			TArray<FFileChange> Changes;
			for (const auto& Pair:Writer.Files->Values)
			{
				const FString& PairName = UaiJson::Name(Pair.Key);
				TArray<uint8> Machine;
				const FString Path=MachineDocument(PairName);
				if (PairName==PropertyFile)
				{
					if (!EncodeShard(*PreviousProperties,nullptr,Machine)) return FileIssue(Issue,TEXT("draft_write_failed"),PairName);
				}
				else
				{
					TArray<uint8> Author;
					if (!FFileHelper::LoadFileToArray(Author,*(Stage/PairName)) || !FFileHelper::LoadFileToArray(Machine,*(Stage/Path)))
						return FileIssue(Issue,TEXT("draft_write_failed"),PairName);
					Changes.Add({PairName,{},MoveTemp(Author)});
				}
				Changes.Add({Path,{},MoveTemp(Machine)});
			}
			if (!EncodeBase(Draft,{Index,nullptr,Writer.FileBindings},Base)) return FileIssue(Issue,TEXT("draft_write_failed"),BaselineFile);
			Changes.Add({BaselineFile,Draft.BaselineBytes,MoveTemp(Base)});
			if (!Codec.Install(Draft.Directory,Changes,Issue)) return false;
			const FString Directory=Draft.Directory;
			return ReadDraft(Directory,Draft,Codec,Issue);
		}
		if (!EncodeBase(Draft, {Index, nullptr,Writer.FileBindings}, Base))
			return FileIssue(Issue, TEXT("draft_index_encoding_failed"), TEXT("Could not encode the native document index."));
		if (!FFileHelper::SaveArrayToFile(Base, *(Stage / BaselineFile)))
			return FileIssue(Issue, TEXT("draft_index_write_failed"), TEXT("Could not save the native document index before publication."));
		if (!PublishDraft(FPlatformFileManager::Get().GetPlatformFile(), Stage, Draft.Directory, Issue)) return false;
		Draft.Baseline = Index;
		const auto Memory = FPlatformMemory::GetStats();
		UE_LOG(LogTemp, Display, TEXT("Asset edit shard publication author_encode_s=%.6f machine_encode_s=%.6f write_s=%.6f install_s=%.6f total_s=%.6f author_files=%d machine_files=%d author_bytes=%lld machine_bytes=%lld process_peak_physical=%llu"),
			Writer.AuthorSeconds, Writer.MachineSeconds, Writer.WriteSeconds, FPlatformTime::Seconds() - CommitStarted, FPlatformTime::Seconds() - Started,
			Writer.Files->Values.Num(), Writer.Files->Values.Num()+1, Writer.AuthorBytes, Writer.MachineBytes+Base.Num(), Memory.PeakUsedPhysical);
		return true;
	}
}
