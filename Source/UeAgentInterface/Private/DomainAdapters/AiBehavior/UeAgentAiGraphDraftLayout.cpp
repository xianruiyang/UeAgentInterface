#include "DomainAdapters/AiBehavior/UeAgentAiGraphDraftLayout.h"
#include "UeAgentJsonFields.h"
#include "UeAgentEditDiscovery.h"
#include "Core/HjsonWorkspace/DomainAuthoring/UeAgentDomainHjsonAuthoringKit.h"
#include "QueryOwners/AiBehavior/UeAgentAiBehaviorCandidateQuery.h"
#include "Domains/BehaviorTree/Authoring/UeAgentBehaviorTreeGraphDocument.h"
#include "Domains/EQS/Authoring/UeAgentEqsGraphDocument.h"
#include "Domains/BehaviorTree/Authoring/UeAgentBehaviorTreeNativeGraph.h"
#include "Domains/EQS/Authoring/UeAgentEqsNativeGraph.h"
#include "BehaviorTree/BehaviorTree.h"
#include "BehaviorTreeGraph.h"
#include "BehaviorTreeGraphNode.h"
#include "BehaviorTreeGraphNode_Root.h"
#include "EnvironmentQuery/EnvQuery.h"
#include "EnvironmentQueryGraph.h"
#include "EnvironmentQueryGraphNode.h"
#include "EnvironmentQueryGraphNode_Root.h"
#include "EdGraph/EdGraphPin.h"
#include "Misc/PackageName.h"

namespace UE::UAI::DomainAdapters::AiBehavior
{
namespace
{
using FObject=TSharedPtr<FJsonObject>;
using FValue=TSharedPtr<FJsonValue>;
using FItems=TArray<FValue>;
void DescribePins(const UEdGraphNode& Node,FJsonObject& Entry)
{
	for (const EEdGraphPinDirection Direction : {EGPD_Input, EGPD_Output})
	{
		auto Pins=MakeShared<FJsonObject>();
		TMap<FName,int32> Counts;
		for (const UEdGraphPin* Pin : Node.Pins)
		{
			if (!Pin || Pin->Direction!=Direction || Pin->bOrphanedPin) continue;
			const int32 Occurrence=++Counts.FindOrAdd(Pin->PinName);
			FString Name=Pin->PinName.ToString();
			if (Occurrence>1) Name+=FString::Printf(TEXT("#%d"),Occurrence);
			auto Declaration=MakeShared<FJsonObject>();
			if (!Pin->PinType.PinCategory.IsNone())
				Declaration->SetStringField(TEXT("type"),Pin->PinType.PinCategory.ToString());
			Pins->SetObjectField(Name,Declaration);
		}
		if (!Pins->Values.IsEmpty()) Entry.SetObjectField(Direction==EGPD_Input ? TEXT("inputs") : TEXT("outputs"),Pins);
	}
}
FObject Child(const FObject& Doc,const FString& Name)
{
	const FObject* Found=nullptr;
	return Doc && Doc->TryGetObjectField(Name,Found) ? *Found : nullptr;
}
FObject Group(const FObject& Doc,const FString& Name)
{
	if (auto Value=Child(Doc,Name)) return Value;
	auto Added=MakeShared<FJsonObject>();Doc->SetObjectField(Name,Added);return Added;
}
FString Str(const FObject& Doc,const FString& Key)
{
	FString Out;
	if (Doc) Doc->TryGetStringField(Key,Out);
	return Out;
}
bool Invalid(AssetEdit::FIssue& Issue,const TCHAR* Text)
{
	Issue.Code=TEXT("invalid_ai_graph"); Issue.Message=Text;return false;
}
const TCHAR* MachineFields[]={TEXT("id"),TEXT("native_guid"),TEXT("guid"),TEXT("candidate_id"),TEXT("graph_id"),TEXT("class_path")};
FString Pin(const FObject& Endpoint)
{
	FString Name=Str(Endpoint,TEXT("pin"));
	int32 Occurrence=0;
	if (Endpoint->TryGetNumberField(TEXT("pin_occurrence"),Occurrence) && Occurrence>0) Name+=FString::Printf(TEXT("#%d"),Occurrence+1);
	return Name;
}
FObject Endpoint(const FString& Node,FString PinName)
{
	int32 Separator,Occurrence=0;
	if (PinName.FindLastChar(TEXT('#'),Separator) && PinName.Mid(Separator+1).IsNumeric())
	{
		Occurrence=FCString::Atoi(*PinName.Mid(Separator+1))-1;
		PinName.LeftInline(Separator);
	}
	auto End=MakeShared<FJsonObject>();
	End->SetStringField(TEXT("node"),Node);End->SetStringField(TEXT("pin"),PinName);
	End->SetNumberField(TEXT("pin_occurrence"),Occurrence);return End;
}
void ProjectGraph(const FObject& Native,const FObject& Previous,const FObject& Map,const FObject& Visible)
{
	auto Nodes=Child(Native,TEXT("nodes")),Names=Group(Map,TEXT("nodes"));
	auto Published=Group(Visible,TEXT("nodes"));
	TMap<FString,FString> ById;
	if (const auto Prior=Child(Previous,TEXT("nodes")))
		for (const auto& Pair:Prior->Values)
			if (Pair.Value->Type==EJson::String && Nodes->HasField(Pair.Value->AsString()))
			{ById.Add(Pair.Value->AsString(),UaiJson::Name(Pair.Key));Names->SetField(Pair.Key,Pair.Value);}
	TArray<FString> Ids;UaiJson::GetKeys(Nodes->Values, Ids);Ids.Sort();
	for (const auto& Id:Ids)
	{
		if (ById.Contains(Id)) continue;
		auto Row=Child(Nodes,Id);
		FString Base=Id==TEXT("node:root") ? TEXT("Root") : Str(Row,TEXT("name"));
		if (Base.IsEmpty()) Base=FPackageName::ObjectPathToObjectName(Str(Row,TEXT("node_class")));
		FString Name=Base;
		for (int32 Index=2;Names->HasField(Name);++Index) Name=Base+LexToString(Index);
		Names->SetStringField(Name,Id);ById.Add(Id,Name);
	}
	for (const auto& Id:Ids)
	{
		auto Row=MakeShared<FJsonObject>(*Child(Nodes,Id));
		for (const auto* Field:MachineFields) Row->RemoveField(Field);
		if (const auto* Alias=ById.Find(Str(Row,TEXT("parent")))) Row->SetStringField(TEXT("parent"),*Alias);
		Published->SetObjectField(ById.FindChecked(Id),Row);
	}
	if (auto Blackboard=Native->TryGetField(TEXT("blackboard"))) Visible->SetField(TEXT("blackboard"),Blackboard);
	for (const auto& Value:Native->GetArrayField(TEXT("connections")))
	{
		auto Edge=Value->AsObject(),From=Child(Edge,TEXT("from")),To=Child(Edge,TEXT("to"));
		auto Source=MakeShared<FJsonObject>();
		Source->SetStringField(TEXT("node"),ById.FindChecked(Str(From,TEXT("node"))));Source->SetStringField(TEXT("pin"),Pin(From));
		auto Target=Group(Group(Child(Published,ById.FindChecked(Str(To,TEXT("node")))),TEXT("inputs")),Pin(To));
		FItems Others;
		if (auto Old=Target->TryGetField(TEXT("from"))) Others=Old->Type==EJson::Array ? Old->AsArray() : FItems{Old};
		Others.Add(MakeShared<FJsonValueObject>(Source));
		if (Others.Num()==1) Target->SetField(TEXT("from"),Others[0]);else Target->SetArrayField(TEXT("from"),MoveTemp(Others));
	}
	if (auto Owned=Child(Native,TEXT("owned_graphs")))
	{
		auto PublicOwned=Group(Visible,TEXT("owned_graphs"));
		for (const auto& Pair:Owned->Values)
		{
			auto Graph=Pair.Value->AsObject();
			FString Alias=ById.FindChecked(Str(Graph,TEXT("owner")));
			auto PreviousOwned=Child(Child(Previous,TEXT("owned_graphs")),Alias);
			ProjectGraph(Graph,PreviousOwned,Group(Group(Map,TEXT("owned_graphs")),Alias),Group(PublicOwned,Alias));
		}
	}
}
// Both menu lookup and selector expansion need the parent class, not a
// registered graph node. Keep the representative alive for the native menu.
struct FAttachmentParent
{
	TStrongObjectPtr<UEdGraph> TemporaryGraph;
	TStrongObjectPtr<UAIGraphNode> Node;

	bool Bind(UObject& Asset,const FObject& Row,QueryOwners::AiBehavior::FAiBehaviorCandidateContext& Context,AssetEdit::FIssue& Issue)
	{
		const FString ClassPath=Str(Row,TEXT("node_class"));
		if (!Row || !Str(Row,TEXT("parent")).IsEmpty() || ClassPath.IsEmpty())
			return Invalid(Issue,TEXT("Select a top-level Composite/Task (BehaviorTree) or Option (EQS) in this graph. Save new draft rows before querying."));
		auto* Tree=Cast<UBehaviorTree>(&Asset);
		UClass* Class=LoadClass<UAIGraphNode>(nullptr,*ClassPath);
		if (!Class || Class->HasAnyClassFlags(CLASS_Abstract) ||
			!(Tree ? Class->IsChildOf<UBehaviorTreeGraphNode>() : Class->IsChildOf<UEnvironmentQueryGraphNode>()))
			return Invalid(Issue,TEXT("Select a top-level attachment parent in the same graph."));
		UEdGraph* Graph=Tree ? Tree->BTGraph : CastChecked<UEnvQuery>(&Asset)->EdGraph;
		if (!Graph)
		{
			TemporaryGraph.Reset(NewObject<UEdGraph>(GetTransientPackage(),
				Tree ? UBehaviorTreeGraph::StaticClass() : UEnvironmentQueryGraph::StaticClass(),NAME_None,RF_Transient));
			Graph=TemporaryGraph.Get();
		}
		Node.Reset(NewObject<UAIGraphNode>(Graph,Class,NAME_None,RF_Transient));
		Context.Parent=Node.Get();
		return true;
	}
};

// The public graph accepts either a full asset.find entry or a readable
// selector. Resolve both to the same native shape before assigning node IDs.
bool ExpandSelector(UObject& Asset,const FString& OwnedId,const FObject& Row,
	const FObject& Parent,AssetEdit::FIssue& Issue)
{
	using namespace QueryOwners::AiBehavior;
	HjsonWorkspace::DomainAuthoring::FDomainHjsonCandidateSelector Selector;
	HjsonWorkspace::FWorkspaceError ParseError;
	if (!HjsonWorkspace::DomainAuthoring::TryReadCandidateSelector(
		Child(Row,TEXT("candidate")),TEXT("/candidate"),Selector,ParseError))
	{
		const auto& Detail=ParseError.GetDiagnostic();
		Issue={Detail.Code,Detail.PublicMessage};return false;
	}
	auto* Tree=Cast<UBehaviorTree>(&Asset);
	FAiBehaviorCandidateContext Context;
	Context.TargetPath=Asset.GetPathName();
	Context.AttachmentKind=Str(Row,TEXT("attachment_kind"));
	Context.ParentAlias=Str(Row,TEXT("parent"));
	Contract::FDiagnostic Error;
	FAttachmentParent ProspectiveParent;
	if (!OwnedId.IsEmpty())
	{
		if (!Tree || !Context.ParentAlias.IsEmpty() || !Context.AttachmentKind.IsEmpty())
			return Invalid(Issue,TEXT("An owned decorator graph node cannot be an attachment."));
		UeAgentBehaviorTreeAuthoring::FGraphCapture Capture;
		if (!UeAgentBehaviorTreeAuthoring::CaptureGraph(*Tree,Capture,Error))
		{Issue={Error.Code,Error.PublicMessage};return false;}
		for (const auto& Owned:Capture.OwnedGraphs)
			if (Owned.Id==OwnedId) Context.Graph=const_cast<UEdGraph*>(Owned.NativeGraph);
		if (!Context.Graph) return Invalid(Issue,TEXT("Create the decorator first, then select a node in its owned graph."));
	}
	else if (!Context.ParentAlias.IsEmpty() && !ProspectiveParent.Bind(Asset,Parent,Context,Issue)) return false;
	FAiBehaviorCandidate Candidate;
	if (!TryResolveAiBehaviorCandidate(Asset,Selector.Name,{},Candidate,Error,Selector.Select,Context))
	{
		Issue={Error.Code,Error.PublicMessage};Issue.Desired=Row->TryGetField(TEXT("candidate"));
		Issue.Current=Error.ExpectedValue;return false;
	}
	if (!Candidate.bSupported || Candidate.GraphNodeType.IsEmpty())
		return Invalid(Issue,TEXT("Select a creatable graph node for this context."));
	Row->RemoveField(TEXT("candidate"));
	Row->SetStringField(TEXT("candidate_name"),Selector.Name);
	Row->SetStringField(TEXT("node_class"),Candidate.GraphNodeType);
	Row->SetStringField(TEXT("payload_class"),Candidate.PayloadType);
	auto Select=MakeShared<FJsonObject>();
	for (const auto& Field:Selector.Select) Select->SetStringField(Field.Key,Field.Value);
	Row->SetObjectField(TEXT("candidate_select"),Select);
	if (!Candidate.LogicMode.IsEmpty())
	{
		Row->SetStringField(TEXT("logic"),Candidate.LogicMode);
		if (!Row->HasField(TEXT("input_count"))) Row->SetNumberField(TEXT("input_count"),Candidate.DefaultInputCount);
	}
	if (!Tree && Parent)
	{
		if (!Row->HasField(TEXT("enabled"))) Row->SetBoolField(TEXT("enabled"),true);
		if (!Row->HasField(TEXT("order"))) Row->SetNumberField(TEXT("order"),0);
	}
	return true;
}

bool ResolveGraph(UObject& Asset,const FObject& Native,const FObject& Edited,const FObject& Map,
	FObject& Result,AssetEdit::FIssue& Issue,const FString& OwnedId={},const FString& OwnerAlias={})
{
	const auto Old=Child(Native,TEXT("nodes")),SourceRows=Child(Edited,TEXT("nodes")),Names=Group(Map,TEXT("nodes"));
	if (!SourceRows) return Invalid(Issue,TEXT("The graph requires a named node collection."));
	auto Rows=MakeShared<FJsonObject>(*SourceRows);
	// Resolve graph-level actions first so attachment order in the file is immaterial.
	for (bool bAttachment:{false,true}) for (const auto& Pair:SourceRows->Values)
	{
		if (Pair.Value->Type!=EJson::Object) return Invalid(Issue,TEXT("Each node requires an object."));
		const auto Source=Pair.Value->AsObject();
		const FString Parent=Str(Source,TEXT("parent"));
		if ((!Parent.IsEmpty())!=bAttachment) continue;
		const bool bRoot=OwnedId.IsEmpty() && Str(Source,TEXT("role"))==TEXT("root");
		if (!bRoot && !Source->HasField(TEXT("candidate"))) continue;
		FObject Row=MakeShared<FJsonObject>(*Source);
		const FString Alias=UaiJson::Name(Pair.Key);
		if (bRoot)
		{
			if (bAttachment || Row->HasField(TEXT("candidate"))) return Invalid(Issue,TEXT("A graph root has no candidate or parent."));
			Row->RemoveField(TEXT("role"));
			Row->SetStringField(TEXT("node_class"),(Asset.IsA<UBehaviorTree>() ?
				UBehaviorTreeGraphNode_Root::StaticClass() : UEnvironmentQueryGraphNode_Root::StaticClass())->GetPathName());
		}
		else if (!AssetEdit::NormalizeCandidateChoice(Row,Issue) ||
			!ExpandSelector(Asset,OwnedId,Row,bAttachment ? Child(Rows,Parent) : nullptr,Issue))
		{
			Issue.Key={TEXT("graph")};
			if (!OwnedId.IsEmpty()) {Issue.Key.Add(TEXT("owned_graphs"));Issue.Key.Add(OwnerAlias);}
			Issue.Key.Append({TEXT("nodes"),Alias,TEXT("candidate")});
			return false;
		}
		if (!Row->HasField(TEXT("pos")))
		{
			auto Pos=MakeShared<FJsonObject>();
			for (const TCHAR* Axis:{TEXT("x"),TEXT("y")})
			{
				if (auto Coordinate=Row->TryGetField(Axis)) Pos->SetField(Axis,Coordinate);
				else Pos->SetNumberField(Axis,0);
				Row->RemoveField(Axis);
			}
			Row->SetObjectField(TEXT("pos"),Pos);
		}
		Rows->SetObjectField(Alias,Row);
	}
	Result=MakeShared<FJsonObject>(*Native);
	auto New=MakeShared<FJsonObject>();
	for (const auto& Pair:Rows->Values)
	{
		if (!Names->HasField(Pair.Key))
		{
			const auto Class=Str(Pair.Value->AsObject(),TEXT("node_class"));
			FString Id=Class==UBehaviorTreeGraphNode_Root::StaticClass()->GetPathName() || Class==UEnvironmentQueryGraphNode_Root::StaticClass()->GetPathName()
				? TEXT("node:root") : TEXT("node:")+FGuid::NewGuid().ToString(EGuidFormats::DigitsWithHyphensLower);
			Names->SetStringField(Pair.Key,Id);
		}
	}
	FItems Edges;
	for (const auto& Pair:Rows->Values)
	{
		const auto Authored=Pair.Value->AsObject();
		const auto Id=Str(Names,UaiJson::Name(Pair.Key));
		auto Previous=Child(Old,Id);
		auto Item=Previous ? MakeShared<FJsonObject>(*Previous) : MakeShared<FJsonObject>();
		Item->RemoveField(TEXT("inputs"));
		Item->RemoveField(TEXT("outputs"));
		for (const auto& Field:Authored->Values)
		{
			if (Field.Key==TEXT("inputs") || Field.Key==TEXT("outputs")) continue;
			for (const auto* Hidden:MachineFields) if (UaiJson::Name(Field.Key)==Hidden) return Invalid(Issue,TEXT("Edit the readable native graph fields."));
			Item->SetField(Field.Key,Field.Value);
		}
		// WriteDraftValue copies only the edited path. Do not replay a shared
		// snapshot on a structural edit. Changed/new snapshots are projected
		// against their actual payloads after native node creation.
		if (Previous && Item->TryGetField(TEXT("properties"))==Previous->TryGetField(TEXT("properties")))
			Item->RemoveField(TEXT("properties"));
		const auto Parent=Str(Authored,TEXT("parent"));
		if (!Parent.IsEmpty())
		{
			if (!Rows->HasField(Parent)) return Invalid(Issue,TEXT("The attachment parent is absent from the selected graph."));
			Item->SetStringField(TEXT("parent"),Str(Names,Parent));
		}
		New->SetObjectField(Id,Item);
		const auto Inputs=Child(Authored,TEXT("inputs"));
		if (!Inputs) continue;
		for (const auto& Input:Inputs->Values)
		{
			const FString& InputName = UaiJson::Name(Input.Key);
			const auto Field=Child(Inputs,InputName);
			auto From=Field ? Field->TryGetField(TEXT("from")) : nullptr;
			if (!From || From->Type==EJson::Null) continue;
			const FItems Sources=From->Type==EJson::Array ? From->AsArray() : FItems{From};
			for (const auto& Source:Sources)
			{
				auto EndpointRow=Source->Type==EJson::Object ? Source->AsObject() : nullptr;
				const auto Node=Str(EndpointRow,TEXT("node"));
				if (!Rows->HasField(Node) || !EndpointRow->HasTypedField<EJson::String>(TEXT("pin"))) return Invalid(Issue,TEXT("A graph input needs a source node and pin."));
				auto Edge=MakeShared<FJsonObject>();
				Edge->SetObjectField(TEXT("from"),Endpoint(Str(Names,Node),Str(EndpointRow,TEXT("pin"))));
				Edge->SetObjectField(TEXT("to"),Endpoint(Id,InputName)); Edges.Add(MakeShared<FJsonValueObject>(Edge));
			}
		}
	}
	Result->SetObjectField(TEXT("nodes"),New);Result->SetArrayField(TEXT("connections"),MoveTemp(Edges));
	if (const auto Blackboard=Edited->TryGetField(TEXT("blackboard"))) Result->SetField(TEXT("blackboard"),Blackboard);
	if (auto OldOwned=Child(Native,TEXT("owned_graphs")))
	{
		auto NewOwned=MakeShared<FJsonObject>();
		if (auto Owned=Child(Edited,TEXT("owned_graphs"))) for (const auto& Pair:Owned->Values)
		{
			const FString& PairName = UaiJson::Name(Pair.Key);
			const FString OwnerId=Str(Names,PairName),Id=TEXT("decorator:")+OwnerId;
			FObject Before=Child(OldOwned,Id),Graph;
			Contract::FDiagnostic Error;
			if (!Before && !UeAgentBehaviorTreeAuthoring::BuildDefaultOwnedGraphDocument(OwnerId,Before,Error))
			{Issue={Error.Code,Error.PublicMessage};return false;}
			if (Pair.Value->Type!=EJson::Object || !ResolveGraph(Asset,Before,Pair.Value->AsObject(),Group(Group(Map,TEXT("owned_graphs")),PairName),Graph,Issue,Id,PairName)) return false;
			NewOwned->SetObjectField(Id,Graph);
		}
		Result->SetObjectField(TEXT("owned_graphs"),NewOwned);
	}
	return true;
}
}
bool FAiGraphDraftLayout::Read(UObject& Asset,FValue& Native,AssetEdit::FIssue& Issue)
{
	Contract::FDiagnostic Error;
	const bool Ok=Asset.IsA<UBehaviorTree>() ?
		UeAgentBehaviorTreeAuthoring::ReadGraphDocument(*CastChecked<UBehaviorTree>(&Asset),Native,Error,nullptr,DescribePins) :
		UeAgentEqsAuthoring::ReadGraphDocument(*CastChecked<UEnvQuery>(&Asset),Native,Error,nullptr,DescribePins);
	if (!Ok) Issue={Error.Code,Error.PublicMessage};
	return Ok;
}
void FAiGraphDraftLayout::Project(UObject& Asset,const FObject& Graph,const FObject& Previous,FObject& Visible)
{
	NativeOwner.Reset(&Asset);
	Native=Graph;Visible=MakeShared<FJsonObject>();ProjectGraph(Native,Previous,Bindings,Visible);
}
bool FAiGraphDraftLayout::Resolve(const FObject& Edited,FValue& Value,AssetEdit::FIssue& Issue)
{
	FObject Resolved;
	if (!ResolveGraph(*NativeOwner.Get(),Native,Edited,Bindings,Resolved,Issue)) return false;
	Value=MakeShared<FJsonValueObject>(Resolved);
	return true;
}
bool FAiGraphDraftLayout::Find(UObject& Asset,const FJsonObject& Request,const TArray<FString>& Key,const FJsonObject* Draft,FObject& Out,AssetEdit::FIssue& Issue)
{
	using namespace QueryOwners::AiBehavior;
	const bool bTree=Asset.IsA<UBehaviorTree>();
	const auto At=Request.GetObjectField(TEXT("at"));
	FAiBehaviorCandidateContext Context;Context.TargetPath=Asset.GetPathName();Context.bTargetMenu=true;
	Contract::FDiagnostic Error;
	FAttachmentParent ProspectiveParent;
	FObject DraftNodes;
	const FObject* Graph=nullptr;
	if (Draft && Draft->TryGetObjectField(TEXT("graph"),Graph)) DraftNodes=Child(*Graph,TEXT("nodes"));
	if (Key.Num()==4)
	{
		Context.ParentAlias=Key[2];
		Context.AttachmentKind=Key.Last().ToLower();
		if (Context.AttachmentKind==TEXT("decorators") || Context.AttachmentKind==TEXT("services") || Context.AttachmentKind==TEXT("tests"))
			Context.AttachmentKind.LeftChopInline(1);
		FObject Parent=Draft ? Child(DraftNodes,Key[2]) : Child(Child(Native,TEXT("nodes")),Str(Child(Bindings,TEXT("nodes")),Key[2]));
		if (Parent && Parent->HasField(TEXT("candidate")) && Str(Parent,TEXT("parent")).IsEmpty())
		{
			Parent=MakeShared<FJsonObject>(*Parent);
			if (!AssetEdit::NormalizeCandidateChoice(Parent,Issue) || !ExpandSelector(Asset,{},Parent,nullptr,Issue)) return false;
		}
		if (!ProspectiveParent.Bind(Asset,Parent,Context,Issue)) return false;
	}
	FString Search;Request.TryGetStringField(TEXT("text"),Search);
	FAiBehaviorCandidateQueryResult Result;
	if (!TryQueryAiBehaviorCandidates(Asset,Search,Result,Error,{},Context))
	{Issue={Error.Code,Error.PublicMessage};return false;}
	bool bTemplate=false; Request.TryGetBoolField(TEXT("template"),bTemplate);
	FItems Rows, Exact;
	auto Add=[&](const FString& Name,const FObject& Entry)
	{
		auto Row=MakeShared<FJsonObject>();Row->SetStringField(TEXT("name"),Name);
		if (bTemplate)
		{
			if (UClass* NodeClass=LoadClass<UEdGraphNode>(nullptr,*Str(Entry,TEXT("node_class"))))
			{
				UEdGraphNode* Node=NewObject<UEdGraphNode>(GetTransientPackage(),NodeClass);
				Node->AllocateDefaultPins();
				DescribePins(*Node,*Entry);
			}
			auto Where=MakeShared<FJsonObject>(*At);
			Where->SetArrayField(TEXT("key"),{MakeShared<FJsonValueString>(TEXT("graph")),MakeShared<FJsonValueString>(TEXT("nodes"))});
			auto Items=MakeShared<FJsonObject>();
			auto Names=DraftNodes ? DraftNodes : Child(Bindings,TEXT("nodes"));
			auto Alias=Name;for(int32 I=2;Names && Names->HasField(Alias);++I) Alias=Name+LexToString(I);
			Items->SetObjectField(Alias,Entry);Row->SetObjectField(TEXT("into"),Where);Row->SetObjectField(TEXT("entry"),Items);
		}
		Rows.Add(MakeShared<FJsonValueObject>(Row));
		if (bTemplate && !Search.IsEmpty())
		{
			const FString Path = Str(Entry, TEXT("payload_class"));
			const FString Class = FPackageName::ObjectPathToObjectName(Path);
			const FString Asset = FPackageName::GetLongPackageAssetName(FPackageName::ObjectPathToPackageName(Path));
			// A generated class can be addressed by the creating asset. Do not
			// infer identity from a match in a tooltip, category or class source.
			if (Name.Equals(Search, ESearchCase::IgnoreCase) || Path.Equals(Search, ESearchCase::IgnoreCase)
				|| Class.Equals(Search, ESearchCase::IgnoreCase)
				|| (Class == Asset + TEXT("_C") && Asset.Equals(Search, ESearchCase::IgnoreCase)))
				Exact.Add(Rows.Last());
		}
	};
	auto Position=MakeShared<FJsonObject>();Position->SetNumberField(TEXT("x"),0);Position->SetNumberField(TEXT("y"),0);
	if (Key.Num()==2 && !Child(Native,TEXT("nodes"))->HasField(TEXT("node:root")) && FString(TEXT("Root")).Contains(Search))
	{
		auto Entry=MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("node_class"),(bTree ? UBehaviorTreeGraphNode_Root::StaticClass() : UEnvironmentQueryGraphNode_Root::StaticClass())->GetPathName());
		Entry->SetObjectField(TEXT("pos"),Position);Add(TEXT("Root"),Entry);
	}
	for (const auto& Candidate:Result.Candidates)
	{
		if (!Candidate.bSupported || Candidate.GraphNodeType.IsEmpty() || Candidate.PayloadType.IsEmpty()) continue;
		auto Entry=MakeShared<FJsonObject>();Entry->SetStringField(TEXT("candidate_name"),Candidate.Name);
		Entry->SetStringField(TEXT("node_class"),Candidate.GraphNodeType);Entry->SetStringField(TEXT("payload_class"),Candidate.PayloadType);
		Entry->SetObjectField(TEXT("pos"),Position);
		if (Context.Parent) {Entry->SetStringField(TEXT("parent"),Context.ParentAlias);Entry->SetStringField(TEXT("attachment_kind"),Context.AttachmentKind);}
		if (Context.AttachmentKind==TEXT("test")) {Entry->SetBoolField(TEXT("enabled"),true);Entry->SetNumberField(TEXT("order"),0);}
		if (const auto* Source=Candidate.SelectionFields.Find(TEXT("class_source")))
		{
			auto Select=MakeShared<FJsonObject>();
			Select->SetStringField(TEXT("class_source"),*Source);
			Entry->SetObjectField(TEXT("candidate_select"),Select);
		}
		Add(Candidate.Name,Entry);
	}
	if (!Exact.IsEmpty()) Rows = MoveTemp(Exact);
	Out=MakeShared<FJsonObject>();Out->SetArrayField(TEXT("items"),MoveTemp(Rows));return true;
}
}
