#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureImageRetention.h"

#include "Core/ArtifactPublisher/UeAgentArtifactGenerationFiles.h"
#include "Core/ArtifactPublisher/UeAgentFileArtifactPublisher.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "SQLiteDatabase.h"
#include "SQLitePreparedStatement.h"
#if PLATFORM_WINDOWS
#include "Windows/WindowsHWrapper.h"
#endif

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
namespace
{
	using namespace ArtifactPublisher;

	struct FMember
	{
		FString Operation, Path, Artifact, Owner, FileIdentity, MarkerIdentity;
	};

	struct FLegacyMember
	{
		FMember Member;
		FString MarkerHash;
		int64 ImageBytes = 0, MarkerBytes = 0;
	};
	constexpr uint8 PngHeader[] = {0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a};

	struct FLegacyBatch
	{
		FDateTime Cutoff;
		TArray<FString> Names;
		TArray<FLegacyMember> Members;
		int32 NextName = 0, NextMember = 0, Registered = 0, Fresh = 0, Unverified = 0;
		int32 Selected = 0, RemovedImages = 0, RemovedMarkers = 0, Changed = 0, Unavailable = 0;
		int64 ImageBytes = 0, MarkerBytes = 0, DeletedImageBytes = 0, DeletedMarkerBytes = 0;
		bool bScanned = false, bCommitted = false;
	};

	bool ReadUtc(const FString& Text, FDateTime& Out)
	{
		if (Text.Len() < 20 || !Text.EndsWith(TEXT("Z"), ESearchCase::CaseSensitive)) return false;
		const FString Seconds = Text.Left(19);
		if (!FDateTime::ParseIso8601(*(Seconds + TEXT("Z")), Out)
			|| Out.ToString(TEXT("%Y-%m-%dT%H:%M:%S")) != Seconds) return false;
		if (Text.Len() == 20) return true;
		const FString Fraction = Text.Mid(20, Text.Len() - 21);
		if (Text[19] != '.' || Fraction.IsEmpty() || Fraction.Len() > 7 || !Fraction.IsNumeric()) return false;
		int64 Ticks = 0;
		for (const TCHAR Digit : Fraction)
		{
			if (Digit < '0' || Digit > '9') return false;
			Ticks = Ticks * 10 + Digit - '0';
		}
		for (int32 Index = Fraction.Len(); Index < 7; ++Index) Ticks *= 10;
		Out += FTimespan(Ticks);
		return true;
	}

	bool BoundFacts(FGenerationFileGuard& File, const FString& Path, FDateTime& Modified, int64& Size)
	{
#if PLATFORM_WINDOWS
		BY_HANDLE_FILE_INFORMATION Info{};
		if (!GetFileInformationByHandle(File.GetCurrentReadHandle(Path), &Info) || Info.nNumberOfLinks != 1)
			return false;
		ULARGE_INTEGER Value;
		Value.HighPart = Info.ftLastWriteTime.dwHighDateTime;
		Value.LowPart = Info.ftLastWriteTime.dwLowDateTime;
		Modified = FDateTime(1601, 1, 1) + FTimespan(static_cast<int64>(Value.QuadPart));
		Value.HighPart = Info.nFileSizeHigh;
		Value.LowPart = Info.nFileSizeLow;
		Size = static_cast<int64>(Value.QuadPart);
		return true;
#else
		return false;
#endif
	}

	template<class... T>
	bool Execute(FSQLiteDatabase& Db, const TCHAR* Sql, const T&... Values)
	{
		FSQLitePreparedStatement Stmt(Db, Sql);
		int32 Index = 1;
		return Stmt.IsValid() && (Stmt.SetBindingValueByIndex(Index++, Values) && ...) && Stmt.Execute();
	}

	bool InTransaction(FSQLiteDatabase& Db, TFunctionRef<bool()> Body)
	{
		if (!Db.Execute(TEXT("BEGIN IMMEDIATE"))) return false;
		if (Body() && Db.Execute(TEXT("COMMIT"))) return true;
		Db.Execute(TEXT("ROLLBACK"));
		return false;
	}

	// Hold the same ordinary file during verification and removal. The reader's
	// share mode prevents acquiring DELETE access while materialize is copying.
	FString FileIdentity(FGenerationFileGuard& Guard, const FString& Path)
	{
#if PLATFORM_WINDOWS
		BY_HANDLE_FILE_INFORMATION Info{};
		if (GetFileInformationByHandle(Guard.GetCurrentReadHandle(Path), &Info))
			return FString::Printf(TEXT("%08x:%08x%08x:%08x%08x:%08x%08x"), Info.dwVolumeSerialNumber,
				Info.nFileIndexHigh, Info.nFileIndexLow, Info.ftLastWriteTime.dwHighDateTime,
				Info.ftLastWriteTime.dwLowDateTime, Info.nFileSizeHigh, Info.nFileSizeLow);
#endif
		return {};
	}

	bool IsDefinitelyAbsent(const FString& Path)
	{
#if PLATFORM_WINDOWS
		if (GetFileAttributesW(*Path) == INVALID_FILE_ATTRIBUTES)
		{
			const DWORD Error = GetLastError();
			return Error == ERROR_FILE_NOT_FOUND || Error == ERROR_PATH_NOT_FOUND;
		}
#endif
		return false;
	}

	bool MatchesMarker(FGenerationFileGuard& Guard, const FMember& Member)
	{
		TArray<uint8> Bytes;
		FArtifactPublishError Error;
		if (!Guard.Read(Bytes, Error) || Bytes.IsEmpty()) return false;
		FString Text;
		FFileHelper::BufferToString(Text, Bytes.GetData(), Bytes.Num());
		TSharedPtr<FJsonObject> Object;
		FString Artifact, Owner, Locator;
		return FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Object) && Object.IsValid()
			&& Object->TryGetStringField(TEXT("artifact_id"), Artifact) && Artifact == Member.Artifact
			&& Object->TryGetStringField(TEXT("publisher_owner_id"), Owner) && Owner == Member.Owner
			&& Object->TryGetStringField(TEXT("locator"), Locator) && FPaths::IsSamePath(Locator, Member.Path);
	}

	bool Observe(FMember& Member, FGenerationFileGuard& File, FGenerationFileGuard& Marker)
	{
		const FString MarkerPath = GetFileArtifactOwnerMarkerPath(Member.Path);
		if (!MatchesMarker(Marker, Member)) return false;
		Member.FileIdentity = FileIdentity(File, Member.Path);
		Member.MarkerIdentity = FileIdentity(Marker, MarkerPath);
		return !Member.FileIdentity.IsEmpty() && !Member.MarkerIdentity.IsEmpty();
	}

	enum class ERemoval { Removed, Superseded, Retry };

	ERemoval Retire(const FMember& Member, const FLegacyMember* Legacy = nullptr,
		bool* RemovedImage = nullptr, bool* RemovedMarker = nullptr)
	{
		const FString MarkerPath = GetFileArtifactOwnerMarkerPath(Member.Path);
		FGenerationFileGuard Marker, File;
		FArtifactPublishError Error;
		if (!Marker.Open(MarkerPath, true, false, Error))
		{
			if (Legacy) return ERemoval::Superseded;
			if (!IsDefinitelyAbsent(MarkerPath)) return ERemoval::Retry;
			return IsDefinitelyAbsent(Member.Path) ? ERemoval::Removed : ERemoval::Superseded;
		}
		const FString MarkerId = FileIdentity(Marker, MarkerPath);
		if (MarkerId.IsEmpty()) return ERemoval::Retry;
		if (MarkerId != Member.MarkerIdentity) return ERemoval::Superseded;
		if (!Legacy && !MatchesMarker(Marker, Member)) return ERemoval::Retry;
		if (File.Open(Member.Path, true, false, Error))
		{
			const FString ImageId = FileIdentity(File, Member.Path);
			if (ImageId.IsEmpty()) return ERemoval::Retry;
			if (ImageId != Member.FileIdentity) return ERemoval::Superseded;
			if (Legacy)
			{
				FDateTime Modified;
				int64 Size;
				FVerifiedFileArtifactOwner Actual;
				if (!BoundFacts(File, Member.Path, Modified, Size) || Size != Legacy->ImageBytes
					|| !BoundFacts(Marker, MarkerPath, Modified, Size) || Size != Legacy->MarkerBytes
					|| !TryReadVerifiedFileOwner(Member.Path, PngHeader, File, Marker, Actual)
					|| Actual.MarkerHash != Legacy->MarkerHash || Actual.ArtifactId != Member.Artifact || Actual.PublisherOwnerId != Member.Owner)
					return ERemoval::Superseded;
			}
			if (!File.Remove(Error)) return ERemoval::Retry;
			if (RemovedImage) *RemovedImage = true;
		}
		else if (Legacy || !IsDefinitelyAbsent(Member.Path)) return ERemoval::Retry;
		if (!Marker.Remove(Error)) return ERemoval::Retry;
		if (RemovedMarker) *RemovedMarker = true;
		return ERemoval::Removed;
	}

	void InspectLegacy(const FString& Path, const TSet<FString>& Registered, FLegacyBatch& Batch)
	{
		if (Registered.Contains(Path.ToLower())) { ++Batch.Registered; return; }
		const FString MarkerPath = GetFileArtifactOwnerMarkerPath(Path);
		FGenerationFileGuard File, Marker;
		FArtifactPublishError Error;
		FLegacyMember Row;
		FDateTime ImageTime, MarkerTime;
		if (!File.Open(Path, false, false, Error) || !Marker.Open(MarkerPath, false, false, Error)
			|| !BoundFacts(File, Path, ImageTime, Row.ImageBytes) || !BoundFacts(Marker, MarkerPath, MarkerTime, Row.MarkerBytes)
			|| Row.MarkerBytes > 64 * 1024)
		{ ++Batch.Unverified; return; }
		if (ImageTime >= Batch.Cutoff || MarkerTime >= Batch.Cutoff) { ++Batch.Fresh; return; }
		FVerifiedFileArtifactOwner Verified;
		if (!TryReadVerifiedFileOwner(Path, PngHeader, File, Marker, Verified)
			|| !(Verified.PublisherOwnerId.StartsWith(TEXT("pie-runtime-scenario:"), ESearchCase::CaseSensitive)
				|| Verified.PublisherOwnerId.StartsWith(TEXT("long-running-session:"), ESearchCase::CaseSensitive)))
		{ ++Batch.Unverified; return; }
		Row.Member = {FString(), Path, Verified.ArtifactId, Verified.PublisherOwnerId, FileIdentity(File, Path), FileIdentity(Marker, MarkerPath)};
		Row.MarkerHash = MoveTemp(Verified.MarkerHash);
		if (Row.Member.FileIdentity.IsEmpty() || Row.Member.MarkerIdentity.IsEmpty()) { ++Batch.Unverified; return; }
		Batch.ImageBytes += Row.ImageBytes;
		Batch.MarkerBytes += Row.MarkerBytes;
		++Batch.Selected;
		Batch.Members.Add(MoveTemp(Row));
	}

	void Describe(const FLegacyBatch& Batch, FJsonObject& Result)
	{
		const TCHAR* Phase = !Batch.bScanned ? TEXT("previewing") : !Batch.bCommitted ? TEXT("planned")
			: Batch.NextMember < Batch.Selected ? TEXT("removing") : TEXT("finished");
		Result.SetStringField(TEXT("status"), Phase);
		Result.SetNumberField(TEXT("scanned"), Batch.NextName);
		Result.SetNumberField(TEXT("selected_images"), Batch.Selected);
		Result.SetNumberField(TEXT("image_bytes"), Batch.ImageBytes);
		Result.SetNumberField(TEXT("marker_bytes"), Batch.MarkerBytes);
		Result.SetNumberField(TEXT("registered"), Batch.Registered);
		Result.SetNumberField(TEXT("fresh"), Batch.Fresh);
		Result.SetNumberField(TEXT("unverified"), Batch.Unverified);
		Result.SetNumberField(TEXT("removed_images"), Batch.RemovedImages);
		Result.SetNumberField(TEXT("removed_markers"), Batch.RemovedMarkers);
		Result.SetNumberField(TEXT("removed_image_bytes"), Batch.DeletedImageBytes);
		Result.SetNumberField(TEXT("removed_marker_bytes"), Batch.DeletedMarkerBytes);
		Result.SetNumberField(TEXT("changed_since_preview"), Batch.Changed);
		Result.SetNumberField(TEXT("unavailable"), Batch.Unavailable);
	}
}

struct FCaptureImageRetention::FState
{
	explicit FState(FString InRoot) : Root(FPaths::ConvertRelativePathToFull(InRoot)),
		DbPath(Root / TEXT("CaptureRetention.sqlite3")) {}
	~FState() { if (Db.IsValid()) Db.Close(); }

	bool Open(bool bCreate)
	{
		if (Db.IsValid()) return true;
		if (!bCreate && !IFileManager::Get().FileExists(*DbPath)) return false;
		if (!IFileManager::Get().MakeDirectory(*Root, true) || !Db.Open(*DbPath)) return false;
		// A single project store indexes terminal batches. No image-directory or
		// legacy-marker scan is needed after startup or while polling.
		if (Db.Execute(TEXT("PRAGMA journal_mode=WAL"))
			&& Db.Execute(TEXT("CREATE TABLE IF NOT EXISTS batches (op TEXT PRIMARY KEY, due INTEGER)"))
			&& Db.Execute(TEXT("CREATE INDEX IF NOT EXISTS due_batches ON batches(due)"))
			&& Db.Execute(TEXT("CREATE TABLE IF NOT EXISTS images (path TEXT PRIMARY KEY, op TEXT NOT NULL, artifact TEXT NOT NULL, owner TEXT NOT NULL, file_id TEXT NOT NULL, marker_id TEXT NOT NULL, retry INTEGER DEFAULT 0)"))
			&& Db.Execute(TEXT("CREATE INDEX IF NOT EXISTS batch_images ON images(op,retry)"))) return true;
		Db.Close();
		return false;
	}

	bool SaveMember(const FMember& Member)
	{
		return Open(true) && InTransaction(Db, [&] {
			return Execute(Db, TEXT("INSERT OR IGNORE INTO batches(op) VALUES(?)"), Member.Operation)
				&& Execute(Db, TEXT("INSERT OR REPLACE INTO images(path,op,artifact,owner,file_id,marker_id) VALUES(?,?,?,?,?,?)"),
					Member.Path, Member.Operation, Member.Artifact, Member.Owner, Member.FileIdentity, Member.MarkerIdentity);
		});
	}

	bool SaveTerminal(const FString& Op, int64 Due)
	{
		return Open(true) && Execute(Db, TEXT("UPDATE batches SET due=COALESCE(due,?) WHERE op=?"), Due, Op);
	}

	void RetryPending()
	{
		for (int32 Index = FMath::Min(15, PendingMembers.Num() - 1); Index >= 0; --Index)
		{
			if (SaveMember(PendingMembers[Index])) PendingMembers.RemoveAtSwap(Index);
		}
		int32 Attempts = 0;
		for (auto It = PendingTerminal.CreateIterator(); It && Attempts < 16; ++It, ++Attempts)
		{
			const bool bAwaitingMember = PendingMembers.ContainsByPredicate(
				[&](const FMember& Member){ return Member.Operation == It.Key(); });
			if (!bAwaitingMember && SaveTerminal(It.Key(), It.Value())) It.RemoveCurrent();
		}
	}

	FString Root, DbPath;
	FCriticalSection Mutex;
	FSQLiteDatabase Db;
	TSet<FString> Active;
	TArray<FMember> PendingMembers;
	TMap<FString,int64> PendingTerminal;
	TMap<FString, FLegacyBatch> LegacyBatches;

	bool ReadRegistered(TSet<FString>& Out)
	{
		if (!Open(false) && !IsDefinitelyAbsent(DbPath)) return false;
		if (Db.IsValid())
		{
			FSQLitePreparedStatement Rows(Db, TEXT("SELECT path FROM images"));
			if (!Rows.IsValid()) return false;
			ESQLitePreparedStatementStepResult Step;
			while ((Step = Rows.Step()) == ESQLitePreparedStatementStepResult::Row)
			{
				FString Path;
				if (!Rows.GetColumnValueByIndex(0, Path)) return false;
				Out.Add(Path.ToLower());
			}
			if (Step != ESQLitePreparedStatementStepResult::Done) return false;
		}
		for (const FMember& Member : PendingMembers) Out.Add(Member.Path.ToLower());
		return true;
	}
};

FCaptureImageRetention::FCaptureImageRetention(FString Root) : State(MakeUnique<FState>(MoveTemp(Root))) {}
FCaptureImageRetention::~FCaptureImageRetention() = default;

void FCaptureImageRetention::Close()
{
	FScopeLock Lock(&State->Mutex);
	State->RetryPending();
	if (!State->PendingMembers.IsEmpty() || !State->PendingTerminal.IsEmpty())
		UE_LOG(LogTemp, Warning, TEXT("UAI capture retention: %d publications and %d terminal records remain unwritten at shutdown; their files are retained."),
			State->PendingMembers.Num(), State->PendingTerminal.Num());
	if (State->Db.IsValid()) State->Db.Close();
}

FCaptureImageRetention& FCaptureImageRetention::Production()
{
	static FCaptureImageRetention Store(FPaths::ProjectSavedDir() / TEXT("UeAgentInterface/LongRunningSession"));
	return Store;
}

FString FCaptureImageRetention::GetArtifactDirectory() const { return State->Root / TEXT("Artifacts"); }

bool FCaptureImageRetention::MaintainLegacyBatch(const FString& Caller, const FJsonObject& Request,
	FJsonObject& Result, FString& Error)
{
	FString Action, Before;
	FDateTime Cutoff;
	if (!Request.TryGetStringField(TEXT("action"), Action) || !(Action == TEXT("preview") || Action == TEXT("commit"))
		|| !Request.TryGetStringField(TEXT("before_utc"), Before) || !ReadUtc(Before, Cutoff)
		|| Cutoff > FDateTime::UtcNow() - FTimespan::FromDays(1))
	{ Error = TEXT("Supply preview or commit and a UTC cutoff at least one day old."); return false; }
	const bool bPreview = Action == TEXT("preview");
	FScopeLock Lock(&State->Mutex);
	FGenerationDirectoryScope Scope;
	FGenerationFileGuard Directory;
	FArtifactPublishError GuardError;
	const FString Root = GetArtifactDirectory();
	if (!Directory.Open(Root, false, true, GuardError))
	{ Error = TEXT("The owned artifact directory is unavailable."); return false; }
	FLegacyBatch* Batch = State->LegacyBatches.Find(Caller);
	if (!Batch || Batch->Cutoff != Cutoff)
	{
		if (!bPreview) { Error = TEXT("Preview this cutoff completely before committing."); return false; }
		FLegacyBatch New;
		New.Cutoff = Cutoff;
		IFileManager::Get().FindFiles(New.Names, *(Root / TEXT("*.png")), true, false);
		New.Names.RemoveAll([](const FString& Name)
		{
			FGuid Digits;
			return Name.Len() != 36 || !Name.EndsWith(TEXT(".png"), ESearchCase::CaseSensitive)
				|| !FGuid::ParseExact(Name.Left(32), EGuidFormats::Digits, Digits);
		});
		Batch = &State->LegacyBatches.Add(Caller, MoveTemp(New));
	}
	if (bPreview && Batch->bScanned) { Describe(*Batch, Result); return true; }
	if (!bPreview)
	{
		double Count = -1, Bytes = -1;
		if (!Batch->bScanned || !Request.TryGetNumberField(TEXT("expected_images"), Count)
			|| !Request.TryGetNumberField(TEXT("expected_image_bytes"), Bytes)
			|| Count != Batch->Selected || Bytes != Batch->ImageBytes)
		{ Error = TEXT("Commit requires the exact image count and image bytes of the reviewed preview."); return false; }
		Batch->bCommitted = true;
		if (Batch->NextMember == Batch->Selected) { Describe(*Batch, Result); return true; }
	}
	TSet<FString> Registered;
	if (!State->ReadRegistered(Registered))
	{ Error = TEXT("Cannot confirm the current capture registration index."); return false; }
	const double Deadline = FPlatformTime::Seconds() + 0.6;
	for (int32 Slice = 0; Slice < 512 && FPlatformTime::Seconds() < Deadline; ++Slice)
	{
		if (bPreview)
		{
			if (Batch->NextName == Batch->Names.Num()) break;
			InspectLegacy(Root / Batch->Names[Batch->NextName++], Registered, *Batch);
		}
		else
		{
			if (Batch->NextMember == Batch->Selected) break;
			const FLegacyMember& Row = Batch->Members[Batch->NextMember++];
			if (Registered.Contains(Row.Member.Path.ToLower())) { ++Batch->Changed; continue; }
			bool RemovedImage = false, RemovedMarker = false;
			const ERemoval Outcome = Retire(Row.Member, &Row, &RemovedImage, &RemovedMarker);
			if (RemovedImage) { ++Batch->RemovedImages; Batch->DeletedImageBytes += Row.ImageBytes; }
			if (RemovedMarker) { ++Batch->RemovedMarkers; Batch->DeletedMarkerBytes += Row.MarkerBytes; }
			if (Outcome == ERemoval::Superseded) ++Batch->Changed;
			if (Outcome == ERemoval::Retry) ++Batch->Unavailable;
		}
	}
	if (bPreview && Batch->NextName == Batch->Names.Num()) { Batch->bScanned = true; Batch->Names.Empty(); }
	if (!bPreview && Batch->NextMember == Batch->Selected) Batch->Members.Empty();
	Describe(*Batch, Result);
	return true;
}

bool FCaptureImageRetention::RecordPublication(const FString& Op, const ArtifactPublisher::FFileArtifactReference& Artifact,
	ArtifactPublisher::FGenerationFileGuard& VerifiedFile, ArtifactPublisher::FGenerationFileGuard& VerifiedMarker)
{
	FMember Member{Op, Artifact.GetLocator(), Artifact.GetArtifactId(), Artifact.GetPublisherOwnerId()};
	if (!FPaths::IsSamePath(FPaths::GetPath(Member.Path), GetArtifactDirectory())) return false;
	// An unbound file must never be adopted later under a reused pathname.
	if (!Observe(Member, VerifiedFile, VerifiedMarker)) return false;
	FScopeLock Lock(&State->Mutex);
	State->Active.Add(Op);
	if (State->SaveMember(Member)) return true;
	State->PendingMembers.Add(MoveTemp(Member));
	return false;
}

void FCaptureImageRetention::OnTerminal(const FString& Op, FDateTime Utc)
{
	FScopeLock Lock(&State->Mutex);
	if (!State->Active.Remove(Op)) return;
	const int64 Due = (Utc + FTimespan::FromDays(1)).GetTicks();
	if (State->PendingMembers.ContainsByPredicate([&](const FMember& M){ return M.Operation == Op; })
		|| !State->SaveTerminal(Op, Due)) State->PendingTerminal.Add(Op, Due);
}

void FCaptureImageRetention::CollectDue(FDateTime Now)
{
	const int64 Time = Now.GetTicks();
	TArray<FMember> Candidates;
	{
		FScopeLock Lock(&State->Mutex);
		State->RetryPending();
		if (!State->Open(false)) return;
		FSQLitePreparedStatement Rows(State->Db, TEXT("SELECT i.op,i.path,i.artifact,i.owner,i.file_id,i.marker_id FROM batches b JOIN images i ON i.op=b.op WHERE b.due<=? AND i.retry<=? ORDER BY b.due LIMIT 16"));
		if (!Rows.IsValid() || !Rows.SetBindingValueByIndex(1, Time) || !Rows.SetBindingValueByIndex(2, Time)) return;
		while (Rows.Step() == ESQLitePreparedStatementStepResult::Row)
		{
			FMember Member;
			if (Rows.GetColumnValueByIndex(0, Member.Operation) && Rows.GetColumnValueByIndex(1, Member.Path)
				&& Rows.GetColumnValueByIndex(2, Member.Artifact) && Rows.GetColumnValueByIndex(3, Member.Owner)
				&& Rows.GetColumnValueByIndex(4, Member.FileIdentity) && Rows.GetColumnValueByIndex(5, Member.MarkerIdentity))
				Candidates.Add(MoveTemp(Member));
		}
	}
	for (const FMember& M : Candidates)
	{
		const ERemoval Result = FPaths::IsSamePath(FPaths::GetPath(M.Path), GetArtifactDirectory())
			? Retire(M) : ERemoval::Superseded;
		FScopeLock Lock(&State->Mutex);
		if (Result == ERemoval::Retry)
		{
			Execute(State->Db, TEXT("UPDATE images SET retry=? WHERE path=? AND marker_id=?"),
				(Now + FTimespan::FromMinutes(1)).GetTicks(), M.Path, M.MarkerIdentity);
			continue;
		}
		InTransaction(State->Db, [&]{
			return Execute(State->Db,TEXT("DELETE FROM images WHERE path=? AND marker_id=?"), M.Path, M.MarkerIdentity)
				&& Execute(State->Db,TEXT("DELETE FROM batches WHERE op=? AND NOT EXISTS(SELECT 1 FROM images WHERE op=?)"), M.Operation, M.Operation);
		});
	}
}
}
