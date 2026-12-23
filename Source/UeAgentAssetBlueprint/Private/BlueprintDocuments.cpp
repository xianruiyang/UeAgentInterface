#include "BlueprintDraft.h"
#include "Composition/HjsonImport/UeAgentReflectedObjectRecord.h"
#include "Components/ActorComponent.h"
#include "Components/SceneComponent.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "Engine/Blueprint.h"
#include "Animation/AnimBlueprint.h"
#include "AnimationEditorUtils.h"
#include "Domains/Animation/Authoring/UeAgentAnimationAuthoringDocuments.h"
#include "WidgetBlueprint.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "K2Node_CallFunction.h"
#include "K2Node_Variable.h"
#include "K2Node_VariableSet.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Misc/Paths.h"
#include "UeAgentDraftProperties.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringNativeDefaults.h"

namespace UE::UAI::BlueprintDraft
{
	namespace
	{
		FString ReadableKey(const FString& Name,const FString& Identity,const FObject& Previous,FObject& Current)
		{
			if (Previous && !Identity.IsEmpty())
				for (const auto& P : Previous->Values) if (P.Value->Type==EJson::String && P.Value->AsString()==Identity)
				{ Current->SetStringField(P.Key,Identity); return P.Key; }
			const FString Base=Name.IsEmpty()?TEXT("Item"):Name;
			FString Key=Base;
			for (int32 N=2;Current->HasField(Key) || (Previous && Previous->HasField(Key));++N) Key=Base+TEXT("#")+FString::FromInt(N);
			Current->SetStringField(Key,Identity); return Key;
		}
		FObject Object(const FObject& Parent,const FString& Key)
		{
			const FObject* Value=nullptr;
			return Parent && Parent->TryGetObjectField(Key,Value) ? *Value : nullptr;
		}
		FString NodeName(UEdGraphNode& Node)
		{
			if (auto* Call=Cast<UK2Node_CallFunction>(&Node))
			{
				FString Name=Call->FunctionReference.GetMemberName().ToString();
				Name.RemoveFromStart(TEXT("K2_")); if (!Name.IsEmpty()) return Name;
			}
			if (auto* Visited=Cast<UK2Node_Variable>(&Node))
				return (Node.IsA<UK2Node_VariableSet>() ? FString(TEXT("Set ")) : FString(TEXT("Get ")))+Visited->GetVarName().ToString();
			FString Name=Node.GetNodeTitle(ENodeTitleType::ListView).ToString().Replace(TEXT("\n"),TEXT(" ")).TrimStartAndEnd();
			return Name.IsEmpty() ? Node.GetClass()->GetName() : Name;
		}
		bool CaptureFields(UObject& Owner,bool bDefaults,FObject& Fields,FIssue& Issue)
		{
			UeAgentDetailsAuthoringService::FCapturePolicy Policy;
			Policy.bShowDefaultsOnly=bDefaults;
			FObject Native,Definitions;
			Contract::FDiagnostic Cause;
			if (!Composition::HjsonImport::CaptureReflectedObjectRecord(Owner,Policy,Native,Definitions,Cause))
				return Error(Issue,Cause.Code,Cause.PublicMessage);
			Fields=PropertyRows(*Native,TEXT("type"),TEXT("kind"));
			return true;
		}
		FString PinKey(const UEdGraphPin& Pin)
		{
			int32 Occurrence=0;
			for (auto* Other : Pin.GetOwningNode()->Pins)
			{
				if (Other && Other->Direction==Pin.Direction && Other->PinName==Pin.PinName) ++Occurrence;
				if (Other==&Pin) break;
			}
			FString Name=Pin.PinName.ToString();
			if (Occurrence>1) Name+=TEXT("#")+FString::FromInt(Occurrence);
			return Name;
		}
		FObject Endpoint(const FLayout& Layout,const UEdGraphPin& Pin)
		{
			auto End=MakeShared<FJsonObject>();
			End->SetStringField(TEXT("node"),Layout.NodeKeys.FindRef(Pin.GetOwningNode()));
			End->SetStringField(TEXT("pin"),PinKey(Pin)); return End;
		}
		FObject GraphDocument(const FLayout& Layout,const UEdGraph& Graph)
		{
			auto Doc=MakeShared<FJsonObject>(),Nodes=MakeShared<FJsonObject>();
			for (UEdGraphNode* Node : Graph.Nodes) if (Node)
			{
				auto Row=MakeShared<FJsonObject>();
				Row->SetStringField(TEXT("class"),Node->GetClass()->GetPathName());
				Row->SetNumberField(TEXT("x"),Node->NodePosX); Row->SetNumberField(TEXT("y"),Node->NodePosY);
				if (const auto* Variable=Cast<UK2Node_Variable>(Node)) Row->SetStringField(TEXT("variable"),Variable->GetVarName().ToString());
				if (const auto* Call=Cast<UK2Node_CallFunction>(Node)) Row->SetStringField(TEXT("function"),Call->FunctionReference.GetMemberName().ToString());
				auto Inputs=MakeShared<FJsonObject>(),Outputs=MakeShared<FJsonObject>();
				for (const auto* Pin : Node->Pins) if (Pin && !Pin->bOrphanedPin)
				{
					auto Port=MakeShared<FJsonObject>();
					Port->SetStringField(TEXT("kind"),Pin->PinType.PinCategory.ToString());
					if (auto* Sub=Pin->PinType.PinSubCategoryObject.Get()) Port->SetStringField(TEXT("type"),Sub->GetPathName());
					if (Pin->Direction==EGPD_Input)
					{
						if (!Pin->LinkedTo.IsEmpty())
						{
							TArray<FValue> From;
							for (const auto* Linked : Pin->LinkedTo)
								if (Linked && Layout.NodeKeys.Contains(Linked->GetOwningNode()))
									From.Add(MakeShared<FJsonValueObject>(Endpoint(Layout,*Linked)));
							Port->SetArrayField(TEXT("from"),MoveTemp(From));
						}
						if (!Pin->bDefaultValueIsIgnored)
							Port->SetStringField(TEXT("value"),Pin->GetDefaultAsString());
						Inputs->SetObjectField(PinKey(*Pin),Port);
					}
					else Outputs->SetObjectField(PinKey(*Pin),Port);
				}
				Row->SetObjectField(TEXT("inputs"),Inputs);
				Row->SetObjectField(TEXT("outputs"),Outputs);
				Nodes->SetObjectField(Layout.NodeKeys.FindChecked(Node),Row);
			}
			Doc->SetObjectField(TEXT("nodes"),Nodes); return Doc;
		}
	}

FString GraphKind(const UBlueprint& Blueprint,UEdGraph* Graph)
{
	if (Blueprint.IsA<UAnimBlueprint>() && AnimationEditorUtils::IsAnimGraph(Graph)) return TEXT("anim");
	if (Blueprint.FunctionGraphs.Contains(Graph)) return TEXT("function");
	if (Blueprint.MacroGraphs.Contains(Graph)) return TEXT("macro");
	return Blueprint.UbergraphPages.Contains(Graph) ? TEXT("event_graph") : TEXT("graph");
}

FLayout::FLayout(UBlueprint& Blueprint,const FTarget& Target)
	{
		auto RootIds=MakeShared<FJsonObject>(); Bindings.Add(Entry,RootIds);
		FObject GraphIds=Group(RootIds,TEXT("graphs")),ComponentIds=MakeShared<FJsonObject>();
		Bindings.Add(Components,ComponentIds); Bindings.Add(Defaults,MakeShared<FJsonObject>());
		auto PreviousRoot=Object(Target.Bindings,Entry),PreviousComponents=Object(Target.Bindings,Components);
		auto MemberIds=Group(RootIds,TEXT("members"));
		for (const auto& Var:Blueprint.NewVariables)
			VariableKeys.Add(Var.VarName,ReadableKey(Var.VarName.ToString(),Var.VarGuid.ToString(),Object(PreviousRoot,TEXT("members")),MemberIds));
		TArray<UEdGraph*> Graphs; Blueprint.GetAllGraphs(Graphs);
		for (auto* Graph : Graphs) if (Graph)
		{
			const FString GraphKey=ReadableKey(Graph->GetName(),Graph->GraphGuid.ToString(),Object(PreviousRoot,TEXT("graphs")),GraphIds);
			FString File=TEXT("graphs") / (FPaths::MakeValidFileName(GraphKey)+TEXT(".hjson"));
			GraphFiles.Add(File,Graph);
		FObject Ids=MakeShared<FJsonObject>(),Prev=Object(Target.Bindings,File); Bindings.Add(File,Ids);
		for (UEdGraphNode* Node : Graph->Nodes) if (Node) NodeKeys.Add(Node,ReadableKey(NodeName(*Node),Node->NodeGuid.ToString(),Prev,Ids));
		}
	if (USimpleConstructionScript* SCS=Blueprint.SimpleConstructionScript)
			for (auto* Node : SCS->GetAllNodes()) if (Node)
			{
				const FString Key=ReadableKey(Node->GetVariableName().ToString(),Node->VariableGuid.ToString(),PreviousComponents,ComponentIds);
				if (Key!=Node->GetVariableName().ToString()) Group(ComponentIds,TEXT("$names"))->SetStringField(Node->GetVariableName().ToString(),Key);
				NodesByKey.Add(Key,Node); ComponentKeys.Add(Node,Key);
			}
	}
	bool ReadDocuments(const FTarget& Target,const TSet<FString>* Selection,IShardWriter& Writer,FIssue& Issue)
	{
		UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
		auto* Blueprint=OpenBlueprint(Target,Scratch,Issue);
		if (!Blueprint) return false;
		FLayout Layout(*Blueprint,Target);
		auto Selected=[&](const FString& File){return !Selection || Selection->Contains(File);};
		auto* WidgetBlueprint = Cast<UWidgetBlueprint>(Blueprint);
		auto* AnimBlueprint = Cast<UAnimBlueprint>(Blueprint);
		if (AnimBlueprint && Selected(AnimationSettingsFile))
		{
			FObject Document;
			Contract::FDiagnostic Cause;
			if (!UeAgentAnimationAuthoring::BuildAnimBlueprintSettingsDocument(*AnimBlueprint, Document, Cause))
				return Error(Issue, Cause.Code, Cause.PublicMessage);
			if (!Writer.Put(AnimationSettingsFile, Document.ToSharedRef(), nullptr, Issue)) return false;
		}
		if (WidgetBlueprint && Selected(Widgets) && !ReadWidgets(*WidgetBlueprint,Target,Writer,Issue)) return false;
		if (Selected(Entry))
		{
			auto Doc=MakeShared<FJsonObject>(),Graphs=MakeShared<FJsonObject>(),Members=MakeShared<FJsonObject>();
			Doc->SetStringField(TEXT("parent"),Blueprint->ParentClass->GetPathName());
			if (AnimBlueprint) Doc->SetStringField(TEXT("animation"), AnimationSettingsFile);
			if (WidgetBlueprint) Doc->SetStringField(TEXT("widget_tree"),Widgets);
			else Doc->SetStringField(TEXT("components"),Components);
			Doc->SetStringField(TEXT("class_defaults"),Defaults);
			for (const auto& G : Layout.GraphFiles)
			{
				auto Row=MakeShared<FJsonObject>();
				Row->SetStringField(TEXT("name"),G.Value->GetName());
				Row->SetStringField(TEXT("file"),G.Key);
			Row->SetStringField(TEXT("kind"),GraphKind(*Blueprint,G.Value));
				Graphs->SetObjectField(FPaths::GetBaseFilename(G.Key),Row);
			}
			for (const auto& Variable : Blueprint->NewVariables)
			{
				auto Row=MakeShared<FJsonObject>(); Row->SetStringField(TEXT("name"),Variable.VarName.ToString());
				Row->SetStringField(TEXT("kind"),Variable.VarType.PinCategory.ToString());
				if (auto* Type=Variable.VarType.PinSubCategoryObject.Get()) Row->SetStringField(TEXT("class"),Type->GetPathName());
				Row->SetStringField(TEXT("category"),Variable.Category.ToString());
				Members->SetObjectField(Layout.VariableKeys.FindChecked(Variable.VarName),Row);
			}
			Doc->SetObjectField(TEXT("members"),Members); Doc->SetObjectField(TEXT("graphs"),Graphs);
		if (!Writer.Put(Entry,Doc,Target.Create ? nullptr : Layout.Bindings.FindRef(Entry),Issue)) return false;
		}
		if (!WidgetBlueprint && Selected(Components))
		{
			auto Doc=MakeShared<FJsonObject>(),Rows=MakeShared<FJsonObject>();
			for (const auto& C : Layout.NodesByKey)
			{
				auto* Node=C.Value;
				if (!Node->ComponentTemplate) continue;
				auto Row=MakeShared<FJsonObject>();
				Row->SetStringField(TEXT("name"),Node->GetVariableName().ToString());
				Row->SetStringField(TEXT("class"),Node->ComponentTemplate->GetClass()->GetPathName());
				auto* Parent=Blueprint->SimpleConstructionScript->FindParentNode(Node);
				FString ParentName=Parent ? Layout.ComponentKeys.FindRef(Parent) : Node->ParentComponentOrVariableName.ToString();
				if (ParentName==TEXT("None")) ParentName.Reset();
				Row->SetStringField(TEXT("parent"),ParentName);
				FObject Fields;
				if (!CaptureFields(*Node->ComponentTemplate,false,Fields,Issue)) return false;
				Row->SetObjectField(TEXT("properties"),Fields);
				Rows->SetObjectField(C.Key,Row);
			}
			Doc->SetObjectField(TEXT("components"),Rows);
		if (!Writer.Put(Components,Doc,Target.Create ? nullptr : Layout.Bindings.FindRef(Components),Issue)) return false;
		}
		if (Selected(Defaults))
		{
			auto Doc=MakeShared<FJsonObject>();
			FObject Fields=MakeShared<FJsonObject>();
			if (auto* CDO=Blueprint->GeneratedClass ? Blueprint->GeneratedClass->GetDefaultObject(false) : nullptr)
				if (!CaptureFields(*CDO,true,Fields,Issue)) return false;
			Doc->SetObjectField(TEXT("properties"),Fields);
		if (!Writer.Put(Defaults,Doc,Layout.Bindings.FindRef(Defaults),Issue)) return false;
		}
		for (const auto& Graph : Layout.GraphFiles) if (Selected(Graph.Key))
		if (!Writer.Put(Graph.Key,GraphDocument(Layout,*Graph.Value).ToSharedRef(),Target.Create ? nullptr : Layout.Bindings.FindRef(Graph.Key),Issue)) return false;
		return true;
	}
}
