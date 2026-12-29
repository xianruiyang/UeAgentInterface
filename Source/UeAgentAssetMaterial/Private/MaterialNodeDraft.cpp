#include "MaterialDraft.h"
#include "Core/ContentDiscovery/PaletteSearch/UeAgentPaletteSearchNaming.h"
#include "Core/HjsonWorkspace/DomainAuthoring/UeAgentDomainHjsonAuthoringKit.h"
#include "Domains/Material/Authoring/UeAgentMaterialAuthoringDescriptors.h"
#include "Domains/Material/Authoring/UeAgentMaterialAuthoringState.h"
#include "Domains/Material/Authoring/UeAgentMaterialExpressionResolver.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialFunctionInterface.h"
#include "UObject/Package.h"
#include "UeAgentEditDiscovery.h"
#include "UeAgentJsonFields.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringNativeDefaults.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"

namespace UE::UAI::MaterialDraft
{
using namespace UeAgentMaterialAuthoring;

// Menu hints, draft rules and property defaults must all see the expression
// initialized by the editor. Never put a probe into the user's live graph.
bool CreateNodePrototype(UObject& Owner,UClass* Class,UeAgentAuthoringNativeDefaults::FScratchScope& Scratch,
	UMaterialExpression*& Expression,FIssue& Issue)
{
	Contract::FDiagnostic Error;
	auto* Package=Scratch.CreateScratchPackage(Error);
	auto* Seed=Package ? CreateFactorySeed(GetAssetKind(&Owner),Package,NAME_None,RF_Transactional,Error) : nullptr;
	if (!Seed || !Scratch.AdoptObjectFromScratchPackage(Seed,Error)) return NativeDraftError(Issue,Error);
	Expression=CreateExpression(*Seed,Class,0,0);
	if (!Expression)
		return Fail(Issue,TEXT("material_expression_create_failed"),TEXT("UE could not initialize this expression in the preview graph."));
	return Scratch.AdoptObjectFromScratchPackage(Expression,Error) || NativeDraftError(Issue,Error);
}

bool NodeDefaults(UObject& Owner,const FObject& Row,UeAgentAuthoringNativeDefaults::FScratchScope& Scratch,
	UMaterialExpression*& Expression,FObject& Defaults,FObject& Identity,FIssue& Issue)
{
	auto Declaration=Row;
	if (!NormalizeCandidateChoice(Declaration,Issue)) return false;
	const FObject* Candidate=nullptr;
	Declaration->TryGetObjectField(TEXT("candidate"),Candidate);
	HjsonWorkspace::DomainAuthoring::FDomainHjsonCandidateSelector Parsed;
	HjsonWorkspace::FWorkspaceError SelectorError;
	Issue.Key.Add(TEXT("candidate"));
	if (!HjsonWorkspace::DomainAuthoring::TryReadCandidateSelector(
		Candidate ? *Candidate : nullptr,TEXT("candidate"),Parsed,SelectorError))
		return NativeDraftError(Issue,SelectorError.GetDiagnostic());

	FExpressionResolveRequest Request;
	Request.CatalogName=MoveTemp(Parsed.Name);
	Request.CatalogSelect=MoveTemp(Parsed.Select);
	Request.ContextAssetPath=Owner.GetPathName();
	FExpressionResolveResult Resolved;
	Contract::FDiagnostic Error;
	if (!ResolveExpression(Request,Resolved,Error)) return NativeDraftError(Issue,Error);
	// Only the native action resolver can supply the class/function. Do not take
	// a class path from a draft, or add a probe node to the user's graph.
	Identity=MakeShared<FJsonObject>();
	Identity->SetStringField(TEXT("expression_class"),Resolved.ExpressionClassPath);
	if (!CreateNodePrototype(Owner,Resolved.ExpressionClass,Scratch,Expression,Issue)) return false;
	if (Resolved.MaterialFunction)
	{
		auto* Call=Cast<UMaterialExpressionMaterialFunctionCall>(Expression);
		if (!Call || !Call->SetMaterialFunction(Resolved.MaterialFunction))
			return Fail(Issue,TEXT("material_function_assignment_failed"),TEXT("This function cannot be assigned to the expression."));
		Call->UpdateFromFunctionResource();
		Identity->SetStringField(TEXT("material_function_path"),Resolved.MaterialFunctionPath);
	}
	Issue.Key.Pop();
	return CaptureFields(*Expression,Defaults,Issue);
}

namespace
{
bool ProjectNewFields(UMaterialExpression& Expression,const FObject& Defaults,const FDocumentEdit& Edit,
	const FValue& Properties,FJsonObject& Spec,FIssue& Issue)
{
	Issue.Key.Add(TEXT("properties"));
	if (Properties->Type!=EJson::Object)
		return Fail(Issue,TEXT("invalid_field"),TEXT("Use properties.<group>.<field>.value from this node's rules."));
	TArray<FValue> Changes;
	for (const auto& Group:Properties->AsObject()->Values)
	{
		const FString& Category=UaiJson::Name(Group.Key);
		Issue.Key.Add(Category);
		const FObject* NativeGroup=nullptr;
		if (Group.Value->Type!=EJson::Object || !Defaults->TryGetObjectField(Category,NativeGroup))
			return Fail(Issue,TEXT("property_missing"),TEXT("Choose a property group from this node's rules."));
		for (const auto& Item:Group.Value->AsObject()->Values)
		{
			const FString& Name=UaiJson::Name(Item.Key);
			Issue.Key.Add(Name);
			const FObject* NativeField=nullptr;
			if (!(*NativeGroup)->TryGetObjectField(Name,NativeField))
				return Fail(Issue,TEXT("property_missing"),TEXT("Choose a field from this node's rules."));
			if (Item.Value->Type!=EJson::Object || !Item.Value->AsObject()->HasField(TEXT("value")))
				return Fail(Issue,TEXT("invalid_field"),TEXT("Supply a property row containing value."));
			const auto FieldRow=Item.Value->AsObject();
			for (const auto& Meta:FieldRow->Values)
			{
				if (Meta.Key==TEXT("value")) continue;
				const FValue Expected=(*NativeField)->TryGetField(Meta.Key);
				if (!Expected || !FJsonValue::CompareEqual(*Expected,*Meta.Value))
				{
					Issue.Key.Add(UaiJson::Name(Meta.Key));
					return Fail(Issue,TEXT("immutable_material_field"),TEXT("Only value is writable. Omit property metadata or keep the reflected values."));
				}
			}
			// Only omission inherits the destination's default. Even a value equal
			// to the probe may differ after placement in a populated graph.
			Issue.Key.Add(TEXT("value"));
			FDocumentEdit Change;
			Change.File=Edit.File;Change.Key=Issue.Key;Change.Desired=FieldRow->TryGetField(TEXT("value"));
			if (!ProjectField(Expression,Change,2,Changes,Issue)) return false;
			Issue.Key.Pop();
			Issue.Key.Pop();
		}
		Issue.Key.Pop();
	}
	Issue.Key.Pop();
	if (!Changes.IsEmpty()) Spec.SetArrayField(TEXT("properties"),MoveTemp(Changes));
	return true;
}

// An exported row is a usable copy only when its read-only columns identify
// an actual peer in this graph. Re-resolve its native menu choice below.
bool ResolveCopiedChoice(const FGraph& GraphState,FObject& Row,FIssue& Issue)
{
	const FString ClassPath=Field(*Row,TEXT("class"));
	const FString Function=Field(*Row,TEXT("function"));
	const auto Outputs=Row->TryGetField(TEXT("outputs"));
	if (Outputs && Outputs->Type==EJson::Array && (!Row->HasField(TEXT("function")) || Row->HasTypedField<EJson::String>(TEXT("function"))))
	{
		for (const auto& Pair:GraphState.Expressions)
		{
			const auto& Binding=GraphState.Context.ExpressionsByAlias.FindChecked(Pair.Key);
			if (Binding.ClassPath!=ClassPath || Binding.FunctionPath!=Function) continue;
			auto Native=MakeShared<FJsonObject>();
			CapturePins(*Pair.Value,Pair.Key,*Native);
			if (!FJsonValue::CompareEqual(*Outputs,*Native->TryGetField(TEXT("outputs")))) continue;
			if (Row->HasField(TEXT("candidate"))) return true;
			auto Candidate=MakeShared<FJsonObject>();
			Candidate->SetStringField(TEXT("name"),UeAgentPaletteSearch::ReadableSemanticName(ExpressionName(*Pair.Value)));
			Row=MakeShared<FJsonObject>(*Row);
			Row->SetObjectField(TEXT("candidate"),Candidate);
			return true;
		}
	}
	if (Row->HasField(TEXT("candidate")))
	{
		Issue.Key.Add(Outputs ? TEXT("outputs") : Row->HasField(TEXT("class")) ? TEXT("class") : TEXT("function"));
		return Fail(Issue,TEXT("immutable_material_field"),TEXT("Use the addable entry without class, function or outputs. Only intact same-graph copies may carry these fields."));
	}
	Issue.Key.Add(TEXT("candidate"));
	return Fail(Issue,TEXT("candidate_required"),TEXT("Use the addable entry with candidate, not a class path. Omit class, function and outputs. Set properties.<group>.<field>.value and inputs in the same node."));
}
}

bool ProjectNodePosition(const FValue& Value,FJsonObject& Spec,FIssue& Issue)
{
	const TArray<FValue>* Pair=nullptr;
	if (!Value || !Value->TryGetArray(Pair) || Pair->Num()!=2 || (*Pair)[0]->Type!=EJson::Number || (*Pair)[1]->Type!=EJson::Number)
		return Fail(Issue,TEXT("invalid_node_position"),TEXT("Use position: [x, y] with two numbers or omit layout."));
	Spec.SetField(TEXT("x"),(*Pair)[0]);
	Spec.SetField(TEXT("y"),(*Pair)[1]);
	return true;
}

bool PrepareNewNode(UObject& Owner,const FGraph& GraphState,const FDocumentEdit& Edit,FObject& Spec,FObject& Model,FIssue& Issue)
{
	auto Row=Edit.Desired->AsObject();
	const bool Copied=Row->HasField(TEXT("class")) || Row->HasField(TEXT("function")) || Row->HasField(TEXT("outputs"));
	if ((Copied || !Row->HasField(TEXT("candidate"))) && !ResolveCopiedChoice(GraphState,Row,Issue)) return false;
	if (!NormalizeCandidateChoice(Row,Issue)) return false;
	for (const auto& Item:Row->Values)
	{
		const FString& K=UaiJson::Name(Item.Key);
		if (K==TEXT("inputs"))
		{
			if (Item.Value->Type!=EJson::Object)
			{
				Issue.Key.Add(K);
				return Fail(Issue,TEXT("invalid_input"),TEXT("Use inputs.<name>.from with a source node and pin."));
			}
			Model->SetField(K,Item.Value);
		}
		else if (K==TEXT("position"))
		{
			if (!ProjectNodePosition(Item.Value,*Spec,Issue)) { Issue.Key.Add(K); return false; }
		}
		else if (K==TEXT("x") || K==TEXT("y") || K==TEXT("custom_inputs") || K==TEXT("layer_stack"))
		{
			if (!Row->HasField(TEXT("position")) || (K!=TEXT("x") && K!=TEXT("y")))
				Spec->SetField(K,Item.Value);
		}
		else if (K!=TEXT("candidate") && K!=TEXT("properties") && K!=TEXT("class") && K!=TEXT("function") && K!=TEXT("outputs"))
		{
			Issue.Key.Add(K);
			return Fail(Issue,TEXT("invalid_expression_field"),FString::Printf(
				TEXT("Unknown node field '%s'. Use candidate, position or x/y, properties, inputs, custom_inputs or layer_stack."),*K));
		}
	}
	const auto Properties=Row->TryGetField(TEXT("properties"));
	if (!Properties && !Copied)
	{
		Spec->SetField(TEXT("candidate"),Row->TryGetField(TEXT("candidate")));
		return true;
	}

	UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
	UMaterialExpression* Expression=nullptr;
	FObject Defaults,Identity;
	if (!NodeDefaults(Owner,Row,Scratch,Expression,Defaults,Identity,Issue)) return false;
	if (Copied && (Field(*Row,TEXT("class"))!=Field(*Identity,TEXT("expression_class"))
		|| Field(*Row,TEXT("function"))!=Field(*Identity,TEXT("material_function_path"))))
	{
		Issue.Key.Add(TEXT("candidate"));
		return Fail(Issue,TEXT("immutable_material_field"),TEXT("The copied identity disagrees with the chosen candidate. Use its addable entry."));
	}
	// Only a verified native identity flows into the planner; the graph gives the
	// copy a fresh id and the native planner still validates its ports and values.
	Spec->SetObjectField(TEXT("candidate_context"),Identity);
	return !Properties || ProjectNewFields(*Expression,Defaults,Edit,Properties,*Spec,Issue);
}
}
