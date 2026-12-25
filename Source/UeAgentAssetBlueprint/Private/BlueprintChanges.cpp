#include "BlueprintDraft.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "Composition/GraphCompound/UeAgentCompileReadback.h"
#include "UeAgentJsonFields.h"
#include "Composition/HjsonImport/UeAgentReflectedObjectRecord.h"
#include "Components/ActorComponent.h"
#include "Core/ContentDiscovery/PaletteSearch/UeAgentPaletteSearchTypes.h"
#include "Domains/Blueprint/Authoring/UeAgentBlueprintAuthoringApplyProvider.h"
#include "Domains/Blueprint/Authoring/UeAgentBlueprintAssetLifecycle.h"
#include "Domains/Blueprint/Authoring/UeAgentBlueprintAuthoringIdentity.h"
#include "Domains/UMG/Authoring/UeAgentUmgAuthoringApplyProvider.h"
#include "Domains/UMG/Authoring/UeAgentUmgAuthoringRegistration.h"
#include "WidgetBlueprint.h"
#include "Animation/AnimBlueprint.h"
#include "Domains/Animation/Authoring/UeAgentAnimationAuthoringApplyProvider.h"
#include "Domains/Animation/Authoring/UeAgentAnimationAuthoringRegistration.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "Engine/Blueprint.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "K2Node_Variable.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "UeAgentDraftProperties.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringNativeDefaults.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringDiagnostics.h"

namespace UE::UAI::BlueprintDraft
{
namespace
{
	using namespace UeAgentBlueprintAuthoring;

	bool Removed(const FValue& Value)
	{
		bool Remove = false;
		return Value && Value->Type == EJson::Object && Value->AsObject()->TryGetBoolField(TEXT("$delete"), Remove) && Remove;
	}

	bool CheckRemovalUsers(const FLayout& Layout,const TArray<FDocumentEdit>& Edits,FIssue& Issue)
	{
		for (const auto& Edit : Edits)
		{
			if (Edit.File!=Components || Edit.Key.Num()!=2 || !Removed(Edit.Desired)) continue;
			const FString& Key=Edit.Key[1];
			auto* Owner=Layout.NodesByKey.FindRef(Key);
			if (!Owner) continue;
			TArray<FValue> Users;
			auto Add=[&](const FString& File,const FString& Collection,const FString& Member)
			{
				const bool Resolved=Edits.ContainsByPredicate([&](const FDocumentEdit& Other)
				{
					return Other.File==File && Other.Key.Num()>=2 && Other.Key[0]==Collection && Other.Key[1]==Member &&
						((Other.Key.Num()==2 && Removed(Other.Desired)) || (Other.Key.Num()==3 && Other.Key[2]==TEXT("parent")));
				});
				if (Resolved) return;
				auto At=MakeShared<FJsonObject>();
				At->SetStringField(TEXT("file"),File);
				At->SetArrayField(TEXT("key"),{MakeShared<FJsonValueString>(Collection),MakeShared<FJsonValueString>(Member)});
				Users.Add(MakeShared<FJsonValueObject>(At));
			};
			for (USCS_Node* Child : Owner->GetChildNodes()) if (Child) Add(Components,TEXT("components"),Layout.ComponentKeys.FindRef(Child));
			for (const auto& Graph : Layout.GraphFiles)
				for (UEdGraphNode* Node : Graph.Value->Nodes)
					if (const auto* Var=Cast<UK2Node_Variable>(Node);Var && Var->GetVarName()==Owner->GetVariableName())
						Add(Graph.Key,TEXT("nodes"),Layout.NodeKeys.FindRef(Node));
			if (!Users.IsEmpty())
			{
				Issue={TEXT("member_in_use"),TEXT("Choose how to handle these component children and graph references before removal."),Edit.Key};
				Issue.File=Edit.File; Issue.Current=MakeShared<FJsonValueArray>(MoveTemp(Users)); return false;
			}
		}
		return true;
	}

	class FBlueprintWrite final : public IPreparedWrite
	{
	public:
		FAssetApplyRequest Request;
		bool bWidget = false;
		FObject AnimDocument;
		bool Execute(FAssetApplyResult& Result)
		{
			if (AnimDocument)
			{
				UeAgentAnimationAuthoring::FAssetApplyRequest Anim;
				Anim.Kind = UeAgentAnimationAuthoring::EAssetKind::AnimBlueprint;
				Anim.AssetPath = Request.AssetPath;
				Anim.Operation = Request.Operation;
				Anim.Properties = Request.Properties;
				Anim.Document = AnimDocument;
				Anim.BlueprintSurfaces = MakeShared<FJsonObject>(*Request.ProviderExtension);
				for (const auto* Key : {TEXT("save"), TEXT("compile"), TEXT("parent_class")}) Anim.BlueprintSurfaces->RemoveField(Key);
				Anim.bSave = true;
				if (Request.bPreflightOnly)
				{
					UeAgentAnimationAuthoring::FWorkspaceInspectResult Checked;
					const bool Valid = UeAgentAnimationAuthoring::InspectAssetDraft(Anim, Checked);
					Result.Diagnostic = MoveTemp(Checked.Diagnostic);
					return Valid;
				}
				Anim.FinalReadback = [](auto&) {return true;};
				UeAgentAnimationAuthoring::FAssetApplyResult Native;
				const bool Saved = UeAgentAnimationAuthoring::ApplyAsset(Anim, Native, FGuid::NewGuid().ToString()) && Native.IsApplied() && Native.Asset;
				Result.Asset = Cast<UBlueprint>(Native.Asset);
				Result.bRollbackAttempted = Native.bRollbackAttempted;
				Result.bRollbackSucceeded = Native.bRollbackSucceeded;
				Result.Diagnostic = MoveTemp(Native.Diagnostic);
				return Saved;
			}
			if (!bWidget) return ApplyAsset(Request,Result);
			UeAgentUmgAuthoring::FAssetApplyRequest Widget;
			Widget.AssetPath = Request.AssetPath;
			Widget.Operation = Request.Operation;
			Widget.ProviderExtension = Request.ProviderExtension;
			Widget.Properties = Request.Properties;
			Widget.bPreflightOnly = Request.bPreflightOnly;
			Widget.FinalReadback = [](auto&) {return true;};
			UeAgentUmgAuthoring::FAssetApplyResult Native;
			const bool bOk = UeAgentUmgAuthoring::ApplyAsset(Widget,Native);
			Result.Asset = Native.Asset;
			Result.bRollbackAttempted = Native.bRollbackAttempted;
			Result.bRollbackSucceeded = Native.bRollbackSucceeded;
			Result.Diagnostic = MoveTemp(Native.Diagnostic);
			return bOk;
		}
		FWriteResult Commit() override
		{
			FAssetApplyResult Result;
			FWriteResult Out;
			Request.bPreflightOnly = false;
			if (!Execute(Result))
			{
				Out.State = Result.bRollbackSucceeded ? TEXT("restored") :
					(Result.bRollbackAttempted || Result.Diagnostic.MutationStarted.Get(false)) ? TEXT("unknown") : TEXT("not_started");
				Out.Issue = {Result.Diagnostic.Code, Result.Diagnostic.PublicMessage};
				return Out;
			}
			Out.State = TEXT("saved");
			Out.bSaved = true;
			if (Result.Asset) Out.PackageIdentity = Result.Asset->GetOutermost()->GetPersistentGuid();
			Out.Readback = UeAgentCompileReadback::AfterBatch(Request.AssetPath);
			return Out;
		}
	};

	bool ParentValue(const FLayout& Layout, const FValue& Value, const FObject& Spec, FIssue& Issue)
	{
		FString Name, Space = TEXT("relative");
		if (Value && Value->Type == EJson::Object)
		{
			const auto Choice = Value->AsObject();
			if (!Choice->TryGetStringField(TEXT("component"), Name) || !Choice->TryGetStringField(TEXT("keep"), Space)
				|| (Space != TEXT("relative") && Space != TEXT("actor")))
				return Error(Issue,TEXT("invalid_parent"),TEXT("Choose a component and set keep to relative or actor."));
		}
		else if (!Value || !Value->TryGetString(Name))
			return Error(Issue,TEXT("invalid_parent"),TEXT("Choose a component parent."));
		if (auto* Native = Layout.NodesByKey.FindRef(Name)) Name = Native->GetVariableName().ToString();
		Spec->SetStringField(TEXT("parent"), Name);
		Spec->SetStringField(TEXT("parent_space"), Space);
		return true;
	}

	bool PropertyChange(UObject& Owner, bool bDefaults, const FDocumentEdit& Edit, int32 Index,
		const FObject& Spec, const TCHAR* Collection, FIssue& Issue)
	{
		if (Edit.Key.Num() != Index + 4 || Edit.Key.Last() != TEXT("value"))
			return Error(Issue,TEXT("invalid_property"),TEXT("Edit the reflected property's value."));
		UeAgentDetailsAuthoringService::FCapturePolicy Policy;
		Policy.bShowDefaultsOnly = bDefaults;
		Contract::FDiagnostic Cause;
		const FString& Category = Edit.Key[Index+1];
		const FString& Field = Edit.Key[Index+2];
		if (auto* Node=Cast<UEdGraphNode>(&Owner))
		{
			const auto* Runtime=AnimNodeProperty(*Node);
			if (!Runtime || Runtime->GetName()!=Field)
				return Error(Issue,TEXT("property_missing"),TEXT("Choose a reflected setting of this animation node."));
			SelectAnimSettings(*Node,*Runtime,Policy);
		}
		TArray<FValue> Changes;
		if (!Composition::HjsonImport::ProjectObjectFieldEdit(Owner,Field,Category,Edit.Desired,Policy,Changes,Cause))
			return AssetEdit::NativeDraftError(Issue, Cause);
		const TArray<FValue>* Previous = nullptr;
		TArray<FValue> Descriptors;
		if (Spec->TryGetArrayField(Collection,Previous)) Descriptors = *Previous;
		Descriptors.Append(MoveTemp(Changes));
		Spec->SetArrayField(Collection,MoveTemp(Descriptors));
		return true;
	}

	bool ComponentChange(const FLayout& Layout,const FDocumentEdit& Edit,const FObject& Extension,FIssue& Issue)
	{
		const auto& K = Edit.Key;
		if (K.Num()<2 || K[0]!=TEXT("components")) return Error(Issue,TEXT("component_required"),TEXT("Choose a local SCS component."));
		auto* Node = Layout.NodesByKey.FindRef(K[1]);
		const FString Name = Node ? Node->GetVariableName().ToString() : K[1];
		auto Spec = Group(Group(Extension,TEXT("components")),Node ? Node->VariableGuid.ToString() : TEXT("component:")+Name);
		if (!Spec->HasField(TEXT("name"))) Spec->SetStringField(TEXT("name"),Name);
		if (K.Num()==2)
		{
			if (Removed(Edit.Desired)) { Spec->SetStringField(TEXT("operation"),TEXT("remove")); return true; }
			if (Node || !Edit.Desired || Edit.Desired->Type!=EJson::Object)
				return Error(Issue,TEXT("invalid_component"),TEXT("Use a new component entry with a native class or candidate."));
			Spec->SetStringField(TEXT("operation"),TEXT("create"));
			auto Input=Edit.Desired->AsObject();
			if (!AssetEdit::NormalizeCandidateChoice(Input,Issue)) return false;
			for (const auto& Field : Input->Values)
			{
				if (Field.Key==TEXT("parent")) { if (!ParentValue(Layout,Field.Value,Spec,Issue)) return false; }
				else if (Field.Key==TEXT("properties") && Field.Value->Type==EJson::Object)
				{
					FString ClassPath=String(*Input,TEXT("class"));
					const FObject* Candidate=nullptr;
					if (Input->TryGetObjectField(TEXT("candidate"),Candidate))
					{
						UeAgentPaletteSearch::FCandidate Resolved;Contract::FDiagnostic ErrorCause;TMap<FString,FString> Select;
						const FObject* Choice=nullptr;
						if ((*Candidate)->TryGetObjectField(TEXT("select"),Choice)) for (const auto& P:(*Choice)->Values)
							if (P.Value->Type==EJson::String) Select.Add(UaiJson::Name(P.Key),P.Value->AsString());
						if (!UeAgentPaletteSearch::TryResolveActorComponentCandidate(String(**Candidate,TEXT("name")),{},Resolved,ErrorCause,Select))
							return AssetEdit::NativeDraftError(Issue, ErrorCause);
						ClassPath=Resolved.AuthoringSelectors.FindRef(TEXT("component_class"));
					}
					auto* Class=ClassPath.IsEmpty() ? nullptr : LoadObject<UClass>(nullptr,*ClassPath);
					if (!Class || !Class->IsChildOf(UActorComponent::StaticClass())) return Error(Issue,TEXT("invalid_component_class"),TEXT("Choose a native component class before setting its properties."));
					for (const auto& Category:Field.Value->AsObject()->Values)
					{
						if (Category.Value->Type!=EJson::Object) return Error(Issue,TEXT("invalid_component_properties"),TEXT("Group component properties by category."));
						for (const auto& P:Category.Value->AsObject()->Values)
						{
							const FValue Desired=P.Value->Type==EJson::Object ? P.Value->AsObject()->TryGetField(TEXT("value")) : nullptr;
							if (!Desired) return Error(Issue,TEXT("invalid_property"),TEXT("Supply the native component property value."));
							FDocumentEdit New=Edit;New.Key.Append({TEXT("properties"),UaiJson::Name(Category.Key),UaiJson::Name(P.Key),TEXT("value")});New.Desired=Desired;
							if (!PropertyChange(*Class->GetDefaultObject(),false,New,2,Spec,TEXT("properties"),Issue)) return false;
						}
					}
				}
				else if (Field.Key==TEXT("class") || Field.Key==TEXT("candidate") || Field.Key==TEXT("name")) Spec->SetField(Field.Key,Field.Value);
				else return Error(Issue,TEXT("invalid_component_field"),TEXT("Select a native component candidate and edit its published properties."));
			}
			return true;
		}
		if (!Node) return Error(Issue,TEXT("component_missing"),TEXT("The selected component no longer exists."));
		if (K.Num()==3 && K[2]==TEXT("parent")) return ParentValue(Layout,Edit.Desired,Spec,Issue);
		if (K.Num()==3 && K[2]==TEXT("name")) { Spec->SetField(K[2],Edit.Desired); return true; }
		if (K[2]==TEXT("properties") && Node->ComponentTemplate)
			return PropertyChange(*Node->ComponentTemplate,false,Edit,2,Spec,TEXT("properties"),Issue);
		return Error(Issue,TEXT("immutable_component_field"),TEXT("Choose a component name, parent or editable property."));
	}

	FObject GraphSpec(const FObject& Extension, UEdGraph& Graph)
	{
		auto Spec = Group(Group(Extension,TEXT("graphs")),Graph.GraphGuid.ToString());
		if (!Spec->HasField(TEXT("name"))) Spec->SetStringField(TEXT("name"),Graph.GetName());
		return Spec;
	}

	FString NodeReference(const FLayout& Layout,const UEdGraph* Graph,const FString& Key)
	{
		if (UEdGraphNode* Node=Layout.FindNode(Graph,Key))
		{
			// A new factory seed is allocated for each preview and commit.
			// Its GUID belongs to the preview alone, unlike a persisted node.
			return Layout.bFactorySeed ? UeAgentBlueprintAuthoring::FactoryNodeReference(*Node) : Node->NodeGuid.ToString();
		}
		return Key;
	}

	FObject PinEndpoint(const FLayout& Layout,const UEdGraph* Graph,const FString& NodeKey,const FString& Pin,const FObject& Spec)
	{
		auto Out=MakeShared<FJsonObject>();
		Out->SetStringField(TEXT("node"),!Graph && NodeKey==String(*Spec,TEXT("name")) ? FString(TEXT("__entry__")) : NodeReference(Layout,Graph,NodeKey));
		FString Name,Occurrence;
		if (Pin.Split(TEXT("#"),&Name,&Occurrence,ESearchCase::CaseSensitive,ESearchDir::FromEnd) && Occurrence.IsNumeric())
		{
			Out->SetStringField(TEXT("pin"),Name);
			Out->SetNumberField(TEXT("pin_occurrence"),FCString::Atoi(*Occurrence)-1);
		}
		else Out->SetStringField(TEXT("pin"),Pin);
		return Out;
	}

	bool InputEdges(const FLayout& Layout,UEdGraph* Graph,const FDocumentEdit& Edit,const FObject& Spec,FIssue& Issue)
	{
		if (!Edit.Desired || Edit.Desired->Type!=EJson::Array)
			return Error(Issue,TEXT("invalid_connections"),TEXT("Use an array of source node and pin locations."));
		auto To=PinEndpoint(Layout,Graph,Edit.Key[1],Edit.Key[3],Spec);
		auto Edges=Group(Spec,TEXT("edges"));
		const TArray<FValue> Old = Edit.Current && Edit.Current->Type==EJson::Array ? Edit.Current->AsArray() : TArray<FValue>();
		const auto& New=Edit.Desired->AsArray();
		auto Append=[&](const TArray<FValue>& From,const TArray<FValue>& Other,const TCHAR* Operation)
		{
			for (const auto& Item : From)
			{
				if (!Item || Item->Type!=EJson::Object) return Error(Issue,TEXT("invalid_connection"),TEXT("A connection needs a node and pin."));
				if (Other.ContainsByPredicate([&](const FValue& V){return V && FJsonValue::CompareEqual(*V,*Item);})) continue;
				const auto Value=Item->AsObject();
				FString Node,Pin;
				if (!Value->TryGetStringField(TEXT("node"),Node) || !Value->TryGetStringField(TEXT("pin"),Pin))
					return Error(Issue,TEXT("invalid_connection"),TEXT("A connection needs a node and pin."));
				auto Edge=Group(Edges,TEXT("edge:")+FString::FromInt(Edges->Values.Num()+1));
				Edge->SetStringField(TEXT("operation"),Operation);
				Edge->SetObjectField(TEXT("from"),PinEndpoint(Layout,Graph,Node,Pin,Spec)); Edge->SetObjectField(TEXT("to"),To);
			}
			return true;
		};
		return Append(Old,New,TEXT("remove")) && Append(New,Old,TEXT("create"));
	}

	void SetPinDefault(const FLayout& Layout,UEdGraph* Graph,const FObject& Spec,const FObject& Node,
		const FString& NodeName,const FString& PinKey,const FValue& Value)
	{
		auto End=PinEndpoint(Layout,Graph,NodeName,PinKey,Spec);
			double Occurrence=0; End->TryGetNumberField(TEXT("pin_occurrence"),Occurrence);
			auto Pin=Group(Group(Node,TEXT("pin_defaults")),TEXT("pin:")+String(*End,TEXT("pin"))+TEXT(":")+FString::FromInt(int32(Occurrence)));
			Pin->SetStringField(TEXT("pin_name"),String(*End,TEXT("pin")));
			Pin->SetNumberField(TEXT("pin_occurrence"),Occurrence);
			Pin->SetField(TEXT("default_value"),Value);
	}

	bool GraphChange(const FLayout& Layout,UEdGraph* Graph,const FDocumentEdit& Edit,const FObject& Spec,FIssue& Issue)
	{
		const auto& K=Edit.Key;
		if (K.Num()<2 || K[0]!=TEXT("nodes")) return Error(Issue,TEXT("node_required"),TEXT("Select a node inside this graph."));

		if (K.Num()==5 && K[2]==TEXT("inputs") && K[4]==TEXT("from")) return InputEdges(Layout,Graph,Edit,Spec,Issue);
		FString Ref=NodeReference(Layout,Graph,K[1]);
		const bool Existing=Ref!=K[1];
		auto Node=Group(Group(Spec,TEXT("nodes")),Existing ? Ref : TEXT("native_action:")+K[1]);
		if (K.Num()==2)
		{
			if (Removed(Edit.Desired)) { Node->SetStringField(TEXT("operation"),TEXT("remove")); return true; }
			if (!Graph && K[1]==String(*Spec,TEXT("name")))
				return Error(Issue,TEXT("invalid_node"),TEXT("The graph name is reserved. UE creates the function entry; on the destination write inputs.execute.from: [{node: \"<function name>\", pin: \"then\"}]."));
			if (Existing || !Edit.Desired || Edit.Desired->Type!=EJson::Object)
				return Error(Issue,TEXT("invalid_node"),TEXT("Choose a native graph action for a new node."));
			Node->SetStringField(TEXT("operation"),TEXT("create")); Node->SetStringField(TEXT("id"),K[1]);
			auto Declaration=Edit.Desired->AsObject();
			if (!AssetEdit::NormalizeCandidateChoice(Declaration,Issue)) return false;
			for (const auto& F : Declaration->Values)
			{
				if (F.Key==TEXT("x") || F.Key==TEXT("y")) Group(Node,TEXT("pos"))->SetField(F.Key,F.Value);
				else if (F.Key==TEXT("candidate")) Node->SetField(F.Key,F.Value);
				else if (F.Key==TEXT("inputs") && F.Value->Type==EJson::Object)
				{
					for (const auto& Pair:F.Value->AsObject()->Values)
					{
						const FString Pin=UaiJson::Name(Pair.Key);
						if (Pair.Value->Type!=EJson::Object || Pair.Value->AsObject()->Values.IsEmpty())
							return Error(Issue,TEXT("invalid_input"),TEXT("Use the input pin's value or from location."));
						for (const auto& Input:Pair.Value->AsObject()->Values)
						{
							if (Input.Key==TEXT("value"))
								SetPinDefault(Layout,Graph,Spec,Node,K[1],Pin,Input.Value);
							else if (Input.Key==TEXT("from"))
							{
								FDocumentEdit Edge;
								Edge.File=Edit.File;
								Edge.Key={TEXT("nodes"),K[1],TEXT("inputs"),Pin,TEXT("from")};
								Edge.Desired=Input.Value;
								if (!InputEdges(Layout,Graph,Edge,Spec,Issue)) {Issue.Key=Edge.Key;return false;}
							}
							else
							{
							Issue={TEXT("invalid_input"),TEXT("A new input accepts {value: ...} or {from: [{node: \"...\", pin: \"...\"}]}. Omit read-only pin fields such as kind."),
									{TEXT("nodes"),K[1],TEXT("inputs"),Pin,UaiJson::Name(Input.Key)}};
								return false;
							}
						}
					}
				}
				else if (F.Key==TEXT("candidate_context") && F.Value->Type==EJson::Object)
				{
					const auto Context=F.Value->AsObject();
					FString Source,Pin;
					if (!Context->TryGetStringField(TEXT("node"),Source) || !Context->TryGetStringField(TEXT("pin"),Pin))
						return Error(Issue,TEXT("invalid_candidate_context"),TEXT("Choose the node and pin whose action menu was used."));
					auto Bound=PinEndpoint(Layout,Graph,Source,Pin,Spec);

					Node->SetObjectField(F.Key,Bound);
				}
				else
				{
					Issue={TEXT("invalid_node_field"),TEXT("Use the addable entry with candidate, optional x/y and inputs. UE creates a function's entry automatically."),
						{TEXT("nodes"),K[1],UaiJson::Name(F.Key)}};
					return false;
				}
			}
			return true;
		}
		if (!Existing) return Error(Issue,TEXT("node_missing"),TEXT("The selected node no longer exists."));
		if (K.Num()==6 && K[2]==TEXT("properties"))
		{
			if (auto* Owner=Layout.FindNode(Graph,K[1]))
				return PropertyChange(*Owner,false,Edit,2,Node,TEXT("properties"),Issue);
		}
		if (K.Num()==3 && (K[2]==TEXT("x") || K[2]==TEXT("y"))) { Group(Node,TEXT("pos"))->SetField(K[2],Edit.Desired); return true; }
		if (K.Num()==5 && K[2]==TEXT("inputs") && K[4]==TEXT("value"))
		{
			SetPinDefault(Layout,Graph,Spec,Node,K[1],K[3],Edit.Desired); return true;
		}
		return Error(Issue,TEXT("immutable_node_field"),TEXT("Choose a node position, reflected property value, editable pin default or input connection."));
	}

	bool Declaration(UBlueprint& Blueprint,const FLayout& Layout,const FDocumentEdit& Edit,const FObject& Extension,FIssue& Issue)
	{
		const auto& K=Edit.Key;
		if (K.Num()==1 && K[0]==TEXT("parent") && Edit.Desired && Edit.Desired->Type==EJson::String)
		{
			Extension->SetField(TEXT("parent_class"),Edit.Desired);
			return true;
		}
		if (K.Num()<2) return Error(Issue,TEXT("immutable_blueprint_field"),TEXT("Choose a graph or member declaration."));
		if (K[0]==TEXT("graphs"))
		{
			auto* Native=Layout.GraphFiles.FindRef(TEXT("graphs")/(K[1]+TEXT(".hjson")));
			if (Native)
			{
			auto Graph=GraphSpec(Extension,*Native);
			const FString Kind=GraphKind(Blueprint,Native);
			if (Kind==TEXT("anim") && ((!Native->bAllowDeletion && K.Num()==2 && Removed(Edit.Desired)) || (!Native->bAllowRenaming && K.Num()==3 && K[2]==TEXT("name"))))
				return Error(Issue,TEXT("animation_graph_required"),TEXT("The AnimBlueprint requires its default animation graph."));
			Graph->SetStringField(TEXT("graph_kind"),Kind==TEXT("anim") ? TEXT("function") : Kind);
				if (K.Num()==2 && Removed(Edit.Desired)) {Graph->SetStringField(TEXT("operation"),TEXT("remove"));return true;}
				if (K.Num()==3 && K[2]==TEXT("name")) {Graph->SetField(TEXT("name"),Edit.Desired);return true;}
			}
			else if (K.Num()==2 && Edit.Desired && Edit.Desired->Type==EJson::Object)
			{
				const auto Fields=Edit.Desired->AsObject();
				FString Name=K[1]; Fields->TryGetStringField(TEXT("name"),Name);
				const FString Kind=String(*Fields,TEXT("kind"));
				auto Graph=Group(Group(Extension,TEXT("graphs")),Kind+TEXT(":")+Name);
				Graph->SetStringField(TEXT("name"),Name); Graph->SetStringField(TEXT("graph_kind"),Kind);
				Graph->SetStringField(TEXT("operation"),TEXT("create"));return true;
			}
		}
		if (K[0]==TEXT("members"))
		{
			auto* Var=Blueprint.NewVariables.FindByPredicate([&](const FBPVariableDescription& V){return Layout.VariableKeys.FindRef(V.VarName)==K[1];});
			auto Member=Group(Group(Group(Extension,TEXT("members")),TEXT("variables")),Var ? Var->VarGuid.ToString() : K[1]);
			Member->SetStringField(TEXT("name"),Var ? Var->VarName.ToString() : K[1]);
			if (K.Num()==2 && Removed(Edit.Desired)){Member->SetStringField(TEXT("operation"),TEXT("remove"));return true;}
			auto Set=[&](const FString& Key,const FValue& Value)
			{
				if (Key==TEXT("name") || Key==TEXT("category")) {Member->SetField(Key,Value);return true;}
				if (Key==TEXT("kind")) {Group(Member,TEXT("type"))->SetField(TEXT("pin_category"),Value);return true;}
				if (Key==TEXT("class")) {Group(Member,TEXT("type"))->SetField(TEXT("pin_subcategory_object"),Value);return true;}
				if (!Var && Key==TEXT("value"))
				{
					auto Default=Group(Member,TEXT("default_property"));
					Default->SetStringField(TEXT("property_path"),String(*Member,TEXT("name")));
					Default->SetField(TEXT("value"),Value);
					return true;
				}
				return false;
			};
			if (K.Num()==3 && Set(K[2],Edit.Desired)) return true;
			if (!Var && K.Num()==2 && Edit.Desired && Edit.Desired->Type==EJson::Object)
			{
				Member->SetStringField(TEXT("operation"),TEXT("create"));
				FString NewName;
				if (Edit.Desired->AsObject()->TryGetStringField(TEXT("name"),NewName)) Member->SetStringField(TEXT("name"),NewName);
				for (const auto& F : Edit.Desired->AsObject()->Values) if (!Set(UaiJson::Name(F.Key),F.Value))
				{
					Issue={TEXT("invalid_member_field"),TEXT("Use a flat member such as {kind: \"bool\"}. Optional fields: name, category, class, value. Remove type/pin_type."),
						{TEXT("members"),K[1],UaiJson::Name(F.Key)}};
					return false;
				}
				if (!Member->HasField(TEXT("type")))
				{
					Issue={TEXT("blueprint_variable_type_missing"),TEXT("Set kind directly under the variable key, e.g. {kind: \"bool\"}. Query rules here for other kinds."),
						{TEXT("members"),K[1],TEXT("kind")}};
					return false;
				}
				return true;
			}
		}
		return Error(Issue,TEXT("invalid_declaration"),TEXT("Choose a supported Blueprint graph or member declaration."));
	}
}

bool PrepareChanges(const FTarget& Target,const TArray<FDocumentEdit>& Edits,TUniquePtr<IPreparedWrite>& Out,FIssue& Issue,TFunction<void(UBlueprint&,const TMap<const UEdGraphNode*,FString>&)> Inspect)
{
	UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
	UBlueprint* BP=OpenBlueprint(Target,Scratch,Issue);
	if (!BP) return false;
	FLayout Layout(*BP,Target);
	if (!CheckRemovalUsers(Layout,Edits,Issue)) return false;
	auto Write=MakeUnique<FBlueprintWrite>();
	auto* WidgetBlueprint = Cast<UWidgetBlueprint>(BP);
	Write->bWidget = WidgetBlueprint != nullptr;
	if (BP->IsA<UAnimBlueprint>())
	{
		Contract::FDiagnostic Cause;
		if (!UeAgentAnimationAuthoring::RegisterAuthoring(Cause)) return AssetEdit::NativeDraftError(Issue, Cause);
		Write->AnimDocument = Target.Create ? AnimationFactoryInputs(*Target.Create, Issue) : MakeShared<FJsonObject>();
		if (!Write->AnimDocument) return false;
	}
	auto& Request=Write->Request;
	Request.AssetPath=Target.Package; Request.AssetKind=TEXT("blueprint");
	Request.Operation=Target.Create ? UeAgentApplyInputContract::EOperation::Create : UeAgentApplyInputContract::EOperation::Update;
	Request.bCompactValues=true; Request.bPreflightOnly=true;
		Request.InspectProposed=MoveTemp(Inspect);
	auto Extension=MakeShared<FJsonObject>();
	Request.ProviderExtension=Extension;
	Extension->SetBoolField(TEXT("save"),true); Extension->SetBoolField(TEXT("compile"),true);
	if (Target.Create)
	{
		const FObject* Inputs=nullptr;
		const FString Parent=Target.Create->TryGetObjectField(TEXT("inputs"),Inputs) ? String(**Inputs,TEXT("parent")) : FString();
		Extension->SetStringField(TEXT("parent_class"),Parent.StartsWith(TEXT("/")) ? Parent : BP->ParentClass->GetPathName());
		if (WidgetBlueprint) Extension->SetBoolField(TEXT("folder_defaults"),true);
	}
	if (WidgetBlueprint)
	{
		Contract::FDiagnostic Cause;
		if (!UeAgentUmgAuthoring::RegisterAuthoring(Cause)) return AssetEdit::NativeDraftError(Issue, Cause);
		if (!PrepareWidgetEdits(*WidgetBlueprint,Edits,Extension,Issue)) return false;
	}
	TMap<FString,FObject> DeclaredGraphs;
	for (const auto& Edit:Edits)
	{
		if (Edit.File!=Entry) continue;
		if (!Declaration(*BP,Layout,Edit,Extension,Issue)) {Issue.File=Edit.File;if (Issue.Key.IsEmpty()) Issue.Key=Edit.Key;return false;}
		if (Edit.Key.Num()==2 && Edit.Key[0]==TEXT("graphs") && Edit.Desired && Edit.Desired->Type==EJson::Object && !Removed(Edit.Desired))
		{
			const auto Desc=Edit.Desired->AsObject();
			const FString Name=Edit.Key[1];
			const FString Id=String(*Desc,TEXT("kind"))+TEXT(":")+Name;
			DeclaredGraphs.Add(TEXT("graphs")/(Name+TEXT(".hjson")),Group(Group(Extension,TEXT("graphs")),Id));
		}
	}
	for (const auto& Edit : Edits)
	{
		if (WidgetBlueprint && Edit.File==Widgets) continue;
		if (Write->AnimDocument && Edit.File == AnimationSettingsFile)
		{
			if (Edit.Key.Num() != 2 || Edit.Key[0] != TEXT("settings") || !Edit.Desired)
			{ Issue = {TEXT("animation_setting_unknown"),TEXT("Select an animation Blueprint setting."),Edit.Key};return false; }
			Group(Write->AnimDocument,TEXT("settings"))->SetField(Edit.Key[1],Edit.Desired);
			continue;
		}
		bool Ok=false;
		if (Edit.File==Entry) continue;
		else if (Edit.File==Components) Ok=ComponentChange(Layout,Edit,Extension,Issue);
		else if (Edit.File==Defaults && BP->GeneratedClass && Edit.Key.Num() && Edit.Key[0]==TEXT("properties"))
			Ok=PropertyChange(*BP->GeneratedClass->GetDefaultObject(),true,Edit,0,Extension,TEXT("class_defaults"),Issue);
		else if (auto* Graph=Layout.GraphFiles.FindRef(Edit.File)) Ok=GraphChange(Layout,Graph,Edit,GraphSpec(Extension,*Graph),Issue);
		else if (const auto* Pending=DeclaredGraphs.Find(Edit.File)) Ok=GraphChange(Layout,nullptr,Edit,*Pending,Issue);
		else Error(Issue,TEXT("blueprint_owner_missing"),TEXT("The selected native Blueprint owner is unavailable."));
		if (!Ok) {if (Issue.Key.IsEmpty()) Issue.Key=Edit.Key;Issue.File=Edit.File;return false;}
	}
	FAssetApplyResult Checked;
	bool Valid;
	TArray<Contract::FDiagnostic> Observations;
	{
		UeAgentAuthoringDiagnostics::FScopedWarnings Warnings(false);
		Valid=Write->Execute(Checked);
		Observations=Warnings.GetWarnings();
	}
	for (const auto& Observation:Observations)
	{
		if (Observation.Code==TEXT("readback_mismatch") && Observation.PropertyPath==TEXT("OverrideMaterials"))
		{
			if (Valid)
			{
				Checked.Diagnostic=Observation;
				Checked.Diagnostic.Code=TEXT("material_slot_unavailable");
				Checked.Diagnostic.PublicMessage=TEXT("Unreal removed the material override. Select a mesh with a material slot at the requested index.");
				Valid=false;
			}
			continue;
		}
		UeAgentAuthoringDiagnostics::ReportConsistencyWarning(Observation);
	}
	if (!Valid)
	{
		AssetEdit::NativeDraftError(Issue, Checked.Diagnostic);
		if (Edits.Num()==1) {Issue.File=Edits[0].File;Issue.Key=Edits[0].Key;}
		const auto& Diagnostic=Checked.Diagnostic;
		// Multiple edits can be preflighted at once. Attribute an unresolved
		// candidate only if a single authored entry carries that exact name.
		if (!Diagnostic.CandidateName.IsEmpty())
		{
			const FDocumentEdit* Selected=nullptr;
			for (const auto& Edit:Edits)
			{
				if (!Edit.Desired || Edit.Desired->Type!=EJson::Object) continue;
				const FObject* Candidate=nullptr;
				FString Name;
				if (!Edit.Desired->AsObject()->TryGetObjectField(TEXT("candidate"),Candidate)
					|| !Candidate || !(*Candidate)->TryGetStringField(TEXT("name"),Name)
					|| Name!=Diagnostic.CandidateName) continue;
				if (Selected) {Selected=nullptr;break;}
				Selected=&Edit;
			}
			if (Selected)
			{
				Issue.File=Selected->File;
				Issue.Key=Selected->Key;
				Issue.Key.Add(TEXT("candidate"));
				if (!Diagnostic.CandidateChoices) Issue.Key.Add(TEXT("name"));
			}
		}
		FString Rejected;
		if (Diagnostic.Code==TEXT("reference_not_found_or_wrong_class") && Diagnostic.ActualValue)
			Diagnostic.ActualValue->TryGetString(Rejected);
		if (Diagnostic.Code==TEXT("material_slot_unavailable") && Diagnostic.ExpectedValue && Diagnostic.ExpectedValue->Type==EJson::Object)
			Diagnostic.ExpectedValue->AsObject()->TryGetStringField(TEXT("path"),Rejected);
		if (!Rejected.IsEmpty())
		{
			for (const auto& Edit:Edits)
			{
				if (Edit.File!=Components || Edit.Key.Num()!=2 || !Edit.Desired || Edit.Desired->Type!=EJson::Object) continue;
				const FObject* Properties=nullptr;
				if (!Edit.Desired->AsObject()->TryGetObjectField(TEXT("properties"),Properties)) continue;
				for (const auto& GroupPair:(*Properties)->Values)
				{
					if (GroupPair.Value->Type!=EJson::Object) continue;
					for (const auto& Field:GroupPair.Value->AsObject()->Values)
					{
						if (Field.Value->Type!=EJson::Object) continue;
						const auto Value=Field.Value->AsObject()->TryGetField(TEXT("value"));
						if (!Value) continue;
						const auto Locate=[&](const FValue& Item,int32 Index)
						{
							FString Path;
							if (!Item || !Item->TryGetString(Path) || Path.IsEmpty() ||
								(Path!=Rejected && Path!=FPackageName::ObjectPathToPackageName(Rejected))) return false;
							Issue.File=Edit.File;Issue.Key=Edit.Key;Issue.Key.Append({TEXT("properties"),UaiJson::Name(GroupPair.Key),UaiJson::Name(Field.Key),TEXT("value")});
							if (Index!=INDEX_NONE) {Issue.ArrayKeyParts.Add(Issue.Key.Num());Issue.Key.Add(FString::FromInt(Index));}
							return true;
						};
						if (Value->Type==EJson::Array)
						{
							const auto& Items=Value->AsArray();
							for (int32 I=0;I<Items.Num();++I) if (Locate(Items[I],I)) return false;
						}
						else if (Locate(Value,INDEX_NONE)) return false;
					}
				}
			}
		}
		return false;
	}
	Write->Request.InspectProposed={};
	Out=MoveTemp(Write);
	return true;
}
}
