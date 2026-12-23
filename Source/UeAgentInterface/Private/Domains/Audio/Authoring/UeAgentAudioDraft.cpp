#include "Domains/Audio/Authoring/UeAgentAudioDraft.h"
#include "Composition/HjsonImport/UeAgentReflectedObjectRecord.h"
#include "Core/ContentDiscovery/UeAgentDraftCandidateSelector.h"
#include "Domains/Audio/Authoring/UeAgentAudioAuthoringApplyProvider.h"
#include "Domains/Audio/Authoring/UeAgentAudioAuthoringRegistration.h"
#include "MetasoundSource.h"
#include "Metasound.h"
#include "QueryOwners/AudioGraph/UeAgentAudioGraphCandidateQuery.h"
#include "Sound/SoundCue.h"
#include "Sound/SoundNode.h"
#include "UObject/Package.h"
#include "Utilities/AuthoringCore/UeAgentNativeDocumentDraft.h"
#include "Utilities/AuthoringCore/UeAgentNativeGraphDraftLayout.h"

namespace UeAgentAudioAuthoring
{
using namespace UE::UAI;
using namespace AssetEdit;
namespace
{
using FObject=TSharedPtr<FJsonObject>;
using FValue=TSharedPtr<FJsonValue>;
bool Failed(FIssue& Issue,const Contract::FDiagnostic& Cause)
{Issue.Code=Cause.Code;Issue.Message=Cause.PublicMessage;return false;}
class FAudioWrite final : public IPreparedWrite
{
public:
	FAssetApplyRequest Request;
	FObject FactoryGraph;
	FWriteResult Commit() override
	{
		FAssetApplyResult Actual;FWriteResult Result;
		Result.bSaved=ExecuteAssetDraft(Request,Actual,FactoryGraph,false) && Actual.IsApplied();
		Result.State=Result.bSaved ? TEXT("saved") : Actual.bRollbackSucceeded ? TEXT("restored") : Actual.Diagnostic.MutationStarted.Get(false) ? TEXT("unknown") : TEXT("not_started");
		if (!Result.bSaved) Failed(Result.Issue,Actual.Diagnostic);
		if (Result.bSaved && Actual.Asset) Result.PackageIdentity=Actual.Asset->GetOutermost()->GetPersistentGuid();
		return Result;
	}
};
class FAudioDraft final : public FNativeDocumentDraft
{
public:
	FAudioDraft(const TCHAR* Type,const TCHAR* Label,UClass* Class,EAssetKind InKind)
		: FNativeDocumentDraft(Type,Label,TEXT("graph.hjson"),Class),Kind(InKind) {}
	bool Read(UObject& Object,const FTarget& Target,FObject& Document,FIssue& Issue) const override
	{
		FObject Native,Properties,Definitions;Contract::FDiagnostic Cause;
		if (!RegisterAuthoring(Cause) || !BuildDocument(Kind,Object,Native,Cause,Target.Package)) return Failed(Issue,Cause);
		if (!NativeGraph::Project(Native,Document,Issue)) return false;
		if (!Composition::HjsonImport::CaptureReflectedObjectRecord(Object,{},Properties,Definitions,Cause)) return Failed(Issue,Cause);
		Document->SetObjectField(TEXT("properties"),Properties);
		if (Object.IsA<USoundCue>())
		{
			const auto Nodes=Native->GetObjectField(TEXT("nodes"));
			UeAgentDetailsAuthoringService::FCapturePolicy Policy;
			Policy.ExcludedProperties=SoundNodeStructuralProperties();
			for (const auto& P:Nodes->Values)
			{
				const auto* Node=FindObject<USoundNode>(&Object,*P.Value->AsObject()->GetStringField(TEXT("id")));
				if (!Node) continue;
				FObject Values;
				if (!Composition::HjsonImport::CaptureReflectedObjectRecord(*Node,Policy,Values,Definitions,Cause)) return Failed(Issue,Cause);
				Document->GetObjectField(TEXT("nodes"))->GetObjectField(P.Key)->SetObjectField(TEXT("properties"),Values);
			}
		}
		return true;
	}
	bool Plan(UObject& Object,const FTarget& Target,const TSharedRef<FJsonObject>& Edited,const TArray<FDocumentEdit>& Edits,
		TUniquePtr<IPreparedWrite>& Out,FIssue& Issue) const override
	{
		FObject Native;Contract::FDiagnostic Cause;
		if (!BuildDocument(Kind,Object,Native,Cause,Target.Package)) return Failed(Issue,Cause);
		auto Prepared=MakeUnique<FAudioWrite>();
		auto& Request=Prepared->Request;
		Request.Kind=Kind;Request.AssetPath=Target.Package;Request.bSave=true;Request.bCompactValues=true;Request.bCompleteDocument=true;
		Request.Operation=Target.Create ? UeAgentApplyInputContract::EOperation::Create : UeAgentApplyInputContract::EOperation::Update;
		TMap<FString,TArray<FValue>> NodeProperties;
		const auto Nodes=Native->GetObjectField(TEXT("nodes"));
		for (const auto& Edit:Edits)
		{
			const auto& Key=Edit.Key;
			const bool Root=Key[0]==TEXT("properties");
			if (!Root && !(Key.Num()>=3 && Key[0]==TEXT("nodes") && Key[2]==TEXT("properties"))) continue;
			const int32 Start=Root ? 1 : 3;
			if (Key.Num()<Start+3 || Key[Start+2]!=TEXT("value")) {Issue={TEXT("invalid_property"),TEXT("Select an editable property value."),Key};return false;}
			const FObject* Row=nullptr;
			auto* Owner=Root ? &Object : Nodes->TryGetObjectField(Key[1],Row) ? FindObject<USoundNode>(&Object,*(*Row)->GetStringField(TEXT("id"))) : nullptr;
			if (!Owner) {Issue={TEXT("property_owner_missing"),TEXT("The selected native node does not exist."),Key};return false;}
			UeAgentDetailsAuthoringService::FCapturePolicy Policy;
			if (!Root) Policy.ExcludedProperties=SoundNodeStructuralProperties();
			TArray<FString> Path=Key;Path.SetNum(Start+3);
			auto& Changes=Root ? Request.Properties : NodeProperties.FindOrAdd(Key[1]);
			if (!Changes.ContainsByPredicate([&](const FValue& V){return V->AsObject()->GetStringField(TEXT("property_path"))==Key[Start+1];}) &&
				!Composition::HjsonImport::ProjectObjectFieldEdit(*Owner,Key[Start+1],Key[Start],ReadDraftValue(Edited,Path),Policy,Changes,Cause)) return Failed(Issue,Cause);
		}
		Edited->RemoveField(TEXT("properties"));
		for (const auto& P:Edited->GetObjectField(TEXT("nodes"))->Values) if (P.Value->Type==EJson::Object) P.Value->AsObject()->RemoveField(TEXT("properties"));
		if (Target.Create && Kind==EAssetKind::MetaSound)
		{
			Prepared->FactoryGraph=Edited;
			Request.Document=MakeShared<FJsonObject>();
			Request.Document->SetField(TEXT("settings"),Edited->TryGetField(TEXT("settings")));
		}
		else if (!NativeGraph::Resolve(Native,Edited,Edits,Request.Document,Issue)) return false;
		for (const auto& P:NodeProperties) Request.Document->GetObjectField(TEXT("nodes"))->GetObjectField(P.Key)->SetArrayField(TEXT("properties"),P.Value);
		FAssetApplyResult Check;
		if (!ExecuteAssetDraft(Request,Check,Prepared->FactoryGraph,true)) return Failed(Issue,Check.Diagnostic);
		Request.FinalReadback=[](auto&){return true;};
		Out=MoveTemp(Prepared);return true;
	}
	bool Query(const FTarget& Target,const FJsonObject& Request,const TArray<FString>& Key,const FJsonObject* Draft,FObject& Out,FIssue& Issue) const override
	{
		FString Want,Search;Request.TryGetStringField(TEXT("want"),Want);
		if (Want!=TEXT("addable") || Key!=TArray<FString>{TEXT("nodes")}) return IDocumentProvider::Query(Target,Request,Key,Draft,Out,Issue);
		Request.TryGetStringField(TEXT("text"),Search);
		TSharedPtr<IDraftDeclaration> Seed;auto* Owner=Native(Target,Seed,Issue);
		if (!Owner) return false;
		QueryOwners::AudioGraph::FAudioGraphCandidateQueryResult Catalog;Contract::FDiagnostic Cause;
		if (!QueryOwners::AudioGraph::TryQueryAudioGraphCandidates(*Owner,Search,Catalog,Cause)) return Failed(Issue,Cause);
		TArray<ContentDiscovery::FNameSelectionEntry> Choices;
		for (const auto& C:Catalog.Candidates) Choices.Add(QueryOwners::AudioGraph::AudioSelectionEntry(C));
		bool Template=false;Request.TryGetBoolField(TEXT("template"),Template);
		TArray<FValue> Rows;
		for (int32 I=0;I<Catalog.Candidates.Num();++I)
		{
			const auto& Candidate=Catalog.Candidates[I];if (!Candidate.bSupported) continue;
			FObject Selector;
			if (!ContentDiscovery::DraftCandidateSelector(Choices,I,Selector,Cause)) return Failed(Issue,Cause);
			auto Row=Selector;
			if (Template)
			{
				FString Base=Candidate.Name;
				for (auto& C:Base) if (!FChar::IsAlnum(C) && C!=TEXT('_')) C=TEXT('_');
				FString Name=Base;
				const FObject* Existing=nullptr;
				for (int32 Suffix=2;Draft && Draft->TryGetObjectField(TEXT("nodes"),Existing) && (*Existing)->HasField(Name);++Suffix) Name=Base+FString::FromInt(Suffix);
				auto Node=MakeShared<FJsonObject>();Node->SetObjectField(TEXT("candidate"),Selector);
				if (Kind==EAssetKind::MetaSound) Node->SetStringField(TEXT("kind"),TEXT("external"));
				auto Entry=MakeShared<FJsonObject>();Entry->SetObjectField(Name,Node);
				Row=MakeShared<FJsonObject>();Row->SetObjectField(TEXT("entry"),Entry);
				if (auto At=Request.TryGetField(TEXT("at"))) Row->SetField(TEXT("into"),At);
			}
			Rows.Add(MakeShared<FJsonValueObject>(Row));
		}
		Out=MakeShared<FJsonObject>();Out->SetArrayField(TEXT("items"),Rows);return true;
	}
private:
	EAssetKind Kind;
};
}
void RegisterAudioDrafts()
{
	RegisterProvider(MakeShared<FAudioDraft>(TEXT("sound_cue"),TEXT("Sound Cue"),USoundCue::StaticClass(),EAssetKind::SoundCue));
	RegisterProvider(MakeShared<FAudioDraft>(TEXT("metasound_source"),TEXT("MetaSound Source"),UMetaSoundSource::StaticClass(),EAssetKind::MetaSound));
	RegisterProvider(MakeShared<FAudioDraft>(TEXT("metasound_patch"),TEXT("MetaSound Patch"),UMetaSoundPatch::StaticClass(),EAssetKind::MetaSound));
}
}
