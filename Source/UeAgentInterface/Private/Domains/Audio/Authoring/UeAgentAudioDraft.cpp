#include "Domains/Audio/Authoring/UeAgentAudioDraft.h"
#include "UeAgentAssetSearchText.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "UeAgentEditDiscovery.h"
#include "UeAgentJsonFields.h"
#include "Composition/HjsonImport/UeAgentReflectedObjectRecord.h"
#include "Core/ContentDiscovery/UeAgentDraftCandidateSelector.h"
#include "Domains/Audio/Authoring/UeAgentAudioAuthoringApplyProvider.h"
#include "Domains/Audio/Authoring/UeAgentAudioAuthoringRegistration.h"
#include "MetasoundSource.h"
#include "Metasound.h"
#include "QueryOwners/AudioGraph/UeAgentAudioGraphCandidateQuery.h"
#include "Sound/SoundCue.h"
#include "Sound/SoundNode.h"
#include "Utilities/AuthoringCore/UeAgentDraftFieldRule.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringNativeDefaults.h"
#include "UObject/Package.h"
#include "DomainAdapters/AudioGraph/UeAgentAudioGraphCandidateBindingNormalizer.h"
#include "DomainAdapters/AudioMediaGraph/UeAgentAudioMediaGraphSoundCueNativeHook.h"
#include "Core/HjsonWorkspace/DomainAuthoring/UeAgentDomainHjsonAuthoringKit.h"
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
{return AssetEdit::NativeDraftError(Issue, Cause);}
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
	int32 DocumentRevision() const override { return Kind==EAssetKind::MetaSound ? 1 : 0; }
		TArray<FDocumentCollection> Collections() const override
	{
		return {{ShardedEntry(),{TEXT("nodes")},TEXT("node"),true,TEXT("name")},
			FDocumentCollection::Properties(ShardedEntry()),
			FDocumentCollection::Properties(ShardedEntry(),{TEXT("nodes"),TEXT("*"),TEXT("properties")})};
	}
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
		// New nodes arrive as one member, so there are no property leaf edits.
		// Preserve the authored rows across topology projection, then bind them to
		// the USoundNode created by the selected action.
		TMap<FString,FValue> InitialProperties;
		for (const auto& P:Edited->GetObjectField(TEXT("nodes"))->Values)
		{
			if (P.Value->Type!=EJson::Object) continue;
			const auto Node=P.Value->AsObject();
			const FString& Name=UaiJson::Name(P.Key);
			if (const auto Fields=Node->TryGetField(TEXT("properties")); Fields && !Nodes->HasField(Name))
			{
				if (Kind!=EAssetKind::SoundCue)
				{ Issue={TEXT("property_owner_missing"),TEXT("Use the node's input values for this graph."),{TEXT("nodes"),Name,TEXT("properties")}};return false; }
				InitialProperties.Add(Name,Fields);
			}
			Node->RemoveField(TEXT("properties"));
		}
		if (Target.Create && Kind==EAssetKind::MetaSound)
		{
			Prepared->FactoryGraph=Edited;
			Request.Document=MakeShared<FJsonObject>();
			Request.Document->SetField(TEXT("settings"),Edited->TryGetField(TEXT("settings")));
		}
		else if (!NativeGraph::Resolve(Native,Edited,Edits,Request.Document,Issue)) return false;
		for (const auto& P:InitialProperties)
		{
			const FObject* Node=nullptr;
			if (!Request.Document->GetObjectField(TEXT("nodes"))->TryGetObjectField(P.Key,Node))
			{ Issue={TEXT("property_owner_missing"),TEXT("The new node did not resolve in this graph."),{TEXT("nodes"),P.Key}};return false; }
			(*Node)->SetField(TEXT("properties"),P.Value);
		}
		for (const auto& P:NodeProperties) Request.Document->GetObjectField(TEXT("nodes"))->GetObjectField(P.Key)->SetArrayField(TEXT("properties"),P.Value);
		FAssetApplyResult Check;
		if (!ExecuteAssetDraft(Request,Check,Prepared->FactoryGraph,true)) return Failed(Issue,Check.Diagnostic);
		Request.FinalReadback=[](auto&){return true;};
		Out=MoveTemp(Prepared);return true;
	}
	bool Query(const FTarget& Target,const FJsonObject& Request,const TArray<FString>& Key,const FJsonObject* Draft,FObject& Out,FIssue& Issue) const override
	{
		FString Want,Search;Request.TryGetStringField(TEXT("want"),Want);
        if (Kind==EAssetKind::SoundCue && Want==TEXT("rules") && Key.Num()>=2 &&
            Key[0]==TEXT("nodes") && (Key.Num()==2 || Key[2]==TEXT("properties")))
        {
            const auto Row=DraftMember(Draft,Key);
            if (Row && Row->HasField(TEXT("candidate")))
            {
                using namespace DomainAdapters::AudioMediaGraph;
                FObject Node = MakeShared<FJsonObject>();
                Node->SetField(TEXT("candidate"), Row->TryGetField(TEXT("candidate")));
                if (!NormalizeCandidateChoice(Node, Issue)) return false;
                Node->SetStringField(TEXT("intent"), TEXT("create"));
                auto Params = MakeShared<FJsonObject>();
                Params->SetArrayField(TEXT("nodes"), {MakeShared<FJsonValueObject>(Node)});
                Contract::FDiagnostic Cause;
                UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
                auto* Package = Scratch.CreateScratchPackage(Cause);
                auto* Cue = Package ? Cast<USoundCue>(Scratch.CreateObject(USoundCue::StaticClass(), Package, nullptr, Cause)) : nullptr;
                if (!Cue) return Failed(Issue, Cause);
                HjsonWorkspace::FWorkspaceError Error;
                if (!DomainAdapters::AudioGraph::TryNormalizeAudioGraphCandidateBindings(Target.Package, Params, Error, Cue))
                    return Failed(Issue, Error.GetDiagnostic());
                if (!Cue->GetGraph()) Cue->CreateGraph();
                TArray<FAudioMediaGraphSoundCueNodeMutation> Creates;
                Creates.Emplace(Cue->GetPathName()+TEXT(":PreviewNode"),Node->GetStringField(TEXT("native_class_ref")),EAudioMediaGraphMutationIntent::Create);
                FAudioMediaGraphError NativeError;
                if (!FAudioMediaGraphSoundCueNativeHook().TryApplyNodeMutations(*Cue, Creates, NativeError)) return Failed(Issue, NativeError);
                const auto* Prototype=FindObject<USoundNode>(Cue,TEXT("PreviewNode"));
                if (!Prototype) { Issue={TEXT("sound_cue_created_node_missing"),TEXT("The selected node was not created in preview."),Key}; return false; }
                UeAgentDetailsAuthoringService::FCapturePolicy Policy;
                Policy.ExcludedProperties=SoundNodeStructuralProperties();
                return DescribeMemberProperties(*Prototype,Policy,Request,Key,2,Out,Issue,Draft);
            }
        }
		const bool bPin = Kind==EAssetKind::SoundCue && Key.Num()==4 && Key[0]==TEXT("nodes")
			&& (Key[2]==TEXT("inputs") || Key[2]==TEXT("outputs"));
		if (Want!=TEXT("addable") || (!bPin && Key!=TArray<FString>{TEXT("nodes")})) return IDocumentProvider::Query(Target,Request,Key,Draft,Out,Issue);
		if (bPin)
		{
			const FJsonObject* Context=Draft;
			for (const FString& Part : Key)
			{
				const FObject* Child=nullptr;
				if (!Context || !Context->TryGetObjectField(Part,Child))
				{
					Issue={TEXT("pin_missing"),TEXT("Select an existing SoundCue pin in this graph."),Key};
					return false;
				}
				Context=Child->Get();
			}
		}
		Request.TryGetStringField(TEXT("text"),Search);
		TSharedPtr<IDraftDeclaration> Seed;auto* Owner=Native(Target,Seed,Issue);
		if (!Owner) return false;
		QueryOwners::AudioGraph::FAudioGraphCandidateQueryResult Catalog;Contract::FDiagnostic Cause;
		if (!QueryOwners::AudioGraph::TryQueryAudioGraphCandidates(*Owner,Request.HasField(TEXT("select")) ? FString() : Search,Catalog,Cause)) return Failed(Issue,Cause);
		TArray<ContentDiscovery::FNameSelectionEntry> Choices;
		for (const auto& C:Catalog.Candidates) Choices.Add(QueryOwners::AudioGraph::AudioSelectionEntry(C));
		constexpr auto Comparison = ContentDiscovery::ENameComparison::IgnoreCase;
		const auto Filter = ContentDiscovery::ResolveDraftCandidateFilter(Request, Choices, Comparison);
		if (Filter.Miss) { Out = Filter.Miss; return true; }
		bool Template=false;Request.TryGetBoolField(TEXT("template"),Template);
		TArray<FValue> Rows;
		const auto Indices = UE::UAI::FAssetSearchText(Search).Representatives(Choices.Num(),
			[&](int32 I) -> const FString& { return Choices[I].Identity; },
			[&](int32 I) -> const FString& { return Choices[I].Name; },
			[&](int32 I) { return (Filter.Index==INDEX_NONE || Filter.Index==I) && Catalog.Candidates[I].bSupported; });
		for (int32 I : Indices)
		{
			const auto& Candidate=Catalog.Candidates[I];
			// Same rule as USoundCueGraphSchema::GetGraphContextActions. Selection-
			// dependent actions remain in the live editor, outside this class list.
			if (bPin && Key[2]==TEXT("outputs"))
			{
				UClass* NodeType=FindObject<UClass>(nullptr,*Candidate.NativeClassName);
				if (!NodeType || !NodeType->IsChildOf(USoundNode::StaticClass()) ||
					NodeType->GetDefaultObject<USoundNode>()->GetMaxChildNodes()<=0) continue;
			}
			FObject Selector;
			if (!ContentDiscovery::DraftCandidateSelector(Choices,I,Selector,Cause,Comparison)) return Failed(Issue,Cause);
			auto Row=Selector;
			if (Template)
			{
				FString Base=Candidate.Name;
				for (auto& C:Base) if (!FChar::IsAlnum(C) && C!=TEXT('_')) C=TEXT('_');
				const FObject* Existing=nullptr;
				if (Draft) Draft->TryGetObjectField(TEXT("nodes"),Existing);
				const FString Name=AvailableKey(Base,{},[&](const FString& Id){return Existing && (*Existing)->HasField(Id);});
				auto Node=MakeShared<FJsonObject>();Node->SetObjectField(TEXT("candidate"),Selector);
				if (Kind==EAssetKind::MetaSound) Node->SetStringField(TEXT("kind"),TEXT("external"));
				Row=MakeShared<FJsonObject>();
				const FObject* At=nullptr;
				Request.TryGetObjectField(TEXT("at"),At);
				FObject Into=At ? *At : nullptr;
				if (bPin && Into)
				{
					Into=MakeShared<FJsonObject>(*Into);
					Into->SetArrayField(TEXT("key"),{MakeShared<FJsonValueString>(TEXT("nodes"))});
				}
				SetCandidateEntry(*Row,Into,Name,Node);
			}
			Row->SetStringField(TEXT("_kind"),TEXT("node"));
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
