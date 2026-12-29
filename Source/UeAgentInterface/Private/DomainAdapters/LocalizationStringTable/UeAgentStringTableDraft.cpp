#include "DomainAdapters/LocalizationStringTable/UeAgentStringTableDraft.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "UeAgentJsonFields.h"
#include "DomainAdapters/LocalizationStringTable/UeAgentStringTableAuthoringApply.h"
#include "DomainAdapters/LocalizationStringTable/UeAgentStringTableAuthoringState.h"
#include "Internationalization/StringTable.h"
#include "Internationalization/StringTableCore.h"
#include "Utilities/AuthoringCore/UeAgentNativeDocumentDraft.h"
#include "Utilities/AuthoringOperationApply/UeAgentAuthoringOperationCoordinator.h"

namespace UE::UAI::DomainAdapters::LocalizationStringTable
{
namespace
{
using namespace AssetEdit;
class FStringTableWrite final : public IPreparedWrite
{
public:
	FString Path;
	bool bCreate = false;
	TSharedPtr<FJsonObject> Desired;
	bool Run(bool bCheck, HjsonWorkspace::DomainAuthoring::FRootPropertyApplyOutcome& Outcome) const
	{
		UeAgentAuthoringOperationApply::FBackendOptions Options;
		Options.bPreflightOnly = bCheck;
		if (!bCheck) Outcome.FinalReadback = [](auto&) { return true; };
		return ApplyStringTableAuthoring(Path, FGuid::NewGuid().ToString(), Desired, Outcome, &Options, bCreate);
	}
	FWriteResult Commit() override
	{
		HjsonWorkspace::DomainAuthoring::FRootPropertyApplyOutcome Outcome;
		FWriteResult Result;
		Result.bSaved = Run(false, Outcome);
		Result.State = Result.bSaved ? TEXT("saved") : Outcome.Diagnostic.RollbackSucceeded.Get(false)
			? TEXT("restored") : Outcome.Diagnostic.MutationStarted.Get(false) ? TEXT("unknown") : TEXT("not_started");
		if (!Result.bSaved)
		{
			Result.Issue = {Outcome.Diagnostic.Code, Outcome.Diagnostic.PublicMessage};
			Result.Issue.File = TEXT("strings.hjson");
		}
		return Result;
	}
};

class FStringTableDraft final : public FNativeDocumentDraft
{
public:
	FStringTableDraft() : FNativeDocumentDraft(TEXT("string_table"), TEXT("String Table"), TEXT("strings.hjson"), UStringTable::StaticClass()) {}
	bool UsesCompleteMap(const TArray<FString>& Key) const override
	{
		return Key.Num() == 2 && Key[0] == TEXT("entries");
	}
	TArray<FDocumentCollection> Collections() const override
	{
		return {{ShardedEntry(),{TEXT("entries")},TEXT("entry"),false,TEXT("key")}};
	}
	bool Read(UObject& Object, const FTarget&, TSharedPtr<FJsonObject>& Out, FIssue&) const override
	{
		Out = CaptureStringTableState(*CastChecked<UStringTable>(&Object)->GetStringTable());
		auto ByKey = MakeShared<FJsonObject>();
		for (const auto& Row : Out->GetArrayField(TEXT("entries")))
		{
			const auto Record = Row->AsObject();
			const FString Key = Record->GetStringField(TEXT("key"));
			FString Alias = Key;
			for (int32 Number = 2; ByKey->HasField(Alias); ++Number) Alias = Key + TEXT("#") + FString::FromInt(Number);
			if (Alias.Equals(Key, ESearchCase::CaseSensitive)) Record->RemoveField(TEXT("key"));
			ByKey->SetObjectField(Alias, Record);
		}
		Out->SetObjectField(TEXT("entries"), ByKey);
		return true;
	}
	bool Plan(UObject&, const FTarget& Target, const TSharedRef<FJsonObject>& Document, const TArray<FDocumentEdit>&,
		TUniquePtr<IPreparedWrite>& Out, FIssue& Issue) const override
	{
		const TSharedPtr<FJsonObject>* Entries = nullptr;
		if (!Document->TryGetObjectField(TEXT("entries"), Entries))
		{
			Issue.Code = TEXT("string_table_entries_invalid");
			Issue.Message = TEXT("String table entries must be keyed by the native string key.");
			return false;
		}
		TArray<TSharedPtr<FJsonValue>> Records;
		for (const auto& Row : (*Entries)->Values)
		{
			const FString& RowName = UaiJson::Name(Row.Key);
			const TSharedPtr<FJsonObject>* Record = nullptr;
			if (!Row.Value->TryGetObject(Record))
			{
				Issue = {TEXT("string_table_entry_invalid"), TEXT("An entry contains source and metadata, with its key supplied by the enclosing map."), {TEXT("entries"), RowName}};
				return false;
			}
			if (!(*Record)->HasField(TEXT("key"))) (*Record)->SetStringField(TEXT("key"), RowName);
			Records.Add(Row.Value);
		}
		Document->SetArrayField(TEXT("entries"), MoveTemp(Records));
		auto Write = MakeUnique<FStringTableWrite>();
		Write->Path = ObjectPath(Target);
		Write->bCreate = Target.Create.IsValid();
		Write->Desired = Document;
		HjsonWorkspace::DomainAuthoring::FRootPropertyApplyOutcome Outcome;
		if (!Write->Run(true, Outcome)) return UE::UAI::AssetEdit::NativeDraftError(Issue, Outcome.Diagnostic);
		Out = MoveTemp(Write);
		return true;
	}
};
}
void RegisterStringTableDraft()
{
	AssetEdit::RegisterProvider(MakeShared<FStringTableDraft>());
}
}
