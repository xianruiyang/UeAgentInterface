#include "Core/ArtifactPublisher/UeAgentDraftPublication.h"
#include "Core/ArtifactPublisher/UeAgentArtifactGenerationFiles.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/SecureHash.h"
#include "Serialization/CompactBinary.h"
#include "Serialization/CompactBinaryValidation.h"
#include "Serialization/CompactBinaryWriter.h"

namespace UE::UAI::ArtifactPublisher
{
	namespace
	{
		using AssetEdit::FIssue;
		struct FRow
		{
			FString File;
			TArray<uint8> Old;
			TArray<uint8> New;
		};

		bool Fail(FIssue& Issue, const FArtifactPublishError& Error)
		{
			Issue = {Error.Code, Error.PublicMessage};
			return false;
		}

		bool Conflict(FIssue& Issue, const FString& File)
		{
			Issue = {TEXT("draft_source_changed"), TEXT("The draft changed during publication. Its current bytes have been preserved: ") + File};
			return false;
		}

		TArray<uint8> Digest(const TArray<uint8>& Bytes)
		{
			TArray<uint8> Hash;
			Hash.SetNumUninitialized(FSHA1::DigestSize);
			FSHA1::HashBuffer(Bytes.GetData(), Bytes.Num(), Hash.GetData());
			return Hash;
		}

		bool ValidFile(const FString& File)
		{
			return !File.IsEmpty() && FPaths::IsRelative(File) && !File.Contains(TEXT("..")) && !File.Contains(TEXT(":")) &&
				!File.Contains(TEXT("\\")) && !File.StartsWith(TEXT("/")) &&
				(File.EndsWith(TEXT(".hjson")) || (File.StartsWith(TEXT(".uai/")) && File.EndsWith(TEXT(".bin"))));
		}

		TArray<uint8> Journal(const TArray<FRow>& Rows)
		{
			FCbWriter W;
			W.BeginObject(); W.AddInteger(UTF8TEXT("version"), 1); W.BeginArray(UTF8TEXT("files"));
			for (const auto& Row : Rows)
			{
				W.BeginObject(); W.AddString(UTF8TEXT("file"), FStringView(Row.File));
				W.AddBinary(UTF8TEXT("before"), Row.Old.GetData(), Row.Old.Num());
				W.AddBinary(UTF8TEXT("after"), Row.New.GetData(), Row.New.Num());
				W.EndObject();
			}
			W.EndArray(); W.EndObject();
			TArray<uint8> Bytes;
			Bytes.SetNumUninitialized(static_cast<int32>(W.GetSaveSize()));
			W.Save(MakeMemoryView(Bytes.GetData(), Bytes.Num()));
			return Bytes;
		}

		bool ReadJournal(const FString& Stage, TArray<FRow>& Rows, FIssue& Issue)
		{
			TArray<uint8> Bytes;
			const auto Invalid = [&](){ Issue = {TEXT("draft_recovery_invalid"), TEXT("The draft publication record is unreadable. The existing files have been preserved.")}; return false; };
			if (!FFileHelper::LoadFileToArray(Bytes, *(Stage / TEXT("plan.bin"))) || Bytes.IsEmpty()
				|| ValidateCompactBinary(MakeMemoryView(Bytes.GetData(), Bytes.Num()), ECbValidateMode::Default | ECbValidateMode::Padding) != ECbValidateError::None) return Invalid();
			const FCbObjectView Obj(Bytes.GetData());
			if (Obj[UTF8TEXT("version")].AsInt32() != 1 || !Obj[UTF8TEXT("files")].IsArray()) return Invalid();
			TSet<FString> Seen;
			for (auto Entry : Obj[UTF8TEXT("files")].AsArrayView())
			{
				const auto Item = Entry.AsObjectView();
				FRow Row;
				Row.File = FString(Item[UTF8TEXT("file")].AsString());
				if (!ValidFile(Row.File) || Seen.Contains(Row.File) || Row.File.StartsWith(TEXT(".uai/publishing/"))) return Invalid();
				Seen.Add(Row.File);
				auto ReadHash = [&](FCbFieldView Field, TArray<uint8>& Out)
				{
					if (!Field.IsBinary()) return false;
					const FMemoryView View = Field.AsBinaryView();
					if (View.GetSize() == 0) return true;
					if (View.GetSize() != FSHA1::DigestSize) return false;
					Out.Append(static_cast<const uint8*>(View.GetData()), FSHA1::DigestSize);
					return true;
				};
				if (!ReadHash(Item[UTF8TEXT("before")], Row.Old) || !ReadHash(Item[UTF8TEXT("after")], Row.New)) return Invalid();
				Rows.Add(MoveTemp(Row));
			}
			return !Rows.IsEmpty() || Invalid();
		}

		bool Finish(const FString& Directory, const FString& Stage, const TArray<FRow>& Rows, FIssue& Issue)
		{
			auto& Disk = IFileManager::Get();
			FArtifactPublishError Error;
			struct FMove
			{
				TUniquePtr<FGenerationFileGuard> Old;
				TUniquePtr<FGenerationFileGuard> New;
			};
			TArray<FMove> Moves;
			TArray<uint8> Bytes;
			// Acquire and check all changing sources before mutating the first. The base
			// is installed last. A retry recognizes already installed rows by their bytes.
			for (const FRow& Row : Rows)
			{
				auto& Move = Moves.AddDefaulted_GetRef();
				const FString Final = Directory / Row.File, Backup = Stage / TEXT("old") / Row.File;
				if (Disk.FileExists(*Final))
				{
					Move.Old = MakeUnique<FGenerationFileGuard>();
					if (!Move.Old->Open(Final, true, false, Error) || !Move.Old->Read(Bytes, Error)) return Fail(Issue, Error);
					const auto Current = Digest(Bytes);
					if (Current == Row.New) { Move.Old.Reset(); continue; }
					if (Current != Row.Old || Disk.FileExists(*Backup)) return Conflict(Issue, Row.File);
				}
				else if (!Row.Old.IsEmpty() && !Disk.FileExists(*Backup)) return Conflict(Issue, Row.File);
				if (!Row.New.IsEmpty())
				{
					Move.New = MakeUnique<FGenerationFileGuard>();
					if (!Move.New->Open(Stage / TEXT("new") / Row.File, true, false, Error) || !Move.New->Read(Bytes, Error)) return Fail(Issue, Error);
					if (Digest(Bytes) != Row.New) return Conflict(Issue, Row.File);
				}
			}
			if (!Disk.FileExists(*(Stage / TEXT("moving"))) && !WriteGenerationFile(Stage / TEXT("moving"), {1}, Error)) return Fail(Issue, Error);
			for (int32 I = 0; I < Rows.Num(); ++I)
			{
				auto& Move = Moves[I];
				const auto& File = Rows[I].File;
				if (Move.Old && !Move.Old->Rename(Stage / TEXT("old") / File, Error)) return Fail(Issue, Error);
				if (Move.New && !Move.New->Rename(Directory / File, Error)) return Fail(Issue, Error);
			}
			Moves.Reset();
			if (!WriteGenerationFile(Stage / TEXT("done"), {1}, Error)) return Fail(Issue, Error);
			return RemoveGenerationPrivateDirectory(Stage, Error) || Fail(Issue, Error);
		}
	}

	bool RecoverDraftFiles(const FString& Directory, AssetEdit::FIssue& Issue)
	{
		const FString Stage = Directory / TEXT(".uai/publishing");
		auto& Disk = IFileManager::Get();
		if (!Disk.DirectoryExists(*Stage)) return true;
		FArtifactPublishError Error;
		FGenerationPublishLock Lock;
		if (!Lock.Acquire(Directory, Error)) return Fail(Issue, Error);
		if (!Disk.DirectoryExists(*Stage)) return true;
		if (!Disk.FileExists(*(Stage / TEXT("moving"))) || Disk.FileExists(*(Stage / TEXT("done"))))
			return RemoveGenerationPrivateDirectory(Stage, Error) || Fail(Issue, Error);
		TArray<FRow> Rows;
		return ReadJournal(Stage, Rows, Issue) && Finish(Directory, Stage, Rows, Issue);
	}

	bool InstallDraftFiles(const FString& Directory, TArray<AssetEdit::FFileChange>& Changes, AssetEdit::FIssue& Issue)
	{
		Changes.RemoveAll([](const auto& C){ return C.Before == C.After; });
		if (Changes.IsEmpty()) return true;
		// Baseline installation is the last publication step.
		Changes.StableSort([](const auto& A, const auto& B){ return A.File != TEXT(".uai/base.bin") && B.File == TEXT(".uai/base.bin"); });
		FArtifactPublishError Error;
		FGenerationPublishLock Lock;
		if (!Lock.Acquire(Directory, Error)) return Fail(Issue, Error);
		const FString Stage = Directory / TEXT(".uai/publishing");
		if (IFileManager::Get().DirectoryExists(*Stage))
		{ Issue = {TEXT("draft_refresh_pending"), TEXT("The previous draft publication must finish before a new one starts.")}; return false; }
		TArray<FRow> Rows;
		for (const auto& Change : Changes)
		{
			if (!ValidFile(Change.File)) return Conflict(Issue, Change.File);
			FRow Row{Change.File};
			if (Change.Before) Row.Old = Digest(*Change.Before);
			if (Change.After) Row.New = Digest(*Change.After);
			Rows.Add(MoveTemp(Row));
		}
		if (!MakeGenerationDirectory(Stage, Error) || !WriteGenerationFile(Stage / TEXT("plan.bin"), Journal(Rows), Error)) return Fail(Issue, Error);
		for (const auto& Change : Changes)
		{
			if (!MakeGenerationDirectory(FPaths::GetPath(Stage / TEXT("old") / Change.File), Error)
				|| !MakeGenerationDirectory(FPaths::GetPath(Directory / Change.File), Error)
				|| (Change.After && !WriteGenerationFile(Stage / TEXT("new") / Change.File, *Change.After, Error))) return Fail(Issue, Error);
		}
		const bool bFinished = Finish(Directory, Stage, Rows, Issue);
		if (!bFinished && !IFileManager::Get().FileExists(*(Stage / TEXT("moving"))))
			RemoveGenerationPrivateDirectory(Stage, Error);
		return bFinished;
	}
}
