#include "Domains/Niagara/Authoring/UeAgentNiagaraDraft.h"
#include "UeAgentAssetSearchText.h"
#include "UeAgentEditDiscovery.h"
#include "QueryOwners/Niagara/UeAgentNiagaraModuleCandidateQuery.h"
#include "Misc/PackageName.h"
#include "Utilities/AuthoringCore/UeAgentDraftFieldRule.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringNativeDefaults.h"
#include "UeAgentJsonFields.h"
#include "Domains/Niagara/Authoring/UeAgentNiagaraDraftRenderers.h"
#include "Domains/Niagara/Authoring/UeAgentNiagaraDraftRelations.h"
#include "Domains/Niagara/UeAgentNiagaraStackValidation.h"
#include "Composition/GraphCompound/UeAgentCompileReadback.h"
#include "Domains/Niagara/UeAgentNiagaraSystemStructuralRefresh.h"
#include "Domains/Niagara/Authoring/UeAgentNiagaraAuthoringApplyProvider.h"
#include "Domains/Niagara/Authoring/UeAgentNiagaraAuthoringRegistration.h"
#include "Domains/Niagara/Authoring/UeAgentNiagaraAuthoringStateAccessors.h"
#include "Domains/Niagara/Authoring/UeAgentNiagaraStageModuleAuthoring.h"
#include "Domains/Niagara/Authoring/UeAgentNiagaraUserParameterAuthoring.h"
#include "NiagaraEmitter.h"
#include "NiagaraEmitterHandle.h"
#include "NiagaraNodeAssignment.h"
#include "NiagaraNodeFunctionCall.h"
#include "NiagaraNodeOutput.h"
#include "NiagaraScript.h"
#include "NiagaraSystem.h"
#include "UObject/Package.h"
#include "Utilities/AuthoringCore/UeAgentNativeDocumentDraft.h"
#include "Composition/HjsonImport/UeAgentReflectedObjectRecord.h"

namespace UeAgentNiagaraAuthoring
{
using namespace UE::UAI;
using namespace AssetEdit;
namespace
{
using namespace UeAgentNiagaraStageModuleAuthoring;
using FObject = TSharedPtr<FJsonObject>;
using FValue = TSharedPtr<FJsonValue>;

bool Fail(FIssue& Issue, const Contract::FDiagnostic& Error)
{
	return NativeDraftError(Issue, Error);
}

// A failure from ApplyAsset belongs to the collected request. The last edit
// visited during projection need not even be on the same stage.
bool FailApply(FIssue& Issue, const Contract::FDiagnostic& Error)
{
	Issue.File = TEXT("effect.hjson");
	Issue.Key.Reset();
	for (auto* Fact = &Error; Fact; Fact = Fact->PublicCause.Get())
	{
		FString Path = Fact->SemanticPointer;
		if (!Path.StartsWith(TEXT("/provider_extension/"))) Path = Fact->Source.InternalJsonPath;
		if (!Path.RemoveFromStart(TEXT("/provider_extension/"))) continue;
		TArray<FString> Keys;
		Path.ParseIntoArray(Keys, TEXT("/"), false);
		if (Keys.Num() < 2) continue;
		for (auto& Key : Keys)
			Key = Key.Replace(TEXT("~1"), TEXT("/")).Replace(TEXT("~0"), TEXT("~"));
		if (Keys[0] == TEXT("emitters") || Keys[0] == TEXT("user_parameters"))
		{
			Issue.Key = {Keys[0] == TEXT("emitters") ? TEXT("emitters") : TEXT("parameters"), Keys[1]};
			if (Keys.Num() > 2 && Keys[0] == TEXT("emitters"))
			{
				if (Keys[2] == TEXT("source_asset_path")) Issue.Key.Add(TEXT("source"));
				else if (Keys[2] == TEXT("enabled")) Issue.Key.Add(TEXT("enabled"));
				else if (Keys[2] == TEXT("remove")) Issue.Key.Add(TEXT("$delete"));
			}
			break;
		}
		if (Keys[0] != TEXT("stages") || Keys.Num() < 4 || Keys[2] != TEXT("modules")) continue;
		Issue.Key.Append(Keys.GetData(), 4);
		for (int32 I = 4; I < Keys.Num(); ++I)
		{
			const FString& Field = Keys[I];
			if (Field == TEXT("inputs") || Field == TEXT("dynamic_inputs"))
			{
				Issue.Key.Add(TEXT("inputs"));
				if (Keys.IsValidIndex(I + 1)) Issue.Key.Add(Keys[++I]);
				continue;
			}
			if (Field == TEXT("script_asset_path")) Issue.Key.Add(I == 4 ? TEXT("script") : TEXT("dynamic"));
			else if (Field == TEXT("module_index")) Issue.Key.Add(TEXT("index"));
			else if (Field == TEXT("assignment_targets")) Issue.Key.Add(TEXT("writes"));
			else if (Field == TEXT("remove")) Issue.Key.Add(TEXT("$delete"));
			else if (Field == TEXT("reset_to_source")) Issue.Key.Add(TEXT("$inherit"));
			else if (Field == TEXT("value")) Issue.Key.Add(Keys.IsValidIndex(I+1) && Keys[I+1] == TEXT("linked_parameter") ? TEXT("from") : TEXT("value"));
			break;
		}
		break;
	}
	return Fail(Issue, Error);
}

FObject Child(const FJsonObject& Owner, const FString& Key)
{
	const FObject* Value = nullptr;
	return Owner.TryGetObjectField(Key, Value) ? *Value : nullptr;
}

FObject ChildOrAdd(FJsonObject& Owner, const FString& Key)
{
	if (const auto Existing = Child(Owner, Key)) return Existing;
	const auto Added = MakeShared<FJsonObject>();
	Owner.SetObjectField(Key, Added);
	return Added;
}

FString ReadableKey(const FJsonObject& Owner, const FString& Base)
{
	FString Key = Base;
	for (int32 Index = 2; Owner.HasField(Key); ++Index) Key = Base + FString::FromInt(Index);
	return Key;
}

struct FStageView
{
	FResolvedStage Stage;
	TMap<FString, UNiagaraNodeFunctionCall*> Modules;
};

FValue PublicValue(const FValue& Value)
{
	if (Value && Value->Type == EJson::Object && Value->AsObject()->Values.Num() == 1)
		if (auto Literal = Value->AsObject()->TryGetField(TEXT("literal"))) return Literal;
	return Value;
}

FObject PublicInput(const FJsonObject& Payload)
{
	const auto Result = MakeShared<FJsonObject>();
	if (const auto Source = Child(Payload, TEXT("value")))
	{
		FString Parameter;
		if (Source->TryGetStringField(TEXT("linked_parameter"), Parameter))
		{
			Result->SetStringField(TEXT("from"), Parameter);
			return Result;
		}
	}
	if (const auto Value = Payload.TryGetField(TEXT("value"))) Result->SetField(TEXT("value"), PublicValue(Value));
	return Result;
}

bool CaptureInputs(UNiagaraNodeFunctionCall& Node, FJsonObject& Inputs, TSet<UNiagaraNodeFunctionCall*>& Active, FIssue& Issue)
{
	if (Active.Contains(&Node))
	{
		Issue = {TEXT("niagara_dynamic_input_cycle"), TEXT("The dynamic input links return to an active function.")};
		return false;
	}
	Active.Add(&Node);
	Contract::FDiagnostic Error;
	auto Overrides = MakeShared<FJsonObject>();
	if (!BuildInputOverrides(Node, Overrides, Error)) return Fail(Issue, Error);
	for (const auto& Pair : Overrides->Values)
		Inputs.SetObjectField(Pair.Key, PublicInput(*Pair.Value->AsObject()));
	TArray<FResolvedModuleInput> Fields;
	BuildResolvedModuleInputs(Node, Fields);
	for (const auto& Field : Fields)
	{
		auto* Pin = FindResolvedInputValuePin(Node, Field);
		auto* Dynamic = Pin ? FindDynamicInputForPin(*Pin) : nullptr;
		if (!Dynamic) continue;
		const auto Item = MakeShared<FJsonObject>();
		Item->SetStringField(TEXT("dynamic"), GetModuleScriptPath(*Dynamic));
		const auto Children = MakeShared<FJsonObject>();
		if (!CaptureInputs(*Dynamic, *Children, Active, Issue)) return false;
		Item->SetObjectField(TEXT("inputs"), Children);
		Inputs.SetObjectField(Node.IsA<UNiagaraNodeAssignment>() ? NormalizeAssignmentTargetName(Field.FullInputName) : Field.FullInputName, Item);
	}
	Active.Remove(&Node);
	return true;
}

// Resolve the same human-readable stage keys used by the exported document.
// Listing additions only needs output nodes, not every module input in the system.
static bool StageNames(UObject& Object, TArray<TPair<FString, FResolvedStage>>& Named, FIssue& Issue)
{
	Contract::FDiagnostic Error;
	TArray<FResolvedStage> Stages;
	if (!EnumerateStages(Object, Stages, Error)) return Fail(Issue, Error);
	FJsonObject Keys;
	for (auto& Stage : Stages)
	{
		if (!Stage.OutputNode) continue;
		const FString Usage = ScriptUsageToString(Stage.Usage);
		const FString Key = ReadableKey(Keys, Stage.EmitterName.IsEmpty() ? Usage : Stage.EmitterName + TEXT(".") + Usage);
		Keys.SetBoolField(Key, true);
		Named.Emplace(Key, MoveTemp(Stage));
	}
	return true;
}

static bool IsModuleList(const TArray<FString>& Key)
{
	return Key.Num() == 3 && Key[0] == TEXT("stages") && Key[2] == TEXT("modules");
}

static bool FindModules(UObject& Object, const FJsonObject& Request, const TArray<FString>& Key,
	const FJsonObject* Draft, FObject& Out, FIssue& Issue)
{
	using namespace UE::UAI::QueryOwners::Niagara;
	TArray<TPair<FString, FResolvedStage>> Stages;
	if (!StageNames(Object, Stages, Issue)) return false;
	const auto* Match = Stages.FindByPredicate([&](const auto& Pair) { return Pair.Key == Key[1]; });
	if (!Match)
	{
		Issue = {TEXT("niagara_stack_location_unknown"), TEXT("Select a stage from the current effect. Apply new emitter instances before querying their stages."), Key};
		return false;
	}
	const auto& Stage = Match->Value;
	FNiagaraModuleCandidateContext Context;
	Context.TargetUsage = ScriptUsageToString(Stage.Usage);
	Context.TargetUsageId = Stage.UsageId.ToString(EGuidFormats::DigitsWithHyphensLower);
	if (Stage.EmitterHandleId.IsValid()) Context.EmitterHandleId = Stage.EmitterHandleId.ToString(EGuidFormats::DigitsWithHyphensLower);
	FNiagaraModuleCandidateQueryResult Menu;
	Contract::FDiagnostic Error;
	if (!TryQueryNiagaraModuleCandidates(Object, FString(), Context, Menu, Error)) return Fail(Issue, Error);
	const auto Existing = DraftMember(Draft, Key, Key.Num());
	const FObject* At = nullptr;
	Request.TryGetObjectField(TEXT("at"), At);
	// Several native actions can publish the same script. The draft contract
	// identifies one script, never the ordinal of a particular menu action.
	TMap<FString,TArray<FString>> NamesByScript;
	for (const auto& Item : Menu.Candidates)
		if (Item.bSupported && !Item.ScriptAssetPath.IsEmpty())
			NamesByScript.FindOrAdd(Item.ScriptAssetPath).AddUnique(Item.Name);
	TSet<FString> Reserved;
	auto Lookup = [&](const FJsonObject& Single) -> FObject
	{
		FString Text, Source;
		bool bTemplate = false;
		Single.TryGetStringField(TEXT("text"), Text);
		Single.TryGetBoolField(TEXT("template"), bTemplate);
		const FObject* Select = nullptr;
		const bool bSelected = Single.TryGetObjectField(TEXT("select"), Select);
		if (bSelected && ((*Select)->Values.Num() != 1 || !(*Select)->TryGetStringField(TEXT("script"), Source) || Source.IsEmpty()))
		{
			Issue = {TEXT("niagara_module_select_invalid"), TEXT("Use the script returned in choose."), Key};
			return nullptr;
		}
		const UE::UAI::FAssetSearchText SearchText(Text);
		TArray<FValue> Rows;
		TMap<FString,TArray<FString>> ByName;
		for (const auto& Pair : NamesByScript)
		{
			if (bSelected && Source != Pair.Key) continue;
			const FString Stem = FPackageName::ObjectPathToObjectName(Pair.Key);
			if (!SearchText.Matches(Stem) && !Pair.Value.ContainsByPredicate(
				[&](const FString& Title){return SearchText.MatchesAny({Title,Stem});})) continue;
			FString Title = Pair.Value[0];
			for (const auto& Alias : Pair.Value) SearchText.PreferTitle(Title,Alias);
			SearchText.PreferTitle(Title,Stem);
			ByName.FindOrAdd(Title).Add(Pair.Key);
		}
		for (const auto& Item : ByName)
		{
			const TArray<FString>& Scripts = Item.Value;
			auto Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("name"), Item.Key);
			if (Scripts.Num() > 1)
			{
				TArray<FValue> Options;
				for (const auto& Path : Scripts)
				{
					auto Option = MakeShared<FJsonObject>();
					Option->SetStringField(TEXT("script"), Path);
					Options.Add(MakeShared<FJsonValueObject>(Option));
				}
				Row->SetArrayField(TEXT("choose"), MoveTemp(Options));
			}
			else if (bTemplate || bSelected)
			{
				const FString Stem = FPackageName::ObjectPathToObjectName(Scripts[0]);
				const FString Id = AvailableKey(Stem, {}, [&](const FString& NameKey)
				{ return Reserved.Contains(NameKey) || (Existing && Existing->HasField(NameKey)); });
				auto Body = MakeShared<FJsonObject>();
				Body->SetStringField(TEXT("script"), Scripts[0]);
				Body->SetObjectField(TEXT("inputs"), MakeShared<FJsonObject>());
				SetCandidateEntry(*Row, At ? *At : nullptr, Id, Body);
				Reserved.Add(Id);
			}
			Rows.Add(MakeShared<FJsonValueObject>(Row));
		}
		auto Result = MakeShared<FJsonObject>();
		const bool Suggest=Rows.IsEmpty() && !bSelected && !SearchText.IsEmpty();
		Result->SetArrayField(TEXT("items"), MoveTemp(Rows));
		if (Suggest)
		{
			FAssetNameSuggestions Suggestions(Text);
			for (const auto& Pair : NamesByScript)
				for (const auto& Alias : Pair.Value) Suggestions.Offer(Alias,Pair.Key);
			SuggestCandidateNames(*Result,Suggestions.Names());
		}
		return Result;
	};
	Out = Request.HasField(TEXT("_candidate_names")) ? ResolveCandidateNames(Request, Lookup) : Lookup(Request);
	return Out.IsValid();
}

bool CaptureStack(UObject& Object, FJsonObject& Document, TMap<FString, FStageView>& Index, FIssue& Issue)
{
	Contract::FDiagnostic Error;
	TArray<TPair<FString, FResolvedStage>> Named;
	if (!StageNames(Object, Named, Issue)) return false;
	TMap<UNiagaraNodeFunctionCall*, TSet<FString>> Inherited;
	if (auto* System = Cast<UNiagaraSystem>(&Object)) UeAgentNiagaraStackValidation::CollectInheritedInputs(*System, Inherited);
	const auto Stages = MakeShared<FJsonObject>();
	for (const auto& StagePair : Named)
	{
		const auto& Key = StagePair.Key;
		const auto& Stage = StagePair.Value;
		auto& View = Index.Add(Key);
		View.Stage = Stage;
		const auto Entry = MakeShared<FJsonObject>();
		const auto Modules = MakeShared<FJsonObject>();
		TArray<UNiagaraNodeFunctionCall*> Stack;
		if (!GetModules(*Stage.OutputNode, Stack, Error)) return Fail(Issue, Error);
		for (int32 Position = 0; Position < Stack.Num(); ++Position)
		{
			auto* Node = Stack[Position];
			const auto Module = MakeShared<FJsonObject>();
			FString Label = Node->GetFunctionName();
			Module->SetNumberField(TEXT("index"), Position);
			if (Node->IsA<UNiagaraNodeAssignment>())
			{
				const auto Targets = MakeShared<FJsonObject>();
				if (!BuildAssignmentTargets(*Node, Targets, Error)) return Fail(Issue, Error);
				Module->SetObjectField(TEXT("writes"), Targets);
				TArray<FString> Names;
				UaiJson::GetKeys(Targets->Values, Names);
				Names.Sort();
				Label = Names.IsEmpty() ? TEXT("Set Variables") : TEXT("Set ") + Names[0];
			}
			else Module->SetStringField(TEXT("script"), GetModuleScriptPath(*Node));
			int32 Suffix;
			FGuid Generated;
			if (Label.FindLastChar(TEXT('_'), Suffix) && FGuid::ParseExact(Label.Mid(Suffix + 1), EGuidFormats::Digits, Generated)) Label.LeftInline(Suffix);
			const FString Name = ReadableKey(*Modules, Label);
			View.Modules.Add(Name, Node);
			auto Inputs = MakeShared<FJsonObject>();
			TSet<UNiagaraNodeFunctionCall*> Active;
			if (!CaptureInputs(*Node, *Inputs, Active, Issue)) return false;
			if (const auto* Names = Inherited.Find(Node)) for (const auto& Field : *Names) Inputs->RemoveField(Field);
			Module->SetObjectField(TEXT("inputs"), Inputs);
			Modules->SetObjectField(Name, Module);
		}
		Entry->SetObjectField(TEXT("modules"), Modules);
		Stages->SetObjectField(Key, Entry);
	}
	Document.SetObjectField(TEXT("stages"), Stages);
	return true;
}

FObject StageModulePatch(FJsonObject& Stages, const FResolvedStage& Stage, const TArray<FString>& Key)
{
	auto StagePatch = ChildOrAdd(Stages, Key[1]);
	auto Selector = ChildOrAdd(*StagePatch, TEXT("target"));
	Selector->SetStringField(TEXT("usage"), ScriptUsageToString(Stage.Usage));
	if (!Stage.EmitterName.IsEmpty()) Selector->SetStringField(TEXT("emitter_name"), Stage.EmitterName);
	if (Stage.UsageId.IsValid()) Selector->SetStringField(TEXT("usage_id"), Stage.UsageId.ToString());
	return ChildOrAdd(*ChildOrAdd(*StagePatch, TEXT("modules")), Key[3]);
}

bool ProjectModuleDefinition(const FString& Name, const FValue& Value, FJsonObject& Patch)
{
	if (Name == TEXT("writes"))
	{
		Patch.SetStringField(TEXT("module_kind"), TEXT("assignment"));
		Patch.SetField(TEXT("assignment_targets"), Value);
	}
	else if (Name == TEXT("script")) Patch.SetField(TEXT("script_asset_path"), Value);
	else if (Name == TEXT("index")) Patch.SetField(TEXT("module_index"), Value);
	else return false;
	return true;
}

bool ProjectInputs(const FJsonObject& Fields, FJsonObject& Native, const FJsonObject* Schema, FIssue& Issue)
{
	for (const auto& Pair : Fields.Values)
	{
		const auto Choice = Child(Fields, UaiJson::Name(Pair.Key));
		if (!Choice || int32(Choice->HasField(TEXT("value"))) + int32(Choice->HasField(TEXT("from"))) +
			int32(Choice->HasField(TEXT("dynamic"))) + int32(Choice->HasField(TEXT("$inherit"))) != 1)
		{
			Issue.Code = TEXT("niagara_input_source_required");
			Issue.Message = TEXT("Choose one literal, parameter binding, dynamic input, or inherited source.");
			return false;
		}
		auto Value = MakeShared<FJsonObject>();
		if (Choice->HasField(TEXT("dynamic")))
		{
			Value->SetField(TEXT("script_asset_path"), Choice->TryGetField(TEXT("dynamic")));
			if (auto Children = Child(*Choice, TEXT("inputs")); Children && !ProjectInputs(*Children, *Value, nullptr, Issue)) return false;
			ChildOrAdd(Native, TEXT("dynamic_inputs"))->SetObjectField(Pair.Key, Value);
			continue;
		}
		if (Choice->HasField(TEXT("from")))
		{
			auto Source = MakeShared<FJsonObject>();
			Source->SetStringField(TEXT("source"), TEXT("linked_input"));
			Source->SetField(TEXT("linked_parameter"), Choice->TryGetField(TEXT("from")));
			Value->SetObjectField(TEXT("value"), Source);
		}
		else if (Choice->HasField(TEXT("value")))
		{
			if (auto Descriptor = Schema ? Child(*Schema, UaiJson::Name(Pair.Key)) : nullptr)
				if (auto Contract = Child(*Descriptor, TEXT("contract")); Contract && Contract->HasField(TEXT("kind")))
					Value->SetField(TEXT("kind"), Contract->TryGetField(TEXT("kind")));
			Value->SetField(TEXT("value"), Choice->TryGetField(TEXT("value")));
		}
		else
		{
			bool Inherit = false;
			if (!Choice->TryGetBoolField(TEXT("$inherit"), Inherit) || !Inherit)
			{ Issue.Code = TEXT("invalid_inherit"); Issue.Message = TEXT("Use true to restore the inherited input source."); return false; }
			Value->SetBoolField(TEXT("reset_to_source"), true);
		}
		ChildOrAdd(Native, TEXT("inputs"))->SetObjectField(Pair.Key, Value);
	}
	return true;
}

// A changed source replaces the previous literal/binding, exactly as in apply.
// Omission of a whole input, on the other hand, requests no change.
FObject SelectInputSource(const FObject& Input, const TSet<FString>& Sources)
{
	if (Sources.Num() != 1) return Input;
	auto Choice = MakeShared<FJsonObject>(*Input);
	for (const auto* Source : {TEXT("from"), TEXT("value"), TEXT("dynamic"), TEXT("$inherit")})
		if (!Sources.Contains(Source)) Choice->RemoveField(Source);
	return Choice;
}

// Only patch the selected module and only its authored differences. Reading
// a clean stack or another module must not duplicate or mutate the system.
bool ProjectQueryModule(const FJsonObject& Pending, const FObject& Current, UNiagaraNodeFunctionCall* Node,
	UObject& Object, FJsonObject& Patch, FIssue& Issue)
{
	for (const auto& Part : Pending.Values)
	{
		const auto Previous = Current ? Current->TryGetField(Part.Key) : nullptr;
		if (Previous && *Previous == *Part.Value) continue;
		const FString Name = UaiJson::Name(Part.Key);
		if (ProjectModuleDefinition(Name, Part.Value, Patch) || Name != TEXT("inputs")) continue;
		const auto Inputs = Child(Pending, Name);
		if (!Inputs)
		{
			Issue = {TEXT("niagara_inputs_invalid"), TEXT("Module inputs must be a named object.")};
			return false;
		}
		const auto Before = Current ? Child(*Current, Name) : nullptr;
		FJsonObject Changed;
		for (const auto& Field : Inputs->Values)
		{
			const FString Key = UaiJson::Name(Field.Key);
			const auto Old = Before ? Before->TryGetField(Key) : nullptr;
			if (Old && *Old == *Field.Value) continue;
			const auto Entry = Child(*Inputs, Key);
			const auto Original = Before ? Child(*Before, Key) : nullptr;
			if (!Original || !Entry)
			{
				Changed.SetField(Key, Field.Value);
				continue;
			}
			TSet<FString> Sources;
			for (const auto* Source : {TEXT("from"), TEXT("value"), TEXT("dynamic"), TEXT("$inherit")})
			{
				const auto Now = Entry->TryGetField(Source);
				const auto Was = Original->TryGetField(Source);
				if (Now && (!Was || *Was != *Now)) Sources.Add(Source);
			}
			Changed.SetObjectField(Key, SelectInputSource(Entry, Sources));
		}
		if (Changed.Values.IsEmpty()) continue;
		const FObject Schema = Node ? FObject(BuildModuleInputSchema(*Node, &Object)) : nullptr;
		if (!ProjectInputs(Changed, Patch, Schema.Get(), Issue)) return false;
	}
	if (Node && !Patch.Values.IsEmpty()) Patch.SetStringField(TEXT("module_guid"), Node->NodeGuid.ToString());
	return true;
}

class FNiagaraWrite final : public IPreparedWrite
{
public:
	FAssetApplyRequest Request;
	FWriteResult Commit() override
	{
		FAssetApplyResult Receipt;
		FWriteResult Result;
		Result.bSaved = ApplyAsset(Request, Receipt, FGuid::NewGuid().ToString()) && Receipt.CanReportComplete() && Receipt.Asset;
		if (Result.bSaved)
		{
			Result.State = TEXT("saved");
			Result.PackageIdentity = Receipt.Asset->GetOutermost()->GetPersistentGuid();
			Result.Readback = UeAgentCompileReadback::AfterBatch(Request.AssetPath);
			if (auto* Emitter = Cast<UNiagaraEmitter>(Receipt.Asset); Emitter && Request.Operation == UeAgentApplyInputContract::EOperation::Update)
				UeAgentNiagaraOps::RefreshLoadedEmitterInstances(*Emitter);
		}
		else
		{
			Result.State = Receipt.bRollbackSucceeded ? TEXT("restored") :
				Receipt.Diagnostic.MutationStarted.Get(false) ? TEXT("unknown") : TEXT("not_started");
			FailApply(Result.Issue, Receipt.Diagnostic);
			if (Result.Issue.Code.IsEmpty())
				Result.Issue = {TEXT("niagara_compile_incomplete"), TEXT("Niagara did not confirm compile and save for the requested targets.")};
		}
		return Result;
	}
};

class FNiagaraDraft final : public FNativeDocumentDraft
{
public:
	FNiagaraDraft(const TCHAR* Type, const TCHAR* Label, UClass* InClass, const TCHAR* InKind)
		: FNativeDocumentDraft(Type, Label, TEXT("effect.hjson"), InClass), Class(InClass), Kind(InKind) {}
	bool SharesCandidateMenu(const FString&, const TArray<FString>& Key) const override
	{
		return IsModuleList(Key);
	}
	bool CollectsRelations(const FJsonObject& Request, const TArray<FString>& Key) const override
	{
		FString Selector;
		Request.TryGetStringField(TEXT("_kind_filter"),Selector);
		return (Selector.Equals(TEXT("module"),ESearchCase::IgnoreCase) ||
			Selector.Equals(TEXT("renderer_binding"),ESearchCase::IgnoreCase)) &&
			IsEffectRelationQuery(Request,Key,Class==UNiagaraSystem::StaticClass());
	}
	TArray<FDocumentCollection> Collections() const override
	{
		const FString Source=ShardedEntry();
		TArray<FDocumentCollection> Result{
			FDocumentCollection::Properties(Source),
			{Source,{TEXT("stages")},TEXT("stage"),false,{}},
			FDocumentCollection::Sourced(Source,{TEXT("stages"),TEXT("*"),TEXT("modules")},TEXT("module"),TEXT("script"))
		};
		Result.Last().bAddable = true;
		if (Class==UNiagaraSystem::StaticClass())
		{
			Result.Add({Source,{TEXT("parameters")},TEXT("parameter"),false,TEXT("name")});
			Result.Add(FDocumentCollection::Sourced(Source,{TEXT("emitters")},TEXT("emitter"),TEXT("source")));
			Result.Add({Source,{TEXT("emitters"),TEXT("*"),TEXT("renderers")},TEXT("renderer"),true,TEXT("type")});
			Result.Add(FDocumentCollection::Properties(Source,{TEXT("emitters"),TEXT("*"),TEXT("renderers"),TEXT("*"),TEXT("properties")}));
			Result.Add({Source,{TEXT("emitters"),TEXT("*"),TEXT("renderers"),TEXT("*"),TEXT("bindings")},TEXT("renderer_binding"),false,{}});
		}
		else if (Class==UNiagaraEmitter::StaticClass())
		{
			Result.Add({Source,{TEXT("renderers")},TEXT("renderer"),true,TEXT("type")});
			Result.Add(FDocumentCollection::Properties(Source,{TEXT("renderers"),TEXT("*"),TEXT("properties")}));
			Result.Add({Source,{TEXT("renderers"),TEXT("*"),TEXT("bindings")},TEXT("renderer_binding"),false,{}});
		}
		return Result;
	}

	TSharedPtr<IDraftDeclaration> Declare(const FTarget& Target, FIssue& Issue) const override
	{
		const auto Decl = MakeShared<FDraftFactoryDeclaration>();
		Contract::FDiagnostic Error;
		auto* Outer = Decl->Scope.CreateScratchPackage(Error);
		if (Outer) Decl->Seed = CreateFactorySeed(Class, Outer, Kind, true, true, Error);
		if (!Decl->Seed || !Decl->Scope.AdoptObjectFromScratchPackage(Decl->Seed, Error))
		{
			Fail(Issue, Error);
			return nullptr;
		}
		return Decl;
	}

	bool Read(UObject& Object, const FTarget&, FObject& Document, FIssue& Issue) const override
{
	TMap<FString,FStageView> Index;
	return ReadEffect(Object,Document,Index,Issue) && CaptureRootProperties(Object,*Document,{},Issue);
}

bool ReadEffect(UObject& Object,FObject& Document,TMap<FString,FStageView>& Index,FIssue& Issue) const
	{
		Contract::FDiagnostic Error;
		if (!RegisterAuthoring(Error)) return Fail(Issue, Error);
		Document = MakeShared<FJsonObject>();
		if (auto* System = Cast<UNiagaraSystem>(&Object))
		{
			const auto Parameters = MakeShared<FJsonObject>();
			TArray<FNiagaraVariable> Variables;
			UeAgentNiagaraUserParameterAuthoring::Enumerate(*System, Variables);
			for (const auto& Variable : Variables)
			{
				auto State = UeAgentNiagaraUserParameterAuthoring::BuildState(*System, Variable, false);
				State->RemoveField(TEXT("kind"));
				if (auto Value = State->TryGetField(TEXT("value"))) State->SetField(TEXT("value"), PublicValue(Value));
				Parameters->SetObjectField(Variable.GetName().ToString(), State);
			}
			Document->SetObjectField(TEXT("parameters"), Parameters);
			const auto Emitters = MakeShared<FJsonObject>();
			for (const auto& Handle : System->GetEmitterHandles())
			{
				const auto Entry = MakeShared<FJsonObject>();
				Entry->SetBoolField(TEXT("enabled"), Handle.GetIsEnabled());
				const auto* Data = Handle.GetEmitterData();
				const auto Parent = Data ? Data->GetParent() : FVersionedNiagaraEmitter();
				if (Parent.Emitter) Entry->SetStringField(TEXT("source"), Parent.Emitter->GetPathName());
				if (!ReadDraftRenderers(Handle.GetInstance(),*Entry,Issue)) return false;
				Emitters->SetObjectField(Handle.GetName().ToString(), Entry);
			}
			Document->SetObjectField(TEXT("emitters"), Emitters);
		}
		else if (auto* Emitter=Cast<UNiagaraEmitter>(&Object))
		{
			if (!ReadDraftRenderers({Emitter,Emitter->GetExposedVersion().VersionGuid},*Document,Issue)) return false;
		}
	return CaptureStack(Object,*Document,Index,Issue);
	}

	bool Plan(UObject& Object, const FTarget& Target, const TSharedRef<FJsonObject>& Edited, const TArray<FDocumentEdit>& Edits,
		TUniquePtr<IPreparedWrite>& Out, FIssue& Issue) const override;
	bool Query(const FTarget&, const FJsonObject&, const TArray<FString>&, const FJsonObject*, FObject&, FIssue&) const override;
private:
	UClass* Class;
	FString Kind;
};

bool FNiagaraDraft::Plan(UObject& Object, const FTarget& Target, const TSharedRef<FJsonObject>& Edited,
	const TArray<FDocumentEdit>& Edits, TUniquePtr<IPreparedWrite>& Out, FIssue& Issue) const
{
	auto Prepared = MakeUnique<FNiagaraWrite>();
	auto& Request = Prepared->Request;
	Request.AssetPath = Target.Package;
	Request.AssetKind = Kind;
	Request.Operation = Target.Create ? UeAgentApplyInputContract::EOperation::Create : UeAgentApplyInputContract::EOperation::Update;
	Request.bCompactValues = true;
	if (!CollectRootPropertyEdits(Object, Edited, Edits, {}, Request.Properties, Issue)) return false;
	TMap<FString, FStageView> Index;
	const bool bStackChanged = Edits.ContainsByPredicate([](const FDocumentEdit& Edit) { return Edit.Key[0] == TEXT("stages"); });
	if (bStackChanged)
	{
		FJsonObject Before;
		if (!CaptureStack(Object, Before, Index, Issue)) return false;
	}
	for (const auto& Edit : Edits)
	{
		const auto& Key = Edit.Key;
		Issue.Key = Key;
		if (Key[0] == TEXT("properties")) continue;
		const auto Collection = Child(*Edited, Key[0]);
		const auto Item = Collection && Key.Num() >= 2 ? Child(*Collection, Key[1]) : nullptr;
		if (Key[0]==TEXT("renderers") || (Key.Num()>=3 && Key[0]==TEXT("emitters") && Key[2]==TEXT("renderers")))
		{
			if (!PlanRendererEdit(Object,Edit,Request,Issue)) return false;
			continue;
		}
		if (Key[0] == TEXT("parameters") && Key.Num() >= 2)
		{
			if (!Request.UserParameters) Request.UserParameters = MakeShared<FJsonObject>();
			if (Item && !Item->HasField(TEXT("$delete"))) Request.UserParameters->SetObjectField(Key[1], Item);
			else Request.UserParameters->SetField(Key[1], MakeShared<FJsonValueNull>());
			continue;
		}
		if (Key[0] == TEXT("emitters") && Key.Num() >= 2)
		{
			if (!Request.Emitters) Request.Emitters = MakeShared<FJsonObject>();
			auto Owner = ChildOrAdd(*Request.Emitters, Key[1]);
			auto Selector = ChildOrAdd(*Owner, TEXT("target"));
			Selector->SetStringField(TEXT("emitter_name"), Key[1]);
			if (!Item || Item->HasField(TEXT("$delete"))) Owner->SetBoolField(TEXT("remove"), true);
			else for (const auto& Field : Item->Values)
			{
				if (Key.Num() >= 3 && Key[2] != UaiJson::Name(Field.Key)) continue;
				if (Field.Key == TEXT("source")) Owner->SetField(TEXT("source_asset_path"), Field.Value);
				else if (Field.Key == TEXT("enabled")) Owner->SetField(Field.Key, Field.Value);
				else
				{
					Issue = {TEXT("niagara_emitter_field_unknown"), TEXT("Select the emitter source or enabled state."), Key};
					return false;
				}
			}
			continue;
		}
		auto* Stage = Key.Num() >= 4 && Key[0] == TEXT("stages") && Key[2] == TEXT("modules") ? Index.Find(Key[1]) : nullptr;
		if (!Stage)
		{
			Issue = {TEXT("niagara_stack_location_unknown"), TEXT("Select a native stage and a named module."), Key};
			return false;
		}
		if (!Request.Stages) Request.Stages = MakeShared<FJsonObject>();
		auto Patch = StageModulePatch(*Request.Stages, Stage->Stage, Key);
		auto* Node = Stage->Modules.FindRef(Key[3]);
		if (Node) Patch->SetStringField(TEXT("module_guid"), Node->NodeGuid.ToString());
		const auto DesiredModules = Item ? Child(*Item, TEXT("modules")) : nullptr;
		const auto Desired = DesiredModules ? Child(*DesiredModules, Key[3]) : nullptr;
		if (!Desired || Desired->HasField(TEXT("$delete")))
		{
			Patch->SetBoolField(TEXT("remove"), true);
			continue;
		}
		for (const auto& Field : Desired->Values)
		{
			if (Key.Num() >= 5 && Key[4] != UaiJson::Name(Field.Key)) continue;
			if (ProjectModuleDefinition(UaiJson::Name(Field.Key),Field.Value,*Patch)) continue;
			if (Field.Key == TEXT("inputs"))
			{
				const auto Inputs = Child(*Desired, TEXT("inputs"));
				if (!Inputs) { Issue = {TEXT("niagara_inputs_invalid"), TEXT("Module inputs must be a named object."), Key}; return false; }
				const FObject Schema = Node ? FObject(BuildModuleInputSchema(*Node, &Object)) : nullptr;
				if (Key.Num() < 6)
				{
					if (!ProjectInputs(*Inputs, *Patch, Schema.Get(), Issue)) return false;
				}
				else
				{
					FJsonObject Selected;
					const auto Input = Child(*Inputs, Key[5]);
					if (!Input) { Issue = {TEXT("niagara_input_source_required"), TEXT("Select an explicit value source."), Key}; return false; }
					TSet<FString> Sources;
					for (const auto& Changed : Edits)
					{
						if (Changed.Key.Num() < 7 || Changed.Key[1] != Key[1] || Changed.Key[3] != Key[3] ||
							Changed.Key[4] != TEXT("inputs") || Changed.Key[5] != Key[5] || !Changed.Desired) continue;
						const auto& Source = Changed.Key[6];
						if (Source == TEXT("from") || Source == TEXT("value") || Source == TEXT("dynamic") || Source == TEXT("$inherit"))
							Sources.Add(Source);
					}
					Selected.SetObjectField(Key[5], SelectInputSource(Input, Sources));
					if (!ProjectInputs(Selected, *Patch, Schema.Get(), Issue)) return false;
				}
			}
			else
			{
				Issue = {TEXT("niagara_module_field_unknown"), TEXT("Select a module script, assignment target, position, or stack input."), Key};
				return false;
			}
		}
	}
	Request.bPreflightOnly = true;
	FAssetApplyResult Checked;
	if (!ApplyAsset(Request, Checked, FGuid::NewGuid().ToString())) return FailApply(Issue, Checked.Diagnostic);
	Request.bPreflightOnly = false;
	Request.FinalReadback = [](auto&) { return true; };
	Out = MoveTemp(Prepared);
	return true;
}

bool FNiagaraDraft::Query(const FTarget& Target, const FJsonObject& Request, const TArray<FString>& Key,
	const FJsonObject* Draft, FObject& Out, FIssue& Issue) const
{
	FString Want=TEXT("existing");
	Request.TryGetStringField(TEXT("want"),Want);
	if (Want == TEXT("addable") && IsModuleList(Key))
	{
		TSharedPtr<IDraftDeclaration> Seed;
		auto* TargetObject = Native(Target, Seed, Issue);
		return TargetObject && FindModules(*TargetObject, Request, Key, Draft, Out, Issue);
	}
	const int32 RendererDepth=Class==UNiagaraSystem::StaticClass() ? 4 : 2;
	if (Want==TEXT("rules") && Key.Num()>=RendererDepth && (RendererDepth==2 || Key[0]==TEXT("emitters")) &&
		Key[RendererDepth-2]==TEXT("renderers") && (Key.Num()==RendererDepth ||
		Key[RendererDepth]==TEXT("bindings") || Key[RendererDepth]==TEXT("properties")))
	{
		TSharedPtr<IDraftDeclaration> Seed;
		auto* Owner=Native(Target,Seed,Issue);
		return Owner && DescribeRenderer(*Owner,Request,Key,RendererDepth,Draft,Out,Issue);
	}
	if (Want==TEXT("addable") && (Key==TArray<FString>{TEXT("renderers")} ||
		(Key.Num()==3 && Key[0]==TEXT("emitters") && Key[2]==TEXT("renderers"))))
	{
		const FJsonObject* Existing=Draft;
		for (const auto& Part:Key)
		{
			const FObject* Nested=nullptr;
			Existing=Existing && Existing->TryGetObjectField(Part,Nested) ? Nested->Get() : nullptr;
		}
		FindRendererTypes(Request,Out,Existing);
		return true;
	}
	if (IsEffectRelationQuery(Request,Key,Class==UNiagaraSystem::StaticClass()))
	{
		FObject Live;
		TMap<FString,FStageView> Index;
		TSharedPtr<IDraftDeclaration> Declaration;
		bool bRelations=false;
		Request.TryGetBoolField(TEXT("_include_relations"),bRelations);
		const bool bModuleSelection=Want==TEXT("relations") && !Key.IsEmpty() && Key[0]==TEXT("stages");
		if (!Draft || bRelations || bModuleSelection)
		{
			auto* Selected=Native(Target,Declaration,Issue);
			if (!Selected || !ReadEffect(*Selected,Live,Index,Issue)) return false;
		}
		const auto ReadModule=[&](const FString& StageName,const FString& Name,FJsonObject& Inputs)
		{
			const auto* Stage=Index.Find(StageName);
			auto* Node=Stage ? Stage->Modules.FindRef(Name) : nullptr;
			if (Node)
			{
				TSet<UNiagaraNodeFunctionCall*> Active;
				if (!CaptureInputs(*Node,Inputs,Active,Issue)) return static_cast<UNiagaraNodeFunctionCall*>(nullptr);
			}
			return Node;
		};
		QueryEffectRelations(Request,Key,Target.Package,Draft ? *Draft : *Live,ReadModule,Out);
		return Issue.Code.IsEmpty();
	}
	if (Key.Num() < 5 || Key[0] != TEXT("stages") || Key[2] != TEXT("modules") || Key[4] != TEXT("inputs") ||
		(Want != TEXT("rules") && Want != TEXT("addable")))
		return QueryWithRootProperties(Target, Request, Key, Draft, Out, Issue, {});
	TSharedPtr<IDraftDeclaration> Seed;
	auto* Object = Native(Target, Seed, Issue);
	FJsonObject Document;
	TMap<FString, FStageView> Index;
	if (!Object || !CaptureStack(*Object, Document, Index, Issue)) return false;
	auto* Stage = Index.Find(Key[1]);
	auto* Node = Stage ? Stage->Modules.FindRef(Key[3]) : nullptr;
	FString Observation;
	Request.TryGetStringField(TEXT("source"), Observation);
	TUniquePtr<UeAgentAuthoringNativeDefaults::FScratchScope> PreviewScope;
	const auto Pending = Stage && Draft && Observation != TEXT("ue") ? DraftMember(Draft, Key, 4) : nullptr;
	if (Pending && !Pending->HasField(TEXT("$delete")) &&
		(Node || Pending->HasField(TEXT("script")) || Pending->HasField(TEXT("writes"))))
	{
		auto Stages = MakeShared<FJsonObject>();
		auto Patch = StageModulePatch(*Stages, Stage->Stage, Key);
		if (!ProjectQueryModule(*Pending, DraftMember(&Document, Key, 4), Node, *Object, *Patch, Issue)) return false;
		if (!Patch->Values.IsEmpty())
		{
			Contract::FDiagnostic Error;
			PreviewScope = MakeUnique<UeAgentAuthoringNativeDefaults::FScratchScope>();
			auto* Package = PreviewScope->CreateScratchPackage(Error);
			UObject* Preview = nullptr;
			if (!Package || !PreviewModulePatch(*Object, *Package, Target.Package, Stages, Preview, Node, Error)
				|| !PreviewScope->AdoptObjectFromScratchPackage(Preview, Error))
			{
				if (Error.IsValid()) return FailApply(Issue, Error);
				Issue = {TEXT("niagara_module_preview_unavailable"), TEXT("The selected draft module did not produce a preview node."), Key};
				return false;
			}
			Object = Preview;
		}
	}
	if (!Node) { Issue = {TEXT("niagara_module_not_found"), TEXT("This native module is unavailable."), Key}; return false; }
	int32 InputsIndex = 4;
	while (Key.IsValidIndex(InputsIndex + 2) && Key[InputsIndex + 2] == TEXT("inputs"))
	{
		FString ResolvedName;
		Contract::FDiagnostic Error;
		Node = FindDynamicInputForModuleInput(*Node, Key[InputsIndex + 1], ResolvedName, Error);
		if (!Node) { Issue = {TEXT("niagara_dynamic_input_not_found"), TEXT("This input has no applied dynamic script."), Key}; return false; }
		InputsIndex += 2;
	}
	const bool bFieldSelected = Key.IsValidIndex(InputsIndex + 1);
	const bool bDynamicChoices = bFieldSelected && Want == TEXT("addable");
	auto Schema = BuildModuleInputSchema(*Node, Object);
	FString Text;
	Request.TryGetStringField(TEXT("text"), Text);
	const UE::UAI::FAssetSearchText SearchText(Text);
	TMap<FString, UeAgentNiagaraStackValidation::FInputState> States;
	UeAgentNiagaraStackValidation::FInputChoices Available;
	const bool bReadValues = !bDynamicChoices && (bFieldSelected || !Text.IsEmpty() || Observation == TEXT("ue"));
	UeAgentNiagaraStackValidation::InspectModuleInputs(*Node, States,
		bFieldSelected ? Key[InputsIndex + 1] : Text, bFieldSelected ? &Available : nullptr, bReadValues);
	FJsonObject Effective;
	if (bReadValues)
	{
		TSet<UNiagaraNodeFunctionCall*> Visiting;
		if (!CaptureInputs(*Node, Effective, Visiting, Issue)) return false;
	}
	TArray<FValue> Rows;
	for (const auto& Field : Schema->Values)
	{
		const FString& FieldName = UaiJson::Name(Field.Key);
		if ((bFieldSelected && Key[InputsIndex + 1] != FieldName) || (!bFieldSelected && !SearchText.Matches(FieldName))) continue;
		auto Row = MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("name"), FieldName);
		auto Descriptor = Field.Value->AsObject();
		Row->SetField(TEXT("type"), Descriptor->TryGetField(TEXT("type")));
		auto Contract = Child(*Descriptor, TEXT("contract"));
		auto Default = Contract ? Child(*Contract, TEXT("default")) : nullptr;
		if (Contract && Contract->HasField(TEXT("default_source"))) Row->SetField(TEXT("default_source"), Contract->TryGetField(TEXT("default_source")));
		if (Node->FunctionScript)
		{
			if (Node->FunctionScript->IsAsset()) Row->SetStringField(TEXT("script"), GetModuleScriptPath(*Node));
			if (const auto* Data = Node->FunctionScript->GetScriptData(Node->SelectedScriptVersion))
				Row->SetStringField(TEXT("version"), FString::Printf(TEXT("%d.%d"), Data->Version.MajorVersion, Data->Version.MinorVersion));
		}
		if (Contract)
			for (const auto* Name : {TEXT("display_unit"), TEXT("candidates"), TEXT("description"), TEXT("edit_if"), TEXT("visible_if"), TEXT("static_switch")})
				if (const auto V = Contract->TryGetField(Name)) Row->SetField(Name, V);
		const auto* State = States.Find(FieldName);
		if (!State && !FieldName.Contains(TEXT("."))) State = States.Find(TEXT("Module.") + FieldName);
		UeAgentNiagaraStackValidation::FInputState Inline;
		if (!State && Contract && Contract->HasField(TEXT("static_switch")) &&
			InspectInlineSwitch(*Node, FieldName, false, Inline.bParent, Inline.bDiffers, Inline.bLocal))
		{
			Inline.bStatic = true;
			State = &Inline;
		}
		bool Hidden = false;
		if (Contract) Contract->TryGetBoolField(TEXT("hidden"), Hidden);
		const bool Visible = !Hidden && (!State || State->bVisible);
		const bool Editable = Visible && (!State || State->bEditable);
		if (!Visible) Row->SetBoolField(TEXT("visible"), false);
		if (!Editable) Row->SetBoolField(TEXT("editable"), false);
		if (State)
		{
			if (State->bStatic) Row->SetBoolField(TEXT("static_switch"), true);
			auto AddCondition = [&](const TCHAR* FieldKey, const FString& Name) {
				if (Name.IsEmpty() || Row->HasField(FieldKey)) return;
				auto Condition = MakeShared<FJsonObject>();
				Condition->SetStringField(TEXT("input"), Name);
				Row->SetObjectField(FieldKey, Condition);
			};
			AddCondition(TEXT("edit_if"), State->EditSwitch);
			AddCondition(TEXT("visible_if"), State->VisibleSwitch);
		}
		if (bReadValues || bDynamicChoices)
		{
			const bool Parent = State && State->bParent;
			const bool Differs = State && State->bDiffers;
			const bool Local = State && State->bLocal;
			const bool Resolved = State != nullptr;
			if (bDynamicChoices)
			{
				for (auto* Script : Available.DynamicInputs)
				{
					if (!Script || !SearchText.MatchesAny({Script->GetName(),FName::NameToDisplayString(Script->GetName(),false)})) continue;
					auto Candidate = MakeShared<FJsonObject>();
					Candidate->SetStringField(TEXT("name"), FName::NameToDisplayString(Script->GetName(), false));
					bool bTemplate = false;
					Request.TryGetBoolField(TEXT("template"), bTemplate);
					if (bTemplate)
					{
						const auto Expression = MakeShared<FJsonObject>();
						Expression->SetStringField(TEXT("dynamic"), Script->GetPathName());
						const auto Values = GetDynamicInputDefaults(*Script);
						for (auto& Value : Values->Values)
						{
							auto Entry = Value.Value->AsObject();
							if (auto Literal = Entry->TryGetField(TEXT("value"))) Entry->SetField(TEXT("value"), PublicValue(Literal));
						}
						Expression->SetObjectField(TEXT("inputs"), Values);
						const auto Entry = MakeShared<FJsonObject>();
						Entry->SetObjectField(Field.Key, Expression);
						Candidate->SetObjectField(TEXT("entry"), Entry);
						if (const auto At = Child(Request, TEXT("at")))
						{
							auto Into = MakeShared<FJsonObject>(*At);
							TArray<FValue> Parts;
							for (int32 IndexKey = 0; IndexKey <= InputsIndex; ++IndexKey) Parts.Add(MakeShared<FJsonValueString>(Key[IndexKey]));
							Into->SetArrayField(TEXT("key"), Parts);
							Candidate->SetObjectField(TEXT("into"), Into);
						}
					}
					Rows.Add(MakeShared<FJsonValueObject>(Candidate));
				}
				continue;
			}
			if (Resolved && bFieldSelected && !Available.Parameters.IsEmpty())
			{
				TArray<FValue> Choices;
				for (const auto& Parameter : Available.Parameters)
				{
					auto Choice = MakeShared<FJsonObject>();
					Choice->SetStringField(TEXT("from"), Parameter);
					Choices.Add(MakeShared<FJsonValueObject>(Choice));
				}
				Row->SetArrayField(TEXT("choices"), Choices);
			}
			Row->SetStringField(TEXT("source"), Resolved ? (Parent ? (Differs ? TEXT("instance") : TEXT("parent")) :
				(Local ? TEXT("local") : TEXT("script"))) : TEXT("unverified"));
			if (Draft && bFieldSelected)
			{
				const FJsonObject* Authored=Draft;
				for (int32 I=0; Authored && I<=InputsIndex+1; ++I) Authored=Child(*Authored,Key[I]).Get();
				if (Authored) Row->SetObjectField(TEXT("requested"),MakeShared<FJsonObject>(*Authored));
			}
			if (Resolved)
			{
				auto Inherit = MakeShared<FJsonObject>();
				Inherit->SetBoolField(TEXT("$inherit"), true);
				Row->SetObjectField(TEXT("restore"), Inherit);
				const TCHAR* ValueField = Editable ? TEXT("effective") : TEXT("stored");
				if (State->Observed && State->Observed->HasField(TEXT("from")))
					Row->SetObjectField(ValueField, State->Observed);
				else if (State->Observed) Row->SetObjectField(ValueField, PublicInput(*State->Observed));
				else if (const auto Chosen = Effective.TryGetField(Field.Key)) Row->SetField(ValueField, Chosen);
				else if (Default) Row->SetObjectField(ValueField, PublicInput(*Default));
				const auto* Emitter = Stage->Stage.Emitter ? Stage->Stage.Emitter->GetEmitterData(Stage->Stage.EmitterVersion) : nullptr;
				const auto Base = Emitter ? Emitter->GetParent() : FVersionedNiagaraEmitter();
				if (Parent && Base.Emitter) Row->SetStringField(TEXT("parent"), Base.Emitter->GetPathName());
			}
		}
		if (!State && bReadValues)
		{
			if (const auto Chosen = Effective.TryGetField(Field.Key)) Row->SetField(TEXT("stored"), Chosen);
		}
		if (Default)
		{
			const auto Entry = MakeShared<FJsonObject>();
			Entry->SetObjectField(Field.Key, PublicInput(*Default));
			Row->SetObjectField(TEXT("entry"), Entry);
			if (auto At = Request.TryGetField(TEXT("at"))) Row->SetField(TEXT("into"), At);
		}
		Rows.Add(MakeShared<FJsonValueObject>(Row));
	}
	Out = MakeShared<FJsonObject>();
	Out->SetArrayField(TEXT("items"), Rows);
	if (PreviewScope) Out->SetBoolField(TEXT("preview"), true);
	return true;
}
}
void RegisterNiagaraDrafts()
{
	RegisterProvider(MakeShared<FNiagaraDraft>(TEXT("niagara_system"), TEXT("Niagara System"), UNiagaraSystem::StaticClass(), TEXT("system")));
	RegisterProvider(MakeShared<FNiagaraDraft>(TEXT("niagara_emitter"), TEXT("Niagara Emitter"), UNiagaraEmitter::StaticClass(), TEXT("emitter")));
	RegisterProvider(MakeShared<FNiagaraDraft>(TEXT("niagara_script"), TEXT("Niagara Script"), UNiagaraScript::StaticClass(), TEXT("script")));
}
}
