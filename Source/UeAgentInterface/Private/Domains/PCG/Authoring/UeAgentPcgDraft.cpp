#include "Domains/PCG/Authoring/UeAgentPcgDraft.h"
#include "Utilities/AuthoringCore/UeAgentDraftFieldRule.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringNativeDefaults.h"
#include "UObject/Package.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "UeAgentEditDiscovery.h"
#include "UeAgentJsonFields.h"
#include "Composition/HjsonImport/UeAgentReflectedObjectRecord.h"
#include "Core/HjsonWorkspace/UeAgentGraphAuthoringProjection.h"
#include "Core/ContentDiscovery/UeAgentDraftCandidateSelector.h"
#include "Domains/PCG/Authoring/UeAgentPCGAuthoringApplyProvider.h"
#include "Domains/PCG/Authoring/UeAgentPCGGraphAuthoring.h"
#include "Domains/PCG/Authoring/UeAgentPCGAuthoringRegistration.h"
#include "Domains/PCG/UeAgentPCGDomainBackend.h"
#include "PCGGraph.h"
#include "PCGNode.h"
#include "PCGSettings.h"
#include "QueryOwners/Pcg/UeAgentPcgNodeCandidateQuery.h"
#include "Utilities/AuthoringCore/UeAgentNativeDocumentDraft.h"
#include "Utilities/AuthoringCore/UeAgentNativeGraphDraftLayout.h"

namespace UeAgentPCGAuthoring
{
namespace
{
using namespace UE::UAI;
using namespace UE::UAI::AssetEdit;
using FObject = TSharedPtr<FJsonObject>;
using FValue = TSharedPtr<FJsonValue>;

bool Failed(const Contract::FDiagnostic& Error, FIssue& Issue)
{
	return NativeDraftError(Issue, Error);
}
bool Invalid(FIssue& Issue, const TCHAR* Message)
{
	Issue.Code = TEXT("pcg_draft_invalid");
	Issue.Message = Message;
	return false;
}
// PCG creates and may relabel pins when applying settings. Use the native projection
// for both the compact node overview and a specific pin's connection rules.
bool DescribePins(UPCGGraph& Graph, UPCGNode& Node, const TArray<FString>& Key, FObject& Out, FIssue& Issue)
{
	const auto State = BuildNodeState(Graph, Node);
	const bool bOverview = Key.Num() == 2;
	if (!bOverview)
	{
		Out = MakeShared<FJsonObject>();
		Out->SetObjectField(TEXT("rule"), MakeShared<FJsonObject>());
	}
	const FObject Rule = Out->GetObjectField(TEXT("rule"));
	for (const TCHAR* Side : {TEXT("inputs"), TEXT("outputs")})
	{
		if (!bOverview && Key[2] != Side) continue;
		const bool bInput = FCString::Strcmp(Side, TEXT("inputs")) == 0;
		const auto Pins = State->GetObjectField(bInput ? TEXT("input_pins") : TEXT("output_pins"));
		if (Key.Num() == 4)
		{
			const FObject* Pin = nullptr;
			if (!Pins->TryGetObjectField(Key[3], Pin))
				return Invalid(Issue, TEXT("Unknown pin. Query rules on the inputs or outputs of this draft node for its current names."));
			Out->SetObjectField(TEXT("rule"), *Pin);
			return true;
		}
		const auto Names = MakeShared<FJsonObject>();
		for (const auto& Pair : Pins->Values)
		{
			const FObject Pin = Pair.Value->AsObject();
			if (bOverview && Pin->GetBoolField(TEXT("advanced"))) continue;
			Names->SetStringField(UaiJson::Name(Pair.Key), Pin->GetStringField(TEXT("allowed_types")));
		}
		Rule->SetObjectField(Side, Names);
	}
	return true;
}
class FPcgWrite final : public IPreparedWrite
{
public:
	FAssetApplyRequest Request;
	FWriteResult Commit() override
	{
		FAssetApplyResult Native;
		FWriteResult Result;
		Result.bSaved = ApplyAsset(Request, Native, FGuid::NewGuid().ToString()) && Native.IsApplied();
		Result.State = Result.bSaved ? TEXT("saved") : Native.bRollbackSucceeded ? TEXT("restored")
			: Native.Diagnostic.MutationStarted.Get(false) ? TEXT("unknown") : TEXT("not_started");
		if (!Result.bSaved) { Failed(Native.Diagnostic, Result.Issue); Result.Issue.File = TEXT("graph.hjson"); }
		else if (!Native.PublishedKeys.IsEmpty())
			Result.PublishedKeys.Add({TEXT("graph.hjson"),{TEXT("nodes")},MoveTemp(Native.PublishedKeys)});
		return Result;
	}
};

void RenameField(FJsonObject& Node, const TCHAR* Before, const TCHAR* After)
{
	if (auto Value = Node.TryGetField(Before)) { Node.SetField(After, Value); Node.RemoveField(Before); }
}
class FPcgDraft final : public FNativeDocumentDraft
{
public:
	FPcgDraft() : FNativeDocumentDraft(TEXT("pcg_graph"), TEXT("PCG Graph"), TEXT("graph.hjson"), UPCGGraph::StaticClass()) {}
	bool SharesCandidateMenu(const FString&, const TArray<FString>& Key) const override
	{
		return Key == TArray<FString>{TEXT("nodes")};
	}
	TArray<FDocumentCollection> Collections() const override
	{
		FDocumentCollection Nodes{ShardedEntry(),{TEXT("nodes")},TEXT("node"),true,TEXT("authored_title")};
		Nodes.SourceAssetField=TEXT("settings_class");
		Nodes.AppendClassNames=[](UClass& SettingsType,TArray<FString>& Names)
		{
			if (const auto* Settings=Cast<UPCGSettings>(SettingsType.GetDefaultObject(false)))
			{
				const FText Title=Settings->GetDefaultNodeTitle();
				const FString* Source=FTextInspector::GetSourceString(Title);
				const FString Public=Source && !Source->IsEmpty() ? *Source : Title.ToString();
				if (!Public.IsEmpty()) Names.Insert(Public,0);
				Names.AddUnique(Title.ToString());
				const FName Name=Settings->GetDefaultNodeName();
				if (!Name.IsNone()) Names.AddUnique(Name.ToString());
				for (const auto& Alias : Settings->GetNodeTitleAliases())
				{
					Names.AddUnique(Alias.ToString());
					if (const FString* Original=FTextInspector::GetSourceString(Alias)) Names.AddUnique(*Original);
				}
			}
		};
		return {MoveTemp(Nodes),
			FDocumentCollection::Properties(ShardedEntry()),
			FDocumentCollection::Properties(ShardedEntry(),{TEXT("nodes"),TEXT("*"),TEXT("properties")})};
	}
	bool Read(UObject& Object, const FTarget& Target, FObject& Document, FIssue& Issue) const override
	{
		auto& Graph = *CastChecked<UPCGGraph>(&Object);
		Contract::FDiagnostic Error;
		if (!RegisterAuthoring(Error)) return Failed(Error, Issue);
		if (!BuildGraphDocument(Graph, Document, Error, Target.Package)) return Failed(Error, Issue);
		auto Nodes = Document->GetObjectField(TEXT("nodes"));
		for (const auto& NativeNode : UeAgentPCG::BuildExportNodeMapById(&Graph))
		{
			auto Node = Nodes->GetObjectField(NativeNode.Key);
			RenameField(*Node, TEXT("input_pins"), TEXT("inputs"));
			RenameField(*Node, TEXT("output_pins"), TEXT("outputs"));
			if (!NativeNode.Value->GetSettings()) continue;
			FObject Fields, Definitions;
			if (!Composition::HjsonImport::CaptureReflectedObjectRecord(*NativeNode.Value->GetSettings(), {}, Fields, Definitions, Error))
				return Failed(Error, Issue);
			Node->SetObjectField(TEXT("properties"), Fields);
		}
		for (const auto& Edge : Document->GetObjectField(TEXT("edges"))->Values)
		{
			const auto End = Edge.Value->AsObject()->GetObjectField(TEXT("to"));
			auto Pin = Nodes->GetObjectField(End->GetStringField(TEXT("node")))->GetObjectField(TEXT("inputs"))->GetObjectField(End->GetStringField(TEXT("pin")));
			const FValue Start = Edge.Value->AsObject()->TryGetField(TEXT("from"));
			const auto Prior = Pin->TryGetField(TEXT("from"));
			if (!Prior) Pin->SetField(TEXT("from"), Start);
			else
			{
				TArray<FValue> Sources = Prior->Type == EJson::Array ? Prior->AsArray() : TArray<FValue>{Prior};
				Sources.Add(Start);
				Pin->SetArrayField(TEXT("from"), Sources);
			}
		}
		Document->RemoveField(TEXT("edges"));
		FObject Root, Definitions;
		if (!Composition::HjsonImport::CaptureReflectedObjectRecord(Graph, {}, Root, Definitions, Error)) return Failed(Error, Issue);
		Document->SetObjectField(TEXT("properties"), Root);
		return true;
	}
	bool Query(const FTarget& Target, const FJsonObject& Request, const TArray<FString>& Key, const FJsonObject* Draft, FObject& Out, FIssue& Issue) const override
	{
		FString Want;
		Request.TryGetStringField(TEXT("want"), Want);
        const bool bPins = (Key.Num() == 3 || Key.Num() == 4) && (Key[2] == TEXT("inputs") || Key[2] == TEXT("outputs"));
        if (Want == TEXT("rules") && Key.Num() >= 2 && Key[0] == TEXT("nodes") && (Key.Num()==2 || bPins || Key[2]==TEXT("properties")))
        {
            auto Row = DraftMember(Draft, Key);
            if (Row && Row->HasField(TEXT("candidate")))
            {
                TSharedPtr<IDraftDeclaration> Seed;
                auto* Source = Cast<UPCGGraph>(Native(Target, Seed, Issue));
                if (!Source) return false;
                Contract::FDiagnostic Cause;
                if (!RegisterAuthoring(Cause)) return Failed(Cause, Issue);
                UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
                auto* Package = Scratch.CreateScratchPackage(Cause);
                auto* Preview = Package ? DuplicateObject<UPCGGraph>(Source, Package) : nullptr;
                if (!Preview || !Scratch.AdoptObjectFromScratchPackage(Preview, Cause)) return Failed(Cause, Issue);
                FObject Spec = MakeShared<FJsonObject>(*Row);
                if (!NormalizeCandidateChoice(Spec, Issue)) return false;
                auto* Node = PreviewCandidateNode(*Preview, Spec, Cause, (bPins || Key.Num() == 2) ? Key[1] : FString());
                if (!Node) return Failed(Cause, Issue);
                if (!Node->GetSettings()) return Invalid(Issue, TEXT("The selected node has no settings."));
                if (!bPins && !DescribeMemberProperties(*Node->GetSettings(), {}, Request, Key, 2, Out, Issue, Draft)) return false;
                return (!bPins && Key.Num() > 2) || DescribePins(*Preview, *Node, Key, Out, Issue);
            }
        }
		if (Want != TEXT("addable") || Key != TArray<FString>{TEXT("nodes")})
			return IDocumentProvider::Query(Target, Request, Key, Draft, Out, Issue);
		TSharedPtr<IDraftDeclaration> Seed;
		auto* Graph = Native(Target, Seed, Issue);
		if (!Graph) return false;
		QueryOwners::Pcg::FPcgNodeCandidateQueryResult Catalog;
		Contract::FDiagnostic Error;
		if (!QueryOwners::Pcg::TryQueryPcgNodeCandidates(*Graph, {}, Catalog, Error)) return Failed(Error, Issue);
		TArray<ContentDiscovery::FNameSelectionEntry> Choices;
		for (const auto& Candidate : Catalog.Candidates) Choices.Add({Candidate.Name, Candidate.Id, Candidate.SelectionFields,
			{Candidate.NodeName,Candidate.Label,Candidate.SettingsClassName,Candidate.SettingsClassPath}});
		bool bTemplate = false;
		Request.TryGetBoolField(TEXT("template"), bTemplate);
		const FObject* At = nullptr;
		Request.TryGetObjectField(TEXT("at"), At);
		auto Matches = [&](int32 I, const FAssetSearchText& Search)
		{
			const auto& C = Catalog.Candidates[I];
			return Search.MatchesAny({C.Name,C.NodeName,C.Label,C.SettingsClassName,C.SettingsClassPath,C.Category,C.MenuSearchText});
		};
		auto Project = [&](int32 I, FObject& Item)
		{
			const auto& Candidate = Catalog.Candidates[I];
			if (!Candidate.bSupported) return true;
			FObject Selector;
			if (!ContentDiscovery::DraftCandidateSelector(Choices,I,Selector,Error)) return Failed(Error,Issue);
			Item = Selector;
			if (bTemplate)
			{
				FString Alias = Candidate.Name;
				for (auto& C : Alias) if (!FChar::IsAlnum(C) && C != TEXT('_')) C = TEXT('_');
				const FObject* Existing = nullptr;
				const FString Base = Alias;
				if (Draft) Draft->TryGetObjectField(TEXT("nodes"), Existing);
				Alias=AvailableKey(Base,{},[&](const FString& Id){return Existing && (*Existing)->HasField(Id);});
				auto Node = MakeShared<FJsonObject>();
				Node->SetObjectField(TEXT("candidate"), Selector);
				// A reusable template must not pin the suggested key as a display title.
				// New nodes default to the actual map key unless the author supplies a title.
				Item = MakeShared<FJsonObject>();
				SetCandidateEntry(*Item,At ? *At : nullptr,Alias,Node);
			}
			return true;
		};
		if (ContentDiscovery::SearchDraftMenu(Request, Choices, Out, Matches, Project,
			[&](int32 I){return Catalog.Candidates[I].bSupported;},Error)) return true;
		return Error.Code.IsEmpty() ? false : Failed(Error,Issue);
	}
	bool Plan(UObject& Object, const FTarget& Target, const TSharedRef<FJsonObject>& Edited, const TArray<FDocumentEdit>& Edits,
		TUniquePtr<IPreparedWrite>& Out, FIssue& Issue) const override
	{
		auto& Graph = *CastChecked<UPCGGraph>(&Object);
		Contract::FDiagnostic Error;
		const FObject* Nodes = nullptr;
		if (!Edited->TryGetObjectField(TEXT("nodes"), Nodes)) return Invalid(Issue, TEXT("The graph requires named nodes."));
		auto Write = MakeUnique<FPcgWrite>();
		auto& Request = Write->Request;
		Request.AssetPath = Target.Package;
		Request.Operation = Target.Create ? UeAgentApplyInputContract::EOperation::Create : UeAgentApplyInputContract::EOperation::Update;
		Request.bSave = true;
		Request.bPreserveExistingNodes = true;
		Request.Graph = Edited;
		auto Context = MakeShared<HjsonWorkspace::FGraphAuthoringConnectionContext>();
		Context->bHasResolvedIntent = true;
		Context->bDirectionalPinNames = true;
		FObject Current;
		if (!BuildGraphDocument(Graph, Current, Error, Target.Package)) return Failed(Error, Issue);
		const auto OldEdges = Current->GetObjectField(TEXT("edges"));
		const auto NativeNodes = UeAgentPCG::BuildExportNodeMapById(&Graph);
		const TSet<FString> Removed = NativeGraph::PruneDeletedNodes(**Nodes);
		for (const auto& Name : Removed)
		{
			if (Name == UeAgentPCG::InputNodeId || Name == UeAgentPCG::OutputNodeId || !NativeNodes.Contains(Name))
			{
				Issue.Key = {TEXT("nodes"),Name};
				return Invalid(Issue, TEXT("Delete an existing graph node. The graph input and output must remain."));
			}
		}
		for (const auto& Edit : Edits)
		{
			if (Edit.Key[0] != TEXT("properties")) continue;
			if (Edit.Key.Num() < 4 || Edit.Key[3] != TEXT("value")) return Invalid(Issue, TEXT("Select an editable graph property value."));
			const TArray<FString> Path{Edit.Key[0], Edit.Key[1], Edit.Key[2], Edit.Key[3]};
			if (!Composition::HjsonImport::ProjectObjectFieldEdit(Graph, Path[2], Path[1], ReadDraftValue(Edited, Path), {}, Request.Properties, Error))
				return Failed(Error, Issue);
		}
		Edited->RemoveField(TEXT("properties"));
		auto Edges = MakeShared<FJsonObject>();
		for (const auto& Named : (*Nodes)->Values)
		{
			const FString& NamedName = UaiJson::Name(Named.Key);
			const FObject* Node = nullptr;
			if (!Named.Value->TryGetObject(Node)) return Invalid(Issue, TEXT("A PCG node declaration must be an object."));
			const auto NativeNode = NativeNodes.FindRef(NamedName);
			TArray<FValue> Descriptors;
			TSet<FString> Seen;
			for (const auto& Edit : Edits)
			{
				const auto& Key = Edit.Key;
				if (Key.Num() < 3 || Key[0] != TEXT("nodes") || Key[1] != NamedName || Key[2] != TEXT("properties")) continue;
				if (!NativeNode || !NativeNode->GetSettings() || Key.Num() < 6 || Key[5] != TEXT("value"))
					return Invalid(Issue, TEXT("Select an editable property on the native PCG node."));
				if (Seen.Contains(Key[4])) continue;
				Seen.Add(Key[4]);
				if (!Composition::HjsonImport::ProjectObjectFieldEdit(*NativeNode->GetSettings(), Key[4], Key[3],
					ReadDraftValue(Edited, {Key[0], Key[1], Key[2], Key[3], Key[4], Key[5]}), {}, Descriptors, Error)) return Failed(Error, Issue);
			}
			if (NativeNode || !(*Node)->HasField(TEXT("properties"))) (*Node)->RemoveField(TEXT("properties"));
			if (Descriptors.Num()) (*Node)->SetArrayField(TEXT("properties"), Descriptors);
			const FObject* Inputs = nullptr;
			if ((*Node)->TryGetObjectField(TEXT("inputs"), Inputs))
			for (const auto& Pin : (*Inputs)->Values)
			{
				const FString& PinName = UaiJson::Name(Pin.Key);
				const FObject* Data = nullptr;
				if (!Pin.Value->TryGetObject(Data)) return Invalid(Issue, TEXT("An input requires a pin declaration."));
				const auto From = (*Data)->TryGetField(TEXT("from"));
				if (!From || From->Type == EJson::Null || IsDraftRemoval(From)) continue;
				const auto Sources = From->Type == EJson::Array ? From->AsArray() : TArray<FValue>{From};
				for (const auto& Source : Sources)
				{
					const FObject* Endpoint = nullptr;
					FString StartNode, StartPin;
					if (!Source->TryGetObject(Endpoint) || !(*Endpoint)->TryGetStringField(TEXT("node"), StartNode) || !(*Endpoint)->TryGetStringField(TEXT("pin"), StartPin))
						return Invalid(Issue, TEXT("A connection requires a source node and pin."));
					const FString Address = MakeEdgeKey(StartNode, StartPin, NamedName, PinName);
					if (Removed.Contains(StartNode))
					{
						if (OldEdges->HasField(Address)) continue;
						Issue.Key = {TEXT("nodes"),NamedName,TEXT("inputs"),PinName,TEXT("from")};
						return Invalid(Issue, TEXT("The selected source is being deleted. Connect a surviving node or disconnect the input."));
					}
					auto End = MakeShared<FJsonObject>();
					End->SetStringField(TEXT("node"), NamedName); End->SetStringField(TEXT("pin"), PinName);
					auto Edge = MakeShared<FJsonObject>();
					Edge->SetField(TEXT("from"), Source); Edge->SetObjectField(TEXT("to"), End);
					if (Edges->HasField(Address)) return Invalid(Issue, TEXT("The same native connection appears twice."));
					Edges->SetObjectField(Address, Edge);
					if (OldEdges->HasField(Address)) Context->RecordUnchanged(StartNode, StartPin, NamedName, PinName);
				}
				(*Data)->RemoveField(TEXT("from"));
			}
			RenameField(**Node, TEXT("inputs"), TEXT("input_pins"));
			RenameField(**Node, TEXT("outputs"), TEXT("output_pins"));
		}
		Edited->SetObjectField(TEXT("edges"), Edges);
		Request.Connections = Context;
		FAssetApplyResult Check;
		if (!CheckAssetDraft(Request, Check)) return Failed(Check.Diagnostic, Issue);
		Request.FinalReadback = [](auto&) { return true; };
		Out = MoveTemp(Write);
		return true;
	}
};
}
void RegisterPcgDraft() { UE::UAI::AssetEdit::RegisterProvider(MakeShared<FPcgDraft>()); }
}
