#include "BlueprintDraft.h"
#include "Core/ContentDiscovery/PaletteSearch/UeAgentPaletteSearchTypes.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "InputAction.h"
#include "K2Node_EnhancedInputAction.h"
#include "K2Node_GetInputActionValue.h"
#include "Misc/PackageName.h"
#include "UObject/Package.h"
#include "UeAgentJsonFields.h"
#include "Composition/HjsonImport/UeAgentReflectedObjectRecord.h"
#include "Components/ActorComponent.h"
#include "Components/SceneComponent.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "Engine/Blueprint.h"
#include "Animation/AnimBlueprint.h"
#include "Domains/Blueprint/Authoring/UeAgentBlueprintNativeNormalization.h"
#include "UObject/UnrealType.h"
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
				{ Current->SetStringField(P.Key,Identity); return UaiJson::Name(P.Key); }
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
		bool CaptureFields(UObject& Owner,bool bDefaults,FObject& Fields,FIssue& Issue,const FStructProperty* Only=nullptr)
		{
			UeAgentDetailsAuthoringService::FCapturePolicy Policy;
			Policy.bShowDefaultsOnly=bDefaults;
			if (Only) UeAgentBlueprintAuthoring::SelectAnimSettings(*CastChecked<UEdGraphNode>(&Owner),*Only,Policy);
			FObject Native,Definitions;
			Contract::FDiagnostic Cause;
			if (!Composition::HjsonImport::CaptureReflectedObjectRecord(Owner,Policy,Native,Definitions,Cause))
				return AssetEdit::NativeDraftError(Issue, Cause);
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
		void DescribeNodeSource(const UEdGraphNode& Node,FJsonObject& Row)
		{
			Row.SetStringField(TEXT("class"),Node.GetClass()->GetPathName());
			if (const auto* Variable=Cast<UK2Node_Variable>(&Node))
				Row.SetStringField(TEXT("variable"),Variable->GetVarName().ToString());
			if (const auto* Call=Cast<UK2Node_CallFunction>(&Node))
				Row.SetStringField(TEXT("function"),Call->FunctionReference.GetMemberName().ToString());
		}
		FObject GraphDocument(const FLayout& Layout,UEdGraph& Graph,FIssue& Issue)
		{
			auto Doc=MakeShared<FJsonObject>(),Nodes=MakeShared<FJsonObject>();
			// The runtime struct, not the graph editor's transient pin/handler state,
			// carries non-pin settings. Use the same type test as GetFNodeProperty().
			TMap<UClass*,const FStructProperty*> RuntimeProperties;
			const bool bAnim=AnimationEditorUtils::IsAnimGraph(&Graph);
			for (UEdGraphNode* Node : Graph.Nodes) if (Node)
			{
				auto Row=MakeShared<FJsonObject>();
				if (bAnim)
				{
					if (!RuntimeProperties.Contains(Node->GetClass()))
						RuntimeProperties.Add(Node->GetClass(),UeAgentBlueprintAuthoring::AnimNodeProperty(*Node));
					if (const FStructProperty* Runtime=RuntimeProperties.FindRef(Node->GetClass()))
					{
						FObject Fields;
						if (!CaptureFields(*Node,false,Fields,Issue,Runtime)) return nullptr;
						if (!Fields->Values.IsEmpty()) Row->SetObjectField(TEXT("properties"),Fields);
					}
				}
				DescribeNodeSource(*Node,*Row);
				Row->SetNumberField(TEXT("x"),Node->NodePosX); Row->SetNumberField(TEXT("y"),Node->NodePosY);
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

void DescribeTemplatePins(const UEdGraphNode& Node,FJsonObject& Row)
{
	const auto TypeName=[](FName Category,FName Kind,const UObject* Type)
	{
		if (Type) return Category.ToString()+TEXT("<")+Type->GetName()+TEXT(">");
		return Kind.IsNone() ? Category.ToString() : Kind.ToString();
	};
	auto Inputs=MakeShared<FJsonObject>(),Outputs=MakeShared<FJsonObject>();
	TArray<FValue> Wired;
	for (const UEdGraphPin* Pin:Node.Pins)
	{
		if (!Pin || Pin->bOrphanedPin || Pin->bHidden || Pin->ParentPin) continue;
		const auto& T=Pin->PinType;
		FString Value=TypeName(T.PinCategory,T.PinSubCategory,T.PinSubCategoryObject.Get());
		if (T.IsArray()) Value+=TEXT("[]");
		if (T.IsSet()) Value=TEXT("set<")+Value+TEXT(">");
		if (T.IsMap())
		{
			const auto& V=T.PinValueType;
			Value=TEXT("map<")+Value+TEXT(",")+TypeName(V.TerminalCategory,V.TerminalSubCategory,V.TerminalSubCategoryObject.Get())+TEXT(">");
		}
		const FString Name=PinKey(*Pin);
		(Pin->Direction==EGPD_Input ? Inputs : Outputs)->SetStringField(Name,Value);
		if (UeAgentPaletteSearch::NeedsBlueprintConnection(*Pin)) Wired.Add(MakeShared<FJsonValueString>(Name));
	}
	Row.SetObjectField(TEXT("inputs"),Inputs);
	Row.SetObjectField(TEXT("outputs"),Outputs);
	if (!Wired.IsEmpty()) Row.SetArrayField(TEXT("connect"),MoveTemp(Wired));
}

FString GraphKind(const UBlueprint& Blueprint,UEdGraph* Graph)
{
	if (Blueprint.IsA<UAnimBlueprint>() && AnimationEditorUtils::IsAnimGraph(Graph)) return TEXT("anim");
	if (Blueprint.FunctionGraphs.Contains(Graph)) return TEXT("function");
	if (Blueprint.MacroGraphs.Contains(Graph)) return TEXT("macro");
	return Blueprint.UbergraphPages.Contains(Graph) ? TEXT("event_graph") : TEXT("graph");
}


FObject DescribeGraph(const FLayout& Layout,UEdGraph& Graph,FIssue& Issue) {return GraphDocument(Layout,Graph,Issue);}

UEdGraphNode* FLayout::FindNode(const UEdGraph* Graph,const FString& Key) const
{
	if (Graph) for (UEdGraphNode* Node:Graph->Nodes)
		if (Node && NodeKeys.FindRef(Node)==Key) return Node;
	return nullptr;
}

FLayout::FLayout(UBlueprint& Blueprint,const FTarget& Target,bool bIndexNames,const TSet<FString>* SelectedFiles)
	: bFactorySeed(Target.Create.IsValid())
	{
		auto RootIds=MakeShared<FJsonObject>(); Bindings.Add(Entry,RootIds);
		const FObject AnimFiles=Blueprint.IsA<UAnimBlueprint>() ? Group(RootIds,AnimFieldFiles) : nullptr;
		FObject GraphIds=Group(RootIds,TEXT("graphs")),ComponentIds=MakeShared<FJsonObject>();
		Bindings.Add(Components,ComponentIds); Bindings.Add(Defaults,MakeShared<FJsonObject>());
		auto PreviousRoot=Object(Target.Bindings,Entry),PreviousComponents=Object(Target.Bindings,Components);
		auto SearchIndex=[&](const FString& File,const FObject& Ids) -> FObject
		{
			if (!bIndexNames || (SelectedFiles && !SelectedFiles->Contains(File))) return nullptr;
			return Group(Ids,SearchMembers);
		};
		const auto ComponentIndex=SearchIndex(Components,ComponentIds);
		auto MemberIds=Group(RootIds,TEXT("members"));
		for (const auto& Var:Blueprint.NewVariables)
			VariableKeys.Add(Var.VarName,ReadableKey(Var.VarName.ToString(),Var.VarGuid.ToString(),Object(PreviousRoot,TEXT("members")),MemberIds));
		TArray<UEdGraph*> Graphs; Blueprint.GetAllGraphs(Graphs);
		for (auto* Graph : Graphs) if (Graph)
		{
			const FString GraphKey=ReadableKey(Graph->GetName(),Graph->GraphGuid.ToString(),Object(PreviousRoot,TEXT("graphs")),GraphIds);
			FString File=TEXT("graphs") / (FPaths::MakeValidFileName(GraphKey)+TEXT(".hjson"));
			GraphFiles.Add(File,Graph);
			if (AnimFiles && AnimationEditorUtils::IsAnimGraph(Graph)) AnimFiles->SetBoolField(File,true);
		FObject Ids=MakeShared<FJsonObject>(),Prev=Object(Target.Bindings,File); Bindings.Add(File,Ids);
		const auto Lookup=SearchIndex(File,Ids);
		for (UEdGraphNode* Node : Graph->Nodes) if (Node)
		{
			const FString NativeName=NodeName(*Node);
			const FString Key=ReadableKey(NativeName,Node->NodeGuid.ToString(),Prev,Ids);
			NodeKeys.Add(Node,Key);
			if (Lookup)
			{
				auto Info=MakeShared<FJsonObject>();
				DescribeNodeSource(*Node,*Info);
				// Keep the editor's labels in the private index. The instance key and
				// the function used by the importer must survive changes of UI language.
				if (Key!=NativeName) Info->SetStringField(TEXT("$native_name"),NativeName);
				const auto* Call=Cast<UK2Node_CallFunction>(Node);
				const UFunction* Function=Call ? Call->GetTargetFunction() : nullptr;
				const FText Title=Function ? Function->GetDisplayNameText() : Node->GetNodeTitle(ENodeTitleType::ListView);
				const FString Display=Title.ToString().TrimStartAndEnd();
				if (!Display.IsEmpty() && Display!=NativeName && Display!=Key)
					Info->SetStringField(TEXT("$menu_title"),Display);
				if (const FString* Source=FTextInspector::GetSourceString(Title); Source && !Source->IsEmpty()
					&& *Source!=Display && *Source!=NativeName && *Source!=Key)
					Info->SetStringField(TEXT("$source_title"),*Source);
				Lookup->SetObjectField(Key,MoveTemp(Info));
			}
			// Both Enhanced Input event and getter nodes derive their pins from
			// this object. ReconstructNode need not dirty the blueprint package.
			const UInputAction* Action=nullptr;
			if (const auto* Event=Cast<UK2Node_EnhancedInputAction>(Node)) Action=Event->InputAction;
			else if (const auto* Getter=Cast<UK2Node_GetInputActionValue>(Node)) Action=Getter->InputAction;
			if (Action && !Action->HasAnyFlags(RF_Transient) && Action->GetOutermost()!=GetTransientPackage())
				Group(Ids,InputSources)->SetBoolField(Action->GetOutermost()->GetName(),true);
		}
		}
	if (USimpleConstructionScript* SCS=Blueprint.SimpleConstructionScript)
			for (auto* Node : SCS->GetAllNodes()) if (Node)
			{
				const FString Key=ReadableKey(Node->GetVariableName().ToString(),Node->VariableGuid.ToString(),PreviousComponents,ComponentIds);
				if (Key!=Node->GetVariableName().ToString()) Group(ComponentIds,TEXT("$names"))->SetStringField(Node->GetVariableName().ToString(),Key);
				if (ComponentIndex)
				{
					auto Info=MakeShared<FJsonObject>();
					if (Node->ComponentTemplate) Info->SetStringField(TEXT("class"),Node->ComponentTemplate->GetClass()->GetPathName());
					if (Key!=Node->GetVariableName().ToString()) Info->SetStringField(TEXT("name"),Node->GetVariableName().ToString());
					ComponentIndex->SetObjectField(Key,MoveTemp(Info));
				}
				NodesByKey.Add(Key,Node); ComponentKeys.Add(Node,Key);
			}
	}
	FObject DescribeEntry(const FLayout& Layout,UBlueprint& Blueprint)
	{
		auto Doc=MakeShared<FJsonObject>(),Graphs=MakeShared<FJsonObject>(),Members=MakeShared<FJsonObject>();
		Doc->SetStringField(TEXT("parent"),Blueprint.ParentClass->GetPathName());
		if (Blueprint.IsA<UAnimBlueprint>()) Doc->SetStringField(TEXT("animation"), AnimationSettingsFile);
		if (Blueprint.IsA<UWidgetBlueprint>()) Doc->SetStringField(TEXT("widget_tree"),Widgets);
		else Doc->SetStringField(TEXT("components"),Components);
		Doc->SetStringField(TEXT("class_defaults"),Defaults);
		for (const auto& G : Layout.GraphFiles)
		{
			auto Row=MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("name"),G.Value->GetName());
			Row->SetStringField(TEXT("file"),G.Key);
			Row->SetStringField(TEXT("kind"),GraphKind(Blueprint,G.Value));
			Graphs->SetObjectField(FPaths::GetBaseFilename(G.Key),Row);
		}
		for (const auto& Variable : Blueprint.NewVariables)
		{
			auto Row=MakeShared<FJsonObject>(); Row->SetStringField(TEXT("name"),Variable.VarName.ToString());
			Row->SetStringField(TEXT("kind"),Variable.VarType.PinCategory.ToString());
			if (auto* Type=Variable.VarType.PinSubCategoryObject.Get()) Row->SetStringField(TEXT("class"),Type->GetPathName());
			Row->SetStringField(TEXT("category"),Variable.Category.ToString());
			Members->SetObjectField(Layout.VariableKeys.FindChecked(Variable.VarName),Row);
		}
		Doc->SetObjectField(TEXT("members"),Members); Doc->SetObjectField(TEXT("graphs"),Graphs);
		return Doc;
	}
	bool ReadDocuments(const FTarget& Target,const TSet<FString>* Selection,IShardWriter& Writer,FIssue& Issue)
	{
		UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
		auto* Blueprint=OpenBlueprint(Target,Scratch,Issue);
		if (!Blueprint) return false;
		FLayout Layout(*Blueprint,Target,!Target.Create,Selection);
		if (!Target.Create && !Selection)
			for (const auto& File : Layout.Bindings)
				if (const auto Inputs=Object(File.Value,InputSources))
					for (const auto& P : Inputs->Values)
						if (FPackageName::DoesPackageExist(UaiJson::Name(P.Key))) Writer.TrackPackage(UaiJson::Name(P.Key));
		auto Selected=[&](const FString& File){return !Selection || Selection->Contains(File);};
		auto* WidgetBlueprint = Cast<UWidgetBlueprint>(Blueprint);
		auto* AnimBlueprint = Cast<UAnimBlueprint>(Blueprint);
		if (AnimBlueprint && Selected(AnimationSettingsFile))
		{
			FObject Document;
			Contract::FDiagnostic Cause;
			if (!UeAgentAnimationAuthoring::BuildAnimBlueprintSettingsDocument(*AnimBlueprint, Document, Cause))
				return AssetEdit::NativeDraftError(Issue, Cause);
			if (!Writer.Put(AnimationSettingsFile, Document.ToSharedRef(), nullptr, Issue)) return false;
		}
		if (WidgetBlueprint && Selected(Widgets) && !ReadWidgets(*WidgetBlueprint,Target,Writer,Issue)) return false;
		if (Selected(Entry) && !Writer.Put(Entry,DescribeEntry(Layout,*Blueprint).ToSharedRef(),
			Target.Create ? nullptr : Layout.Bindings.FindRef(Entry),Issue)) return false;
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
		{
			const FObject Doc=DescribeGraph(Layout,*Graph.Value,Issue);
			if (!Doc || !Writer.Put(Graph.Key,Doc.ToSharedRef(),Target.Create ? nullptr : Layout.Bindings.FindRef(Graph.Key),Issue)) return false;
		}
		return true;
	}
}
