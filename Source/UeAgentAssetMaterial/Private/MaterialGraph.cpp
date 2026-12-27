#include "MaterialDraft.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "UeAgentJsonFields.h"
#include "Core/HjsonWorkspace/UeAgentGraphAuthoringProjection.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialFunctionInterface.h"

namespace UE::UAI::MaterialDraft
{
using namespace UeAgentMaterialAuthoring;
namespace
{
FString PinAlias(const FString& Node,const FString& Name,int32 Occurrence,bool bInput)
{
	FString End,NodeAlias,Pin;
	HjsonWorkspace::FWorkspaceError Error;
	const auto Direction=bInput ? HjsonWorkspace::EGraphAuthoringEndpointDirection::Input : HjsonWorkspace::EGraphAuthoringEndpointDirection::Output;
	if (HjsonWorkspace::TryFormatGraphAuthoringEndpoint(Node,Name,Occurrence,Direction,End,Error))
		HjsonWorkspace::TryParseGraphAuthoringEndpoint(End,NodeAlias,Pin,Error);
	return Pin;
}
}
FObject SourceEndpoint(const FValue& From)
{
	// A material input has exactly one source. Accept the shared graph
	// writer's one-link list without changing the native readback shape.
	if (!From) return {};
	if (From->Type==EJson::Object) return From->AsObject();
	if (From->Type!=EJson::Array) return {};
	const auto& Links=From->AsArray();
	return Links.Num()==1 && Links[0] && Links[0]->Type==EJson::Object ? Links[0]->AsObject() : FObject{};
}
FString ExpressionName(UMaterialExpression& Expression)
{
	if (auto* Call=Cast<UMaterialExpressionMaterialFunctionCall>(&Expression);Call && Call->MaterialFunction)
		return Call->MaterialFunction->GetName();
	FString Name=Expression.GetClass()->GetName();
	Name.RemoveFromStart(TEXT("MaterialExpression"));return Name;
}
void CapturePins(UMaterialExpression& Expression,const FString& Alias,FJsonObject& Node)
{
	auto Interface=BuildExpressionPinInterface(Expression);
	auto Inputs=MakeShared<FJsonObject>();TArray<FValue> Outputs;
	for (const auto& Port:Interface->GetArrayField(TEXT("pins")))
	{
		auto P=Port->AsObject();const bool In=Field(*P,TEXT("direction"))==TEXT("input");
		const FString Pin=PinAlias(Alias,Field(*P,TEXT("name")),P->GetIntegerField(TEXT("occurrence")),In);
		if (In) Inputs->SetObjectField(Pin,MakeShared<FJsonObject>()); else Outputs.Add(MakeShared<FJsonValueString>(Pin));
	}
	Node.SetObjectField(TEXT("inputs"),Inputs);Node.SetArrayField(TEXT("outputs"),MoveTemp(Outputs));
}
bool FGraph::Capture(UObject& Owner,const FTarget& Target,bool bProperties,FIssue& Issue)
{
	FObject State;
	Contract::FDiagnostic Error;
	if (!BuildGraphState(Owner,State,Error)) return AssetEdit::NativeDraftError(Issue, Error);
	auto Nodes=MakeShared<FJsonObject>();
	Doc->SetObjectField(TEXT("nodes"),Nodes);
	const FObject* PreviousPtr=nullptr;
	if (Target.Bindings) Target.Bindings->TryGetObjectField(Graph,PreviousPtr);
	const FObject Previous=PreviousPtr ? *PreviousPtr : nullptr;
	TMap<FString,FString> Aliases;
	TMap<FGuid,UMaterialExpression*> NativeNodes;
	for (auto* E:GetGraphExpressions(*GetExpressionCollection(Owner))) if (E) NativeNodes.Add(E->MaterialExpressionGuid,E);
	for (const auto& Value : State->GetArrayField(TEXT("expressions")))
	{
		auto Row=Value->AsObject();
		FString Id=Field(*Row,TEXT("expression_guid")); FGuid Guid;
		if (!FGuid::Parse(Id,Guid)) return Fail(Issue,TEXT("expression_identity_missing"),TEXT("A native expression lost its identity."));
		auto* E=NativeNodes.FindRef(Guid); if (!E) return Fail(Issue,TEXT("expression_missing"),TEXT("A graph expression is unavailable."));
		FString Alias;
		if (Previous) for (const auto& Pair:Previous->Values)
			if (Pair.Value->Type==EJson::String && Pair.Value->AsString()==Id) {Alias=UaiJson::Name(Pair.Key);break;}
		const FString Base=ExpressionName(*E);
		if (Alias.IsEmpty()) {Alias=Base;for (int32 N=2;Nodes->HasField(Alias) || (Previous && Previous->HasField(Alias)) || Alias==TEXT("Material");++N) Alias=Base+TEXT("#")+FString::FromInt(N);}
		Ids->SetStringField(Alias,Id); Aliases.Add(Id,Alias); Expressions.Add(Alias,E);
		auto& Binding=Context.ExpressionsByAlias.Add(Alias);
		Binding.Guid=Guid;Binding.ClassPath=E->GetClass()->GetPathName();Binding.FunctionPath=Field(*Row,TEXT("material_function_path"));
		auto Node=MakeShared<FJsonObject>();
		Node->SetStringField(TEXT("class"),Binding.ClassPath);
		if (!Binding.FunctionPath.IsEmpty()) Node->SetStringField(TEXT("function"),Binding.FunctionPath);
		Node->SetNumberField(TEXT("x"),E->MaterialExpressionEditorX); Node->SetNumberField(TEXT("y"),E->MaterialExpressionEditorY);
		for (const TCHAR* Extra:{TEXT("custom_inputs"),TEXT("layer_stack")})
			if (auto Item=Row->TryGetField(Extra)) Node->SetField(Extra,Item);
		CapturePins(*E,Alias,*Node);
		if (bProperties) {FObject Properties;if (!CaptureFields(*E,Properties,Issue)) return false;Node->SetObjectField(TEXT("properties"),Properties);}
		Nodes->SetObjectField(Alias,Node);
	}
	if (auto* Material=Cast<UMaterial>(&Owner))
	{
		auto Root=MakeShared<FJsonObject>(),Inputs=MakeShared<FJsonObject>();
		Root->SetNumberField(TEXT("x"),Material->EditorX);Root->SetNumberField(TEXT("y"),Material->EditorY);
		for (auto Property:GetSupportedMaterialProperties()) if (Material->GetExpressionInputForProperty(Property))
			Inputs->SetObjectField(MaterialPropertyToString(Property),MakeShared<FJsonObject>());
		Root->SetObjectField(TEXT("inputs"),Inputs);Nodes->SetObjectField(TEXT("Material"),Root);
	}
	auto Connect=[&](const FJsonObject& Edge,bool Root)
	{
		const auto Source=Aliases.FindRef(Field(Edge,TEXT("from_guid")));
		const auto Dest=Root ? FString(TEXT("Material")) : Aliases.FindRef(Field(Edge,TEXT("to_guid")));
		const auto Input=Root ? Field(Edge,TEXT("material_property")) : PinAlias(Dest,Field(Edge,TEXT("input")),Edge.GetIntegerField(TEXT("input_occurrence")),true);
		const auto Output=PinAlias(Source,Field(Edge,TEXT("output")),Edge.GetIntegerField(TEXT("output_occurrence")),false);
		const FObject* Row=nullptr;
		if (!Nodes->TryGetObjectField(Dest,Row)) return false;
		auto Ports=(*Row)->GetObjectField(TEXT("inputs"));const FObject* Port=nullptr;
		if (!Ports->TryGetObjectField(Input,Port)) return false;
		auto End=MakeShared<FJsonObject>();End->SetStringField(TEXT("node"),Source);End->SetStringField(TEXT("pin"),Output);
		(*Port)->SetObjectField(TEXT("from"),End);
		return true;
	};
	for (const TCHAR* Collection:{TEXT("edges"),TEXT("root_inputs")})
		for (const auto& Edge:State->GetArrayField(Collection))
			if (!Connect(*Edge->AsObject(),FCString::Strcmp(Collection,TEXT("root_inputs"))==0))
				return Fail(Issue,TEXT("graph_pin_missing"),TEXT("A native connection could not be bound to its declared input."));
	return true;
}

bool FGraph::Prepare(UObject& Owner,const TArray<FDocumentEdit>& Edits,FObject& Out,FIssue& Issue)
{
	auto Source=Doc->GetObjectField(TEXT("nodes"));
	auto Specs=MakeShared<FJsonObject>();
	auto Connections=MakeShared<HjsonWorkspace::FGraphAuthoringConnectionContext>();
	Connections->bHasResolvedIntent=true;
	Context.Policy=EGraphApplyPolicy::PreserveExisting;Context.Connections=Connections;
	TMap<FString,TSet<FString>> ChangedInputs;
	for (const auto& Item:Source->Values)
	{
		const auto Row=Item.Value->AsObject();auto Spec=MakeShared<FJsonObject>();
		for (const TCHAR* K:{TEXT("x"),TEXT("y"),TEXT("custom_inputs"),TEXT("layer_stack")})
			if (auto V=Row->TryGetField(K)) Spec->SetField(K,V);
		if (Item.Key==TEXT("Material")) Spec->SetStringField(TEXT("id"),TEXT("material_root"));
		Specs->SetObjectField(Item.Key,Spec);
	}
	for (const auto& Edit:Edits) if (Edit.File==Graph)
	{
		Issue.File=Graph;Issue.Key=Edit.Key;
		const auto& K=Edit.Key;
		if (K.Num()<2 || K[0]!=TEXT("nodes")) return Fail(Issue,TEXT("invalid_node"),TEXT("Select a material graph node."));
		const FObject* Existing=nullptr;
		const bool Found=Specs->TryGetObjectField(K[1],Existing);
		if (K.Num()==2 && Edit.Desired && Edit.Desired->Type==EJson::Object)
		{
			auto Row=Edit.Desired->AsObject();
			bool Remove=false;
			if (Found && Row->TryGetBoolField(TEXT("$delete"),Remove) && Remove && K[1]!=TEXT("Material"))
			{Specs->RemoveField(K[1]);Source->RemoveField(K[1]);continue;}
			if (Found) return Fail(Issue,TEXT("candidate_required"),TEXT("Edit the existing node in place or use a new key to add a node."));
			FObject Spec=MakeShared<FJsonObject>(),Model=MakeShared<FJsonObject>();
			if (!PrepareNewNode(Owner,*this,Edit,Spec,Model,Issue)) return false;
			const FString Id=FGuid::NewGuid().ToString(EGuidFormats::DigitsWithHyphensLower);
			Spec->SetStringField(TEXT("id"),Id);
			Ids->SetStringField(K[1],Id);
			Specs->SetObjectField(K[1],Spec);Source->SetObjectField(K[1],Model);
			continue;
		}
		if (!Found) return Fail(Issue,TEXT("expression_missing"),TEXT("The material expression is unavailable."));
		const auto Spec=*Existing;
		if (K.Num()>=3 && K[2]==TEXT("layer_stack"))
		{
			FValue Stack=Spec->TryGetField(K[2]);
			if (!ProjectLayerEdit(Edit,3,Stack,Issue)) return false;
			Spec->SetField(K[2],Stack);
		}
		else if (K.Num()==3 && K[2]==TEXT("position"))
		{
			if (!ProjectNodePosition(Edit.Desired,*Spec,Issue)) return false;
		}
		else if (K.Num()==3 && (K[2]==TEXT("x") || K[2]==TEXT("y") || K[2]==TEXT("custom_inputs")))
			Spec->SetField(K[2],Edit.Desired);
		else if (K.Num()==3 && K[2]==TEXT("function") && Context.ExpressionsByAlias.Contains(K[1]) && Edit.Desired->Type==EJson::String)
			Context.ExpressionsByAlias[K[1]].FunctionPath=Edit.Desired->AsString();
		else if ((K.Num()==4 || (K.Num()==5 && K[4]==TEXT("from"))) && K[2]==TEXT("inputs"))
		{
			// A new port is diffed as a whole object. Resolve its name only after
			// the native graph has applied the proposed interface and properties.
			FValue From=Edit.Desired;
			if (K.Num()==4)
			{
				const FObject* Row=nullptr;
				if (!From || !From->TryGetObject(Row) || !Row || !Row->IsValid() ||
					(*Row)->Values.Num()!=1 || !(*Row)->HasField(TEXT("from")))
					return Fail(Issue,TEXT("invalid_input"),TEXT("Connect the input with a from endpoint."));
				From=(*Row)->TryGetField(TEXT("from"));
			}
			const auto Ports=Source->GetObjectField(K[1])->GetObjectField(TEXT("inputs"));
			if ((!From || From->IsNull()) && !Ports->HasField(K[3]))
				return Fail(Issue,TEXT("pin_missing"),TEXT("Choose a declared native input to disconnect."));
			auto Pin=MakeShared<FJsonObject>();
			if (From) Pin->SetField(TEXT("from"),From);
			Ports->SetObjectField(K[3],Pin);
			ChangedInputs.FindOrAdd(K[1]).Add(K[3]);
		}
		else if (K.Num()>=3 && K[2]==TEXT("properties") && Expressions.Contains(K[1]))
		{
			const TArray<FValue>* Old=nullptr;TArray<FValue> Changes;
			if (Spec->TryGetArrayField(TEXT("properties"),Old)) Changes=*Old;
			if (!ProjectField(*Expressions[K[1]],Edit,2,Changes,Issue)) return false;
			Spec->SetArrayField(TEXT("properties"),MoveTemp(Changes));
		}
		else return Fail(Issue,TEXT("immutable_material_field"),TEXT("Select a node position, native expression property or input connection."));
	}
	TArray<FValue> Edges;
	for (const auto& Item:Source->Values)
	{
		const FString& ItemName = UaiJson::Name(Item.Key);
		const FObject* Inputs=nullptr;if (!Item.Value->AsObject()->TryGetObjectField(TEXT("inputs"),Inputs)) continue;
		for (const auto& Input:(*Inputs)->Values)
		{
			const FString& InputName = UaiJson::Name(Input.Key);
			auto InputError=[&](const TCHAR* Code,const TCHAR* Message,const TCHAR* FieldName=nullptr)
			{
				Issue.File=Graph;
				Issue.Key={TEXT("nodes"),ItemName,TEXT("inputs"),InputName,TEXT("from")};
				if (FieldName) Issue.Key.Add(FieldName);
				return Fail(Issue,Code,Message);
			};
			if (Input.Value->Type!=EJson::Object) return InputError(TEXT("invalid_input"),TEXT("Use {from: {node: source, pin: output}}."));
			auto Value=Input.Value->AsObject()->TryGetField(TEXT("from"));if (!Value || Value->IsNull()) continue;
			auto End=SourceEndpoint(Value);
			if (!End) return InputError(TEXT("invalid_endpoint"),TEXT("Connect exactly one {node, pin} or set from to null to disconnect."));
			const auto From=Field(*End,TEXT("node")),Pin=Field(*End,TEXT("pin"));
			if (From.IsEmpty()) return InputError(TEXT("invalid_endpoint"),TEXT("Set node to the source key in {node, pin}."),TEXT("node"));
			if (Pin.IsEmpty()) return InputError(TEXT("invalid_endpoint"),TEXT("Set pin to the source output name in {node, pin}."),TEXT("pin"));
			if (!Specs->HasField(From)) return InputError(TEXT("source_node_missing"),TEXT("A connection still references a removed or unknown expression."),TEXT("node"));
			auto Edge=MakeShared<FJsonObject>();
			Edge->SetStringField(TEXT("from"),From+TEXT(".")+Pin);Edge->SetStringField(TEXT("to"),ItemName+TEXT(".")+InputName);
			Edges.Add(MakeShared<FJsonValueObject>(Edge));
			// A new expression may be fed by an existing expression. That wire
			// never existed and must still be applied and verified.
			if (Expressions.Contains(From) && (ItemName==TEXT("Material") || Expressions.Contains(ItemName)) &&
				!ChangedInputs.FindRef(ItemName).Contains(InputName))
				Connections->RecordUnchanged(From,Pin,ItemName,InputName);
		}
	}
	Out=MakeShared<FJsonObject>();Out->SetObjectField(TEXT("nodes"),Specs);Out->SetArrayField(TEXT("connections"),MoveTemp(Edges));return true;
}
}
