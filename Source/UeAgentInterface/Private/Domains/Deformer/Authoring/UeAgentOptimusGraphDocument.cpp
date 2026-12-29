#include "Domains/Deformer/Authoring/UeAgentOptimusGraphDocument.h"
#include "UeAgentAssetSearchText.h"
#include "UeAgentJsonFields.h"
#include "Composition/GraphCompound/UeAgentGraphCompoundDeformerProduction.h"
#include "Composition/GraphCompound/UeAgentGraphCompoundPcgAnimationRoutes.h"
#include "Composition/HjsonImport/UeAgentReflectedObjectRecord.h"
#include "Core/StateSemantic/UeAgentCanonicalValueJson.h"
#include "Utilities/AuthoringCore/UeAgentDetailsAuthoringService.h"
#include "Utilities/AuthoringCore/UeAgentDraftFieldRule.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "Utilities/AuthoringOperationApply/UeAgentAuthoringDirectApply.h"
#include "OptimusDeformer.h"
#include "OptimusNode.h"
#include "OptimusNodeGraph.h"
#include "UObject/Package.h"

namespace UeAgentDeformerAuthoring::GraphDocument
{
using namespace UE::UAI;
using namespace Composition::GraphCompound;
namespace
{
using FObject=TSharedPtr<FJsonObject>;
using FValue=TSharedPtr<FJsonValue>;
using FError=Contract::FDiagnostic;
struct FBindingCapture
{
	FString Target;
	FJsonObject& Names;
};
thread_local FBindingCapture* ActiveCapture=nullptr;
bool Fail(FError& Error,const TCHAR* Message)
{
	Error=FError::Failure(TEXT("deformer_graph_invalid"),Message,TEXT("deformer_graph"));
	return false;
}
FObject Child(const FObject& Object,const FString& Name)
{
	const FObject* Found=nullptr;
	return Object && Object->TryGetObjectField(Name,Found) ? *Found : nullptr;
}
FObject Group(const FObject& Object,const FString& Name)
{
	if (auto Existing=Child(Object,Name)) return Existing;
	auto Result=MakeShared<FJsonObject>();
	Object->SetObjectField(Name,Result);
	return Result;
}
FString NameFor(const FString& Base,const FObject& Rows)
{
	FString Name=Base;
	for (int32 I=2;Rows && Rows->HasField(Name);++I) Name=Base+FString::FromInt(I);
	return Name;
}
bool Same(const FValue& A,const FValue& B)
{
	return A==B || (A && B && StateSemantic::CanonicalJson::AreJsonValuesEquivalent(A,B));
}
UeAgentDetailsAuthoringService::FCapturePolicy NodePolicy()
{
	UeAgentDetailsAuthoringService::FCapturePolicy Policy;
	Policy.ExcludedProperties={TEXT("DisplayName"),TEXT("GraphPosition")};
	return Policy;
}
struct FLayout
{
	FObject Nodes=MakeShared<FJsonObject>();
	TMap<FString,UOptimusNode*> ByAlias;
	bool Capture(UOptimusDeformer& Asset,FError& Error)
	{
		const auto* Profile=FindPcgAnimationGraphRouteProfile(TEXT("animation.deformer_graph.topology.apply"));
		TArray<FGraphCompoundDeformerCapturedValue> Values;
		if (!Profile || !Asset.GetUpdateGraph()) return Fail(Error,TEXT("The Optimus update graph is unavailable."));
		if (!TryCaptureDeformerValues(*Profile,Asset,Values,Error,true,Asset.GetPathName())) return false;
		TMap<FString,UOptimusNode*> Native;
		for (UOptimusNode* Node:Asset.GetUpdateGraph()->GetAllNodes()) if (Node) Native.Add(Node->GetName(),Node);
		TMap<FString,FString> Aliases;
		for (const auto& Item:Values)
		{
			if (!Item.SemanticId.StartsWith(TEXT("item:"))) continue;
			const FString Id=Item.Value->GetStringField(TEXT("node_name"));
			auto* Node=Native.FindRef(Id);
			if (!Node) return Fail(Error,TEXT("An observed Optimus node could not be bound."));
			const FString Alias=Id;
			Aliases.Add(Item.SemanticId,Alias); ByAlias.Add(Alias,Node);
			auto Row=Group(Nodes,Alias);
			Row->SetStringField(TEXT("name"),Item.Value->GetStringField(TEXT("name")));
			Row->SetStringField(TEXT("type"),Node->GetClass()->GetName());
			Row->SetField(TEXT("position"),Item.Value->TryGetField(TEXT("position")));
			for (const FValue& Field:Item.Value->GetObjectField(TEXT("pin_interface"))->GetArrayField(TEXT("pins")))
			{
				const auto Pin=Field->AsObject();
				const auto Entry=Group(Group(Row,Pin->GetStringField(TEXT("direction"))==TEXT("input") ? TEXT("inputs") : TEXT("outputs")),Pin->GetStringField(TEXT("name")));
				if (auto Type=Pin->TryGetField(TEXT("type"))) Entry->SetField(TEXT("type"),Type);
			}
			FObject Properties,Definitions;
			if (!Composition::HjsonImport::CaptureReflectedObjectRecord(*Node,NodePolicy(),Properties,Definitions,Error)) return false;
			if (!Properties->Values.IsEmpty()) Row->SetObjectField(TEXT("settings"),Properties);
		}
		for (const auto& Item:Values)
		{
			if (!Item.SemanticId.StartsWith(TEXT("relation:"))) continue;
			auto From=Item.Value->GetObjectField(TEXT("from")),To=Item.Value->GetObjectField(TEXT("to"));
			const auto* Source=Aliases.Find(From->GetStringField(TEXT("node")));
			const auto* Target=Aliases.Find(To->GetStringField(TEXT("node")));
			if (!Source || !Target) return Fail(Error,TEXT("An Optimus connection has an unresolved node."));
			auto Endpoint=MakeShared<FJsonObject>();
			Endpoint->SetStringField(TEXT("node"),*Source);
			Endpoint->SetField(TEXT("pin"),From->TryGetField(TEXT("pin")));
			Group(Group(Child(Nodes,*Target),TEXT("inputs")),To->GetStringField(TEXT("pin")))->SetObjectField(TEXT("from"),Endpoint);
		}
		return true;
	}
};
template<typename TClasses>
UClass* FindNodeClass(const TClasses& Classes,const FString& Type,FError& Error)
{
	UClass* Result=nullptr;
	for (UClass* Class:Classes)
	{
		if (!Class || Class->HasAnyClassFlags(CLASS_Abstract|CLASS_Deprecated) || Class->GetName()!=Type) continue;
		if (Result)
		{
			Fail(Error,TEXT("The selected Optimus class name is ambiguous."));
			return nullptr;
		}
		Result=Class;
	}
	if (!Result) Fail(Error,TEXT("The selected Optimus class is absent from the native node menu."));
	return Result;
}
bool WriteSettings(UOptimusNode& Node,const FObject& Settings,const FObject& Before,FError& Error)
{
	FObject Changes=MakeShared<FJsonObject>();
	for (const auto& GroupItem:Settings->Values)
	{
		const FString& GroupItemName = UaiJson::Name(GroupItem.Key);
		auto Rows=Child(Settings,GroupItemName);
		if (!Rows) return Fail(Error,TEXT("Expected a named Optimus setting category."));
		for (const auto& Setting:Rows->Values)
		{
			const FString& SettingName = UaiJson::Name(Setting.Key);
			auto Field=Child(Rows,SettingName);
			if (!Field || !Field->HasField(TEXT("value"))) return Fail(Error,TEXT("Edit an Optimus node setting through its value."));
			auto Old=Child(Child(Before,GroupItemName),SettingName);
			const auto Value=Field->TryGetField(TEXT("value"));
			if (Old && Same(Old->TryGetField(TEXT("value")),Value)) continue;
			Group(Changes,GroupItemName)->SetObjectField(SettingName,Field);
		}
	}
	if (Changes->Values.IsEmpty()) return true;
	auto Spec=MakeShared<FJsonObject>();
	Spec->SetObjectField(TEXT("properties"),Changes);
	FObject Payload;
	if (!Composition::HjsonImport::ReadObjectFieldEdits(Node,Spec,NodePolicy(),Payload,Error)) return false;
	UeAgentAuthoringObjectApply::FOptions Options;
	// The node comes from this deformer's update graph, including a transient
	// transaction preview in its own package.
	Options.bAllowDomainAuthorizedOwners=true;
	Options.bCompactValues=true;
	UeAgentAuthoringDirectApply::FResult Result;
	if (UeAgentDetailsAuthoringService::ApplyObjectProperties(&Node,Payload,Options,Result)) return true;
	Error=Result.Diagnostic;
	return false;
}
}
UObject* CreateSeed(UPackage& Package,const FJsonObject& Inputs,FName Name,EObjectFlags Flags,FError& Error)
{
	FString Path;
	Inputs.TryGetStringField(TEXT("skeletal_mesh"),Path);
	return CreateOptimusSeed(Package,Name,Flags,Path,Package.GetName(),Error);
}
bool Read(UObject& Object,FValue& Value,FError& Error)
{
	auto* Asset=Cast<UOptimusDeformer>(&Object);
	if (!Asset) return Fail(Error,TEXT("Select an Optimus Deformer."));
	FLayout Layout;
	if (!Layout.Capture(*Asset,Error)) return false;
	auto Graph=MakeShared<FJsonObject>();
	Graph->SetObjectField(TEXT("nodes"),Layout.Nodes);
	Value=MakeShared<FJsonValueObject>(Graph);
	return true;
}
bool Apply(UObject& Object,const FValue& Value,const FString& Target,FError& Error)
{
	auto* Asset=Cast<UOptimusDeformer>(&Object);
	auto Rows=Value && Value->Type==EJson::Object ? Child(Value->AsObject(),TEXT("nodes")) : nullptr;
	if (!Asset || !Rows) return Fail(Error,TEXT("Supply the named nodes in the Optimus update graph."));
	FLayout Before;
	if (!Before.Capture(*Asset,Error)) return false;
	FDeformerSemanticGraphEdit Edit;
	Edit.TargetPath=Asset->GetPathName();
	const auto Classes=UOptimusNode::GetAllNodeClasses();
	for (const auto& Old:Before.ByAlias)
	{
		if (Rows->HasField(Old.Key)) continue;
		auto& Removed=Edit.Nodes.AddDefaulted_GetRef();
		Removed.Identity=Old.Key;Removed.ExistingName=Old.Value->GetFName();Removed.bRemove=true;
	}
	for (const auto& Pair:Rows->Values)
	{
		const FString& PairName = UaiJson::Name(Pair.Key);
		auto Row=Child(Rows,PairName);
		FString Type;
		if (!Row || !Row->TryGetStringField(TEXT("type"),Type)) return Fail(Error,TEXT("Choose an Optimus node type from its menu."));
		for (const TCHAR* Field:{TEXT("settings"),TEXT("inputs"),TEXT("position")})
			if (Row->HasField(Field) && !Child(Row,Field))
				return Fail(Error,TEXT("Optimus settings, inputs and position must each be an object when supplied."));
		auto& Item=Edit.Nodes.AddDefaulted_GetRef();
		Item.Identity=PairName;
		if (auto* Old=Before.ByAlias.FindRef(PairName))
		{
			if (Old->GetClass()->GetName()!=Type) return Fail(Error,TEXT("An existing Optimus node cannot change class."));
			Item.ExistingName=Old->GetFName();
		}
		else
		{
			Item.CreateClass=FindNodeClass(Classes,Type,Error);
			if (!Item.CreateClass) return false;
		}
		if (auto Pos=Child(Row,TEXT("position")))
		{
			if (!Pos->TryGetNumberField(TEXT("x"),Item.Position.X) || !Pos->TryGetNumberField(TEXT("y"),Item.Position.Y))
				return Fail(Error,TEXT("An Optimus node position requires x and y."));
			Item.bSetPosition=true;
		}
		if (auto Inputs=Child(Row,TEXT("inputs"))) for (const auto& Pin:Inputs->Values)
		{
			const FString& PinName = UaiJson::Name(Pin.Key);
			auto Entry=Child(Inputs,PinName);
			if (!Entry) return Fail(Error,TEXT("An Optimus pin requires a field object."));
			if (Entry->HasField(TEXT("from")))
			{
				auto Source=Child(Entry,TEXT("from"));
				auto& Edge=Edit.Connections.AddDefaulted_GetRef();
				Edge.ToNode=PairName;Edge.ToPin=PinName;
				if (!Source || !Source->TryGetStringField(TEXT("node"),Edge.FromNode) || !Source->TryGetStringField(TEXT("pin"),Edge.FromPin))
					return Fail(Error,TEXT("Choose the source node and output pin for the Optimus connection."));
			}
		}
	}
	TMap<FString,FName> Bound;
	if (!TryApplyDeformerSemanticGraph(*Asset,Edit,Bound,Error)) return false;
	TMap<FName,UOptimusNode*> Native;
	for (auto* Node:Asset->GetUpdateGraph()->GetAllNodes()) if (Node) Native.Add(Node->GetFName(),Node);
	for (const auto& Pair:Bound)
	{
		auto Row=Child(Rows,Pair.Key);
		if (!Row) continue;
		auto* Found=Native.FindRef(Pair.Value);
		if (!Found) return Fail(Error,TEXT("The native Optimus node could not be rebound."));
		if (auto Settings=Child(Row,TEXT("settings")); Settings && !WriteSettings(*Found,Settings,Child(Child(Before.Nodes,Pair.Key),TEXT("settings")),Error)) return false;
	}
	if (!TryApplyDeformerSemanticConnections(*Asset,Edit,Bound,Error)) return false;
	if (ActiveCapture && ActiveCapture->Target==Target)
	{
		for (auto& Pair:ActiveCapture->Names.Values)
		{
			const auto* Found=Bound.Find(Pair.Value->AsString());
			if (Found) Pair.Value=MakeShared<FJsonValueString>(Found->ToString());
		}
	}
	return true;
}
bool Compile(UObject& Object,FError& Error)
{
	auto* Asset=Cast<UOptimusDeformer>(&Object);
	return (Asset && Asset->Compile()) || Fail(Error,TEXT("The native Optimus graph failed to compile."));
}
bool DescribeSettings(const FJsonObject& Request,const TArray<FString>& Key,const FJsonObject* Draft,
	FObject& Out,AssetEdit::FIssue& Issue)
{
	const auto Row=AssetEdit::DraftMember(Draft,Key,3);
	FString Type;
	if (!Row || !Row->TryGetStringField(TEXT("type"),Type))
	{
		Issue={TEXT("deformer_graph_invalid"),TEXT("Choose an Optimus node type from its menu."),Key};
		return false;
	}
	FError Error;
	const auto* Class=FindNodeClass(UOptimusNode::GetAllNodeClasses(),Type,Error);
	if (!Class) return AssetEdit::NativeDraftError(Issue,Error);
	if (!AssetEdit::DescribeMemberProperties(*Class->GetDefaultObject<UOptimusNode>(),NodePolicy(),Request,Key,3,
		Out,Issue,Draft,TEXT("settings"))) return false;
	Out->GetObjectField(TEXT("rule"))->SetStringField(TEXT("prototype"),TEXT("class_defaults"));
	return true;
}
TSharedRef<FJsonObject> Candidates(const FJsonObject& Request,const FJsonObject* Draft)
{
	FString Search;
	bool Template=false;
	Request.TryGetStringField(TEXT("text"),Search);
	const UE::UAI::FAssetSearchText SearchText(Search);
	Request.TryGetBoolField(TEXT("template"),Template);
	const FObject* Graph=nullptr;
	FObject Existing=Draft && Draft->TryGetObjectField(TEXT("graph"),Graph) ? Child(*Graph,TEXT("nodes")) : nullptr;
	TArray<FValue> Items;
	for (UClass* Type:UOptimusNode::GetAllNodeClasses())
	{
		if (!Type || Type->HasAnyClassFlags(CLASS_Abstract|CLASS_Deprecated)) continue;
		const auto* Node=Type->GetDefaultObject<UOptimusNode>();
		FString Label=Node->GetDisplayName().ToString();
		if (Label.IsEmpty()) Label=Type->GetName();
		if (!SearchText.MatchesAny({Label,Type->GetName(),Node->GetDisplayName().BuildSourceString()})) continue;
		auto Row=MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("name"),Label);
		if (Template)
		{
			auto Entry=MakeShared<FJsonObject>();
			Group(Entry,NameFor(Label,Existing))->SetStringField(TEXT("type"),Type->GetName());
			Row->SetObjectField(TEXT("entry"),Entry);
			Row->SetField(TEXT("into"),Request.TryGetField(TEXT("at")));
		}
		Items.Add(MakeShared<FJsonValueObject>(Row));
	}
	auto Result=MakeShared<FJsonObject>();
	Result->SetArrayField(TEXT("items"),MoveTemp(Items));
	return Result;
}

namespace
{
FObject RenameLocations(const FObject& Rows,const FObject& Names)
{
	auto Out=MakeShared<FJsonObject>();
	for (const auto& Pair:Rows->Values)
	{
		const FString& PairName = UaiJson::Name(Pair.Key);
		auto Node=Child(Rows,PairName);
		if (!Node) {Out->SetField(Pair.Key,Pair.Value);continue;}
		auto Row=MakeShared<FJsonObject>(*Node);
		if (auto Inputs=Child(Node,TEXT("inputs")))
		{
			auto Rebound=MakeShared<FJsonObject>(*Inputs);
			for (const auto& Field:Inputs->Values)
			{
				auto Pin=Child(Inputs,UaiJson::Name(Field.Key)),Source=Child(Pin,TEXT("from"));
				FString Name,Bound;
				if (!Source || !Source->TryGetStringField(TEXT("node"),Name) || !Names->TryGetStringField(Name,Bound)) continue;
				auto Endpoint=MakeShared<FJsonObject>(*Source);Endpoint->SetStringField(TEXT("node"),Bound);
				auto Entry=MakeShared<FJsonObject>(*Pin);Entry->SetObjectField(TEXT("from"),Endpoint);
				Rebound->SetObjectField(Field.Key,Entry);
			}
			Row->SetObjectField(TEXT("inputs"),Rebound);
		}
		FString Name;
		Out->SetObjectField(Names->TryGetStringField(Pair.Key,Name) ? Name : PairName,Row);
	}
	auto Graph=MakeShared<FJsonObject>();Graph->SetObjectField(TEXT("nodes"),Out);return Graph;
}
}
FObject ProjectDraft(const FObject& Graph,const FObject& Previous,FObject& Bindings)
{
	auto Nodes=Child(Graph,TEXT("nodes"));
	FObject Inverse=MakeShared<FJsonObject>();
	Bindings=MakeShared<FJsonObject>();
	if (Previous) for (const auto& Pair:Previous->Values)
	{
		const FString Id=Pair.Value->AsString();
		if (Nodes->HasField(Id)) {Bindings->SetStringField(Pair.Key,Id);Inverse->SetStringField(Id,UaiJson::Name(Pair.Key));}
	}
	for (const auto& Pair:Nodes->Values) if (!Inverse->HasField(Pair.Key))
	{
		const auto Alias=NameFor(Pair.Value->AsObject()->GetStringField(TEXT("name")),Bindings);
		Bindings->SetStringField(Alias,UaiJson::Name(Pair.Key));Inverse->SetStringField(Pair.Key,Alias);
	}
	return RenameLocations(Nodes,Inverse);
}
FObject ResolveDraft(const FObject& Graph,FObject& Bindings)
{
	auto Nodes=Child(Graph,TEXT("nodes"));
	if (!Nodes) return nullptr;
	for (const auto& Pair:Nodes->Values)
		if (!Bindings->HasField(Pair.Key)) Bindings->SetStringField(Pair.Key,TEXT("new/")+UaiJson::Name(Pair.Key));
	return RenameLocations(Nodes,Bindings);
}
bool WithDraftBindings(const FString& Target,FJsonObject& Bindings,TFunctionRef<bool()> Execute)
{
	FBindingCapture Capture{Target,Bindings};
	TGuardValue<FBindingCapture*> Guard(ActiveCapture,&Capture);
	return Execute();
}
}
