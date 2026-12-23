#include "Core/AssetPreview/UeAgentPreviewDraft.h"
#include "Core/AssetPreview/UeAgentAssetPreviewState.h"
#include "Core/HjsonWorkspace/UeAgentHjsonWorkspace.h"
#include "Composition/HjsonImport/UeAgentPreviewWorkspaceApply.h"
#include "UeAgentAssetPreviewDraft.h"
#include "Utilities/AuthoringCore/UeAgentDetailsAuthoringService.h"
#include "Misc/PackageName.h"

namespace UE::UAI::AssetPreview
{
using namespace AssetEdit;
using namespace Composition::HjsonImport;
namespace
{
using FObject=TSharedPtr<FJsonObject>;
using FValue=TSharedPtr<FJsonValue>;
using FEntry=UeAgentAuthoringState::FStateEntry;
bool Fail(AssetEdit::FIssue& Issue,const Contract::FDiagnostic& Cause)
{ Issue.Code=Cause.Code;Issue.Message=Cause.PublicMessage;return false; }
UObject* Asset(const FTarget& Target)
{
	if (Target.Create) return nullptr;
	const FString Path=Target.Package+TEXT(".")+FPackageName::GetShortName(Target.Package);
	return LoadObject<UObject>(nullptr,*Path);
}
FString FileFor(const FEntry& Entry)
{ return Entry.TargetIdentity.GetSelector(TEXT("preview_target"))/ (GroupFromSemantic(Entry.SemanticId)+TEXT(".hjson")); }
class FPreviewWrite final : public IPreparedWrite
{
public:
	FPreviewWorkspaceApply Prepared;
	FWriteResult Commit() override
	{
		FWriteResult Result;
		HjsonWorkspace::FWorkspaceError Error;
		if (Prepared.Apply(Error)) {Result.bSaved=true;Result.State=TEXT("applied");}
		else
		{
			Fail(Result.Issue,Error.GetDiagnostic());
			HjsonWorkspace::FWorkspaceError Recovery;
			Result.State=Prepared.Rollback(Recovery) ? TEXT("restored") : TEXT("unknown");
		}
		return Result;
	}
};
class FPreviewDraft final : public IDocumentProvider
{
public:
	FString TypeId() const override {return TEXT("asset_preview");}
	const TCHAR* ShardedEntry() const override {return TEXT("index.hjson");}
	bool Supports(const UClass& Class) const override {return SupportsNativeConfiguration(Class.GetDefaultObject());}
	FObject CreationCandidate(const FString&) const override {return nullptr;}
	bool MatchesCreation(const FJsonObject&) const override {return false;}
	bool CaptureDocuments(const FTarget& Target,const TSet<FString>* Selected,IShardWriter& Writer,FIssue& Issue) const override
	{
		UObject* Object=Asset(Target);
		if (!Object) {Issue={TEXT("preview_target_missing"),TEXT("Preview requires an existing asset.")};return false;}
		TArray<FEntry> Entries;Contract::FDiagnostic Cause;
		if (!CaptureNativeConfiguration(*Object,Entries,Cause)) return Fail(Issue,Cause);
		auto Index=MakeShared<FJsonObject>();
		TMap<FString,FObject> Files;
		for (const auto& Entry:Entries)
		{
			const auto Descriptor=UeAgentDetailsAuthoringService::BuildPropertyDescriptor(Entry);
			if (!Descriptor || !Descriptor->HasField(TEXT("value"))) continue;
			const auto File=FileFor(Entry);
			const FString TargetName=Entry.TargetIdentity.GetSelector(TEXT("preview_target"));
			const FObject* Groups=nullptr;
			if (!Index->TryGetObjectField(TargetName,Groups)) Index->SetObjectField(TargetName,MakeShared<FJsonObject>());
			Index->GetObjectField(TargetName)->SetStringField(GroupFromSemantic(Entry.SemanticId),File);
			if (Selected && !Selected->Contains(File)) continue;
			auto& Doc=Files.FindOrAdd(File);if (!Doc) Doc=MakeShared<FJsonObject>();
			auto Row=MakeShared<FJsonObject>();
			Row->SetField(TEXT("value"),Descriptor->TryGetField(TEXT("value")));
			Row->SetStringField(TEXT("scope"),Entry.Constraints.FindRef(TEXT("scope")));
			if (const FString Profile=Entry.TargetIdentity.GetSelector(TEXT("preview_profile"));!Profile.IsEmpty()) Row->SetStringField(TEXT("profile"),Profile);
			Doc->SetObjectField(Entry.TargetIdentity.GetSelector(TEXT("property_path")),Row);
		}
		const auto Binding=MakeShared<FJsonObject>();
		if ((!Selected || Selected->Contains(ShardedEntry())) && !Writer.Put(ShardedEntry(),Index,Binding,Issue)) return false;
		for (const auto& Pair:Files) if (!Writer.Put(Pair.Key,Pair.Value.ToSharedRef(),Binding,Issue)) return false;
		return true;
	}
	bool ChangesSince(const FTarget& Target,const FString&,const TSet<FString>&,TArray<FDocumentEdit>& Changes,FIssue&) const override
	{
		Changes.Add({ShardedEntry(),{}});
		if (const auto* Object=Asset(Target))
			for (const auto& Name:GetTargets(Object)) for (const auto* Group:{TEXT("view"),TEXT("display"),TEXT("subject"),TEXT("environment"),TEXT("post_process"),TEXT("playback"),TEXT("simulation"),TEXT("image"),TEXT("audio"),TEXT("widget"),TEXT("capture")}) Changes.Add({Name/(FString(Group)+TEXT(".hjson")),{}});
		return true;
	}
	bool PrepareEdits(const FTarget& Target,const TArray<FDocumentEdit>& Changes,TUniquePtr<IPreparedWrite>& Out,FIssue& Issue) const override
	{
		auto* Object=Asset(Target);
		if (!Object) {Issue={TEXT("preview_target_missing"),TEXT("Preview requires an existing asset.")};return false;}
		TArray<FEntry> Entries;Contract::FDiagnostic Cause;
		if (!CaptureNativeConfiguration(*Object,Entries,Cause)) return Fail(Issue,Cause);
		TArray<FNativePreviewEdit> Edits;
		for (const auto& Change:Changes)
		{
			Issue.File=Change.File;Issue.Key=Change.Key;
			if (Change.Key.Num()<2 || Change.Key[1]!=TEXT("value")) {Issue.Code=TEXT("preview_rule_read_only");Issue.Message=TEXT("Select the value of a native preview field.");return false;}
			const auto* Owner=Entries.FindByPredicate([&](const FEntry& E){return FileFor(E)==Change.File && E.TargetIdentity.GetSelector(TEXT("property_path"))==Change.Key[0];});
			if (!Owner) {Issue.Code=TEXT("preview_field_unavailable");Issue.Message=TEXT("The native preview no longer supports this field.");return false;}
			const auto& Identity=Owner->TargetIdentity;
			auto Record=UeAgentDetailsAuthoringService::BuildPropertyDescriptor(*Owner);
			if (!Record) {Issue.Code=TEXT("preview_field_unavailable");Issue.Message=TEXT("The selected preview field is read-only.");return false;}
			FNativePreviewEdit* Found=Edits.FindByPredicate([&](const auto& E){return E.Source==Change.File && E.Descriptor->AsObject()->GetStringField(TEXT("property_path"))==Change.Key[0];});
			if (!Found)
			{
				auto Descriptor=MakeShared<FJsonObject>();
				Descriptor->SetStringField(TEXT("property_path"),Change.Key[0]);
				Descriptor->SetField(TEXT("value"),Record->TryGetField(TEXT("value")));
				Found=&Edits.Add_GetRef({Change.File,Identity.GetSelector(TEXT("asset_path")),Identity.GetSelector(TEXT("preview_target")),Identity.GetSelector(TEXT("preview_local_group")),Identity.GetSelector(TEXT("preview_profile_index")),Identity.GetSelector(TEXT("preview_profile")),MakeShared<FJsonValueObject>(Descriptor)});
			}
			TArray<FString> Path=Change.Key;Path.RemoveAt(0);
			WriteDraftValue(Found->Descriptor->AsObject(),Path,Change.Desired);
		}
		auto Plan=MakeUnique<FPreviewWrite>();HjsonWorkspace::FWorkspaceError Error;
		if (!Plan->Prepared.PrepareNative(Edits,Error)) return Fail(Issue,Error.GetDiagnostic());
		Out=MoveTemp(Plan);return true;
	}
};
}
void RegisterPreviewDraft() {SetPreviewDraftProvider(MakeShared<FPreviewDraft>());}
}
