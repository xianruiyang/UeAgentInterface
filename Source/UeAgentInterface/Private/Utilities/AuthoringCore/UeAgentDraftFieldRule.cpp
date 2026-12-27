#include "Utilities/AuthoringCore/UeAgentDraftFieldRule.h"
#include "Composition/HjsonImport/UeAgentReflectedObjectRecord.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"

#include "Utilities/AuthoringCore/UeAgentAuthoringReflectionDescriptors.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringTypeDescriptors.h"
#include "UObject/UnrealType.h"
#include "UeAgentJsonFields.h"
#include "Internationalization/Regex.h"
#include "Misc/EngineVersionComparison.h"
#include "Components/LightComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "AI/Navigation/NavAreaBase.h"
#include "AI/Navigation/NavCollisionBase.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "PropertyCustomizationHelpers.h"
#include "UObject/UObjectHash.h"
#if !UE_VERSION_OLDER_THAN(5, 9, 0)
#include "EditConditionEvaluator.h"
#include "HAL/IConsoleManager.h"
#include "Materials/Material.h"
#include "Materials/MaterialFunctionInterface.h"
#include "MaterialShared.h"
#include "RHI.h"

ENGINE_API extern bool bEnableRestrictiveMaterialMode;
#endif

namespace UE::UAI::AssetEdit
{
namespace
{
	using FObject = TSharedPtr<FJsonObject>;
	using FValue = TSharedPtr<FJsonValue>;


	void DescribeClasses(const FProperty& Property, FJsonObject& Rule)
	{
		UClass* Base = nullptr;
		if (const auto* C=CastField<FClassProperty>(&Property)) Base=C->MetaClass;
		if (const auto* C=CastField<FSoftClassProperty>(&Property)) Base=C->MetaClass;
		if (!Base) return;
		const auto* Owner=Property.GetOwnerProperty();
		Rule.SetBoolField(TEXT("allow_none"), !Property.HasAnyPropertyFlags(CPF_NoClear));
		if (Owner->HasMetaData(TEXT("GetAllowedClasses")) || Owner->HasMetaData(TEXT("GetDisallowedClasses")))
		{
			Rule.SetStringField(TEXT("class_scope"),TEXT("requires_owner_filter"));
			return;
		}
		// Broad unrestricted picks belong to native class discovery. Do not
		// enumerate all UObjects or load all Blueprint assets for a field rule.
		if (Base==UObject::StaticClass()) return;
		const auto* Interface=Owner->GetClassMetaData(TEXT("MustImplement"));
		const auto* Abstract=Owner->FindMetaData(TEXT("AllowAbstract"));
		const bool bAbstract=Abstract && (Abstract->IsEmpty() || Abstract->ToBool());
		const auto Classes = [Owner](const TCHAR* Meta)
		{
			return Owner->HasMetaData(Meta) ?
				PropertyCustomizationHelpers::GetClassesFromMetadataString(Owner->GetMetaData(Meta)) : TArray<const UClass*>();
		};
		const auto Allowed=Classes(TEXT("AllowedClasses"));
		const auto Excluded=Classes(TEXT("DisallowedClasses"));
		if (Owner->HasMetaData(TEXT("AllowedClasses")) && Allowed.IsEmpty())
		{
			Rule.SetStringField(TEXT("class_scope"),TEXT("unresolved_allowed_classes"));
			return;
		}
		TArray<UClass*> Derived;
		GetDerivedClasses(Base,Derived,true);
		Derived.AddUnique(Base);
		TArray<FString> Paths;
		for (const UClass* C:Derived)
		{
			if (!IsValid(C) || C->HasAnyClassFlags(CLASS_Hidden|CLASS_HideDropDown|CLASS_Deprecated|CLASS_NewerVersionExists)
				|| (!bAbstract && C->HasAnyClassFlags(CLASS_Abstract))
				|| (C->HasAnyFlags(RF_Transient) && C->ClassGeneratedBy)
				|| (Interface && Interface->HasAnyClassFlags(CLASS_Interface) && !C->ImplementsInterface(Interface))
				|| (Owner->HasMetaData(TEXT("OnlyPlaceable")) && C->HasAnyClassFlags(CLASS_NotPlaceable))
				|| (Owner->HasMetaData(TEXT("BlueprintBaseOnly")) && !FKismetEditorUtilities::CanCreateBlueprintOfClass(C))) continue;
			auto Matches=[C](const UClass* Filter){ return Filter && C->IsChildOf(Filter); };
			if (Excluded.ContainsByPredicate(Matches) || (!Allowed.IsEmpty() && !Allowed.ContainsByPredicate(Matches))) continue;
			Paths.Add(C->GetPathName());
		}
		Paths.Sort();
		Rule.SetStringField(TEXT("class_scope"),Paths.Num()>32 ? TEXT("loaded_partial") : TEXT("loaded"));
		TArray<FValue> Choices;
		for (int32 I=0; I<FMath::Min(Paths.Num(),32); ++I) Choices.Add(MakeShared<FJsonValueString>(Paths[I]));
		Rule.SetArrayField(TEXT("choices"),MoveTemp(Choices));
	}

	void DescribeType(const FProperty& Property, FJsonObject& Rule, bool bInner = false)
	{
		const auto Declaration = UeAgentAuthoringReflection::CaptureFieldDeclaration(&Property);
		const auto Type = Declaration->GetObjectField(TEXT("type"));
		// Reflected bitfields can use uint8 storage while the JSON codec reads and writes booleans.
		if (CastField<FBoolProperty>(&Property)) Rule.SetStringField(bInner ? TEXT("kind") : TEXT("type"), TEXT("bool"));
		else if (bInner) Rule.SetStringField(TEXT("kind"), Property.GetCPPType());
		for (const TCHAR* Field : {TEXT("struct_path"), TEXT("enum_path"), TEXT("allowed_class"),
			TEXT("fixed_length"), TEXT("hash_source"), TEXT("element_type"), TEXT("key_type"),
			TEXT("mapped_type"), TEXT("inner_type")})
			if (auto Value = Type->TryGetField(Field)) Rule.SetField(Field, Value);
		for (const TCHAR* Field : {TEXT("MustImplement"), TEXT("AllowedClasses"), TEXT("DisallowedClasses"),
			TEXT("AllowAbstract"), TEXT("ExactClass"), TEXT("BlueprintBaseOnly")})
			if (Property.HasMetaData(Field)) Rule.SetStringField(Field, Property.GetMetaData(Field));
		if (const UEnum* Enum = UeAgentAuthoringTypeDescriptors::GetPropertyEnum(&Property))
		{
			TArray<FValue> Choices;
			for (const auto& Name : UeAgentAuthoringTypeDescriptors::ReadEnumCandidateNames(Enum, &Property))
				Choices.Add(MakeShared<FJsonValueString>(Name));
			Rule.SetArrayField(TEXT("choices"), MoveTemp(Choices));
		}
		const auto Inner = [&](const TCHAR* Field, const FProperty* Child)
		{
			auto Value = MakeShared<FJsonObject>();
			DescribeType(*Child, *Value, true);
			Rule.SetObjectField(Field, Value);
		};
		if (const auto* Array = CastField<FArrayProperty>(&Property)) Inner(TEXT("element_type"), Array->Inner);
		else if (const auto* Set = CastField<FSetProperty>(&Property)) Inner(TEXT("element_type"), Set->ElementProp);
		else if (const auto* Map = CastField<FMapProperty>(&Property))
		{
			Inner(TEXT("key_type"), Map->KeyProp);
			Inner(TEXT("mapped_type"), Map->ValueProp);
		}

		DescribeClasses(Property, Rule);
		const FObject* Constraints;
		if (!Declaration->TryGetObjectField(TEXT("constraints"), Constraints)) return;
		auto Read = [&](const TCHAR* K){ return (*Constraints)->TryGetField(K); };
		if (auto Forced = Read(TEXT("force_units"))) Rule.SetField(TEXT("unit"), Forced);
		else if (auto Unit = Read(TEXT("units"))) Rule.SetField(TEXT("unit"), Unit);
		auto Range = [&](const TCHAR* Field, const TCHAR* Min, const TCHAR* Max)
		{
			auto R = MakeShared<FJsonObject>();
			if (auto V = Read(Min)) R->SetField(TEXT("min"), V);
			if (auto V = Read(Max)) R->SetField(TEXT("max"), V);
			if (!R->Values.IsEmpty()) Rule.SetObjectField(Field, R);
		};
		Range(TEXT("range"), TEXT("clamp_min"), TEXT("clamp_max"));
		Range(TEXT("ui_range"), TEXT("ui_min"), TEXT("ui_max"));
	}

	const FJsonObject* Sibling(const FJsonObject* Groups, const FString& Name, FString& Group)
	{
		if (Groups)
		{
			for (const auto& Field : Groups->Values)
			{
				const FObject* Row = nullptr;
				if (Field.Value->Type == EJson::Object && Field.Value->AsObject()->TryGetObjectField(Name, Row))
				{
					Group = UaiJson::Name(Field.Key);
					return Row->Get();
				}
			}
		}
		return nullptr;
	}

	FObject DependencyAt(const FFieldRuleContext& C, const FString& Group, const FString& Name)
	{
		auto Address = MakeShared<FJsonObject>();
		const FObject* At = nullptr;
		if (C.Request && C.Request->TryGetObjectField(TEXT("at"), At))
			for (auto K : {TEXT("root"), TEXT("file")})
				if (auto V = (*At)->TryGetField(K)) Address->SetField(K,V);
		TArray<FValue> Key;
		if (C.Key)
		{
			const int32 End = C.StructMembers ? C.Key->Num()-2 :
				(C.CollectionDepth != INDEX_NONE ? C.CollectionDepth : C.Key->FindLast(TEXT("properties")));
			for (int32 I = 0; I <= End; ++I) Key.Add(MakeShared<FJsonValueString>((*C.Key)[I]));
		}
		if (!C.StructMembers) Key.Add(MakeShared<FJsonValueString>(Group));
		Key.Add(MakeShared<FJsonValueString>(Name));
		Address->SetArrayField(TEXT("key"), MoveTemp(Key));
		return Address;
	}

#if !UE_VERSION_OLDER_THAN(5, 9, 0)
	// Only copy primitive dependencies into empty, aligned field storage. Never
	// memcpy a UObject or change the live instance during a draft query.
	bool ProjectScalar(const FProperty& Field, const FValue& Value, void* Storage)
	{
		if (!Value || Field.ArrayDim != 1) return false;
		void* Dest = Field.ContainerPtrToValuePtr<void>(Storage);
		if (const auto* Bool = CastField<FBoolProperty>(&Field))
		{
			if (Value->Type != EJson::Boolean) return false;
			Bool->SetPropertyValue(Dest, Value->AsBool());
			return true;
		}
		const auto* Number = CastField<FNumericProperty>(&Field);
		if (const auto* E = CastField<FEnumProperty>(&Field)) Number = E->GetUnderlyingProperty();
		if (!Number) return false;
		if (const auto* Enum = UeAgentAuthoringTypeDescriptors::GetPropertyEnum(&Field))
		{
			FString Text;
			if (!Value->TryGetString(Text)) return false;
			const int32 Index = Enum->GetIndexByNameString(Text);
			if (Index == INDEX_NONE) return false;
			Number->SetIntPropertyValue(Dest, Enum->GetValueByIndex(Index));
			return true;
		}
		double V;
		if (!Value->TryGetNumber(V) || !FMath::IsFinite(V)) return false;
		if (Number->IsInteger())
		{
			if (FMath::Abs(V) > 9007199254740991.0 || V != double(int64(V)) || !Number->CanHoldValue(int64(V))) return false;
			Number->SetIntPropertyValue(Dest, int64(V));
		}
		else if (Number->IsFloatingPoint()) Number->SetFloatingPointPropertyValue(Dest, V);
		else return false;
		return true;
	}

	void EvaluateCondition(const FProperty& Property, const FFieldRuleContext& C, FJsonObject& Rule)
	{
		const FString Expression = Property.GetMetaData(TEXT("EditCondition")).TrimStartAndEnd();
		if (Expression.IsEmpty()) return;
		Rule.SetStringField(TEXT("condition"), Expression);
		const UStruct* Scope = C.Scope ? C.Scope : Property.GetOwnerStruct();
		auto Unknown = [&](const FString& Why) { Rule.SetStringField(TEXT("pending"), Why); };
		if (!Scope || !Scope->IsChildOf(Property.GetOwnerStruct()))
			return Unknown(TEXT("Owner context required for the edit condition."));

		// The public evaluator fails open on parse errors and unsupported
		// functions. Recognize its direct, typed operands before trusting it.
		// Use UE for precedence, comparisons, bitfields and actual evaluation.
		static const FRegexPattern Terms(TEXT(R"rx(\s*(?:(&&|\|\|)|([()])|(!?)\s*([A-Za-z_][A-Za-z_0-9]*)(?:\s*(==|!=|>=|<=|>|<)\s*(-?[0-9]+(?:\.[0-9]+)?|[A-Za-z_][A-Za-z_0-9]*(?:::[A-Za-z_][A-Za-z_0-9]*)?))?))rx"));
		FRegexMatcher Match(Terms, Expression);
		TArray<uint8> Storage;
		Storage.SetNumZeroed(Scope->GetStructureSize());
		TArray<FValue> Dependencies;
		TSet<FName> Visited;
		bool bTerm = true;
		int32 Next = 0, Depth = 0;
		while (Match.FindNext())
		{
			if (Match.GetMatchBeginning() != Next) break;
			Next = Match.GetMatchEnding();
			if (!Match.GetCaptureGroup(1).IsEmpty())
			{
				if (bTerm) return Unknown(Expression);
				bTerm = true;
				continue;
			}
			const FString Brace = Match.GetCaptureGroup(2);
			if (!Brace.IsEmpty())
			{
				const bool bOpen = Brace == TEXT("(");
				Depth += bOpen ? 1 : -1;
				if (bOpen != bTerm || Depth < 0) return Unknown(Expression);
				continue;
			}
			if (!bTerm) return Unknown(Expression);
			bTerm = false;
			const FString Name = Match.GetCaptureGroup(4);
			const auto* Field = FindFProperty<FProperty>(Scope, *Name);
			if (!Field || Field->ArrayDim != 1 || !Field->IsInContainer(Scope->GetStructureSize()))
				return Unknown(TEXT("Native context required for ") + Name);
			const FString Op = Match.GetCaptureGroup(5), Literal = Match.GetCaptureGroup(6);
			const bool bEquality = Op == TEXT("==") || Op == TEXT("!=");
			if (const auto* E = UeAgentAuthoringTypeDescriptors::GetPropertyEnum(Field))
			{
				if (!bEquality || !Literal.StartsWith(E->GetName()+TEXT("::")) || E->GetIndexByNameString(Literal)==INDEX_NONE)
					return Unknown(Expression);
			}
			else if (CastField<FBoolProperty>(Field))
			{
				if (!Op.IsEmpty() && (!bEquality || !(Literal==TEXT("true") || Literal==TEXT("false")))) return Unknown(Expression);
			}
			else if (!CastField<FNumericProperty>(Field) || !Literal.IsNumeric() || !Match.GetCaptureGroup(3).IsEmpty())
				return Unknown(TEXT("Native context required for ") + Name);

			if (Visited.Contains(Field->GetFName())) continue;
			Visited.Add(Field->GetFName());
			FString Group;
			auto D = MakeShared<FJsonObject>();
			const auto* Row = Sibling(C.Groups, Field->GetName(), Group);
			if (C.StructMembers || Row)
			{
				auto V = C.StructMembers ? C.StructMembers->TryGetField(Field->GetName()) : Row->TryGetField(TEXT("value"));
				if (!V) return Unknown(TEXT("Missing condition field ") + Name);
				if (!ProjectScalar(*Field, V, Storage.GetData())) return Unknown(TEXT("Check the value of ") + Name);
				D->SetObjectField(TEXT("at"), DependencyAt(C, Group, Field->GetName()));
				D->SetField(TEXT("value"), V);
			}
			else if (C.Instance && C.Instance->IsA(Field->GetOwnerClass()))
			{
				// All supported scalar kinds are trivial. Bitfield copies retain neighboring bits.
				Field->CopySingleValue(Field->ContainerPtrToValuePtr<void>(Storage.GetData()), Field->ContainerPtrToValuePtr<void>(C.Instance));
				D->SetStringField(TEXT("field"), Name);
				D->SetStringField(TEXT("source"), TEXT("ue"));
			}
			else return Unknown(TEXT("Missing condition field ") + Name);
			Dependencies.Add(MakeShared<FJsonValueObject>(D));
		}
		if (bTerm || Next != Expression.Len() || Depth != 0) return Unknown(Expression);
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		const bool bEnabled = EditConditionEvaluator::IsPropertyEditable(&Property, Scope, Storage.GetData());
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
		Rule.SetBoolField(TEXT("enabled"),bEnabled);
		if (Property.HasMetaData(TEXT("EditConditionHides"))) Rule.SetBoolField(TEXT("visible"), bEnabled);
		Rule.SetArrayField(TEXT("depends_on"), MoveTemp(Dependencies));
		Rule.SetStringField(TEXT("source"), C.bDraft ? TEXT("draft") : TEXT("ue"));
	}
#endif
}

// A selected field may be a struct or array. Follow the exact public
// representation and the declaration together. Never turn a JSON key
// alone into a claim about the native property or load another object.
FObject NestedValueRule(const FProperty& Root, FValue Value, bool bEditable,
	const FFieldRuleContext& Context)
{
	if (Context.StructMembers || !Context.Key || !Value) return nullptr;
	const auto& Key = *Context.Key;
	const int32 GroupRoot = Context.CollectionDepth != INDEX_NONE
		? Context.CollectionDepth : Key.FindLast(TEXT("properties"));
	int32 I = GroupRoot + 3;
	if (!Key.IsValidIndex(I + 1) || Key[I] != TEXT("value") || Key[I-1] != Root.GetName()) return nullptr;
	++I;
	const FProperty* Field = &Root;
	const UStruct* Scope = Context.Scope;
	const FJsonObject* Siblings = nullptr;
	while (I < Key.Num() && Field && Value)
	{
		if (const auto* Array = CastField<FArrayProperty>(Field))
		{
			int32 Index = INDEX_NONE;
			if (Value->Type != EJson::Array || !LexTryParseString(Index, *Key[I])
				|| FString::FromInt(Index) != Key[I] || !Value->AsArray().IsValidIndex(Index)) return nullptr;
			++I;
			Field = Array->Inner;
			Value = Value->AsArray()[Index];
			Siblings = nullptr;
			continue;
		}
		const auto* Struct = CastField<FStructProperty>(Field);
		if (!Struct || !Struct->Struct || Value->Type != EJson::Object) return nullptr;
		const auto* Fields = Value->AsObject().Get();
		const FObject* Wrapped = nullptr;
		if (Key[I] == TEXT("fields") && Fields->TryGetObjectField(TEXT("fields"), Wrapped))
		{
			if (!Key.IsValidIndex(++I)) return nullptr;
			Fields = Wrapped->Get();
		}
		Scope = Struct->Struct;
		Siblings = Fields;
		Field = FindFProperty<FProperty>(Scope, *Key[I]);
		Value = Fields->TryGetField(Key[I++]);
		if (!Field || !Value) return nullptr;
		bEditable &= UeAgentAuthoringReflection::IsEditableDeclaration(Field, Scope);
	}
	if (!Field || !Value || I != Key.Num()) return nullptr;
	FJsonObject Leaf;
	Leaf.SetField(TEXT("value"), Value);
	return ReflectedFieldRule(*Field, Leaf, bEditable,
		{Scope, nullptr, nullptr, Context.Request, Siblings ? Context.Key : nullptr, Context.bDraft, INDEX_NONE, Siblings});
}

TSharedPtr<FJsonObject> DraftMember(const FJsonObject* Document, const TArray<FString>& Key, int32 Depth)
{
	if (Depth <= 0 || Key.Num() < Depth) return nullptr;
	const TSharedPtr<FJsonObject>* Member = nullptr;
	for (int32 Index = 0; Index < Depth; ++Index)
	{
		if (!Document || !Document->TryGetObjectField(Key[Index], Member)) return nullptr;
		Document = Member->Get();
	}
	return *Member;
}

bool DescribeMemberProperties(const UObject& Owner, const UeAgentDetailsAuthoringService::FCapturePolicy& Policy,
	const FJsonObject& Request, const TArray<FString>& Key, int32 Depth, TSharedPtr<FJsonObject>& Out, FIssue& Issue, const FJsonObject* Draft, const TCHAR* Collection)
{
	using FJson = TSharedPtr<FJsonObject>;
	FJson Fields, Definitions;
	Contract::FDiagnostic Error;
	if (!Composition::HjsonImport::CaptureReflectedObjectRecord(Owner, Policy, Fields, Definitions, Error))
		return NativeDraftError(Issue, Error);
	// Only the authored values overlay the prototype. Never inherit editable flags
	// or rule metadata from the HJSON. EditCondition needs the same sibling values.
	const FJson Member = DraftMember(Draft, Key, Depth);
	const FJson* Groups = nullptr;
	if (Member && Member->TryGetObjectField(Collection, Groups))
	{
		for (const auto& Category : (*Groups)->Values)
		{
			const FJson* Rows = nullptr;
			const FJson* Native = nullptr;
			if (!Category.Value->TryGetObject(Rows) || !Fields->TryGetObjectField(UaiJson::Name(Category.Key), Native)) continue;
			for (const auto& Pair : (*Rows)->Values)
			{
				const FJson* Input = nullptr;
				const FJson* Row = nullptr;
				if (!Pair.Value->TryGetObject(Input) || !(*Native)->TryGetObjectField(UaiJson::Name(Pair.Key), Row)) continue;
				if (const auto Value = (*Input)->TryGetField(TEXT("value"))) (*Row)->SetField(TEXT("value"), Value);
			}
		}
	}
	const bool bGroup = Key.IsValidIndex(Depth + 1);
	const FJson* Group = nullptr;
	if (bGroup && !Fields->TryGetObjectField(Key[Depth+1], Group))
	{
		Issue = {TEXT("field_not_found"), TEXT("Choose a property group on the selected member."), Key};
		return false;
	}
	Out = MakeShared<FJsonObject>();
	if (Key.IsValidIndex(Depth + 2))
	{
		const FString& Name = Key[Depth+2];
		const FJson* Row = nullptr;
		const auto* Property = FindFProperty<FProperty>(Owner.GetClass(), *Name);
		if (!Property || !(*Group)->TryGetObjectField(Name, Row))
		{
			Issue = {TEXT("field_not_found"), TEXT("Choose a field from the selected property group."), Key};
			return false;
		}
		bool bEditable = true;
		(*Row)->TryGetBoolField(TEXT("editable"), bEditable);
		Out->SetObjectField(TEXT("rule"), ReflectedFieldRule(*Property, **Row, bEditable,
			{Owner.GetClass(), Fields.Get(), &Owner, &Request, &Key, true, Depth}));
		return true;
	}

	// Discovery lists names only. Explicit group/field queries opt in to the values.
	auto Rule = MakeShared<FJsonObject>();
	Rule->SetStringField(TEXT("write"), FString::Printf(TEXT("Keep the member selector. Set %s.<group>.<field>.value. Query the group or field for values."), Collection));
	FString Text;
	Request.TryGetStringField(TEXT("text"), Text);
	auto Selected = MakeShared<FJsonObject>();
	for (const auto& Category : Fields->Values)
	{
		const FString& Name = UaiJson::Name(Category.Key);
		if (bGroup && Name != Key[Depth+1]) continue;
		const FJson* Entries = nullptr;
		if (!Category.Value->TryGetObject(Entries)) continue;
		auto Values = MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> Names;
		for (const auto& Pair : (*Entries)->Values)
		{
			const FJson* Row = nullptr;
			const FString& Field = UaiJson::Name(Pair.Key);
			if (!Pair.Value->TryGetObject(Row) || !(*Row)->HasField(TEXT("value"))) continue;
			bool bEditable = true;
			(*Row)->TryGetBoolField(TEXT("editable"), bEditable);
			if (!bEditable || (!Text.IsEmpty() && !Name.Contains(Text) && !Field.Contains(Text))) continue;
			if (bGroup)
			{
				auto Entry = MakeShared<FJsonObject>();
				Entry->SetField(TEXT("value"), (*Row)->TryGetField(TEXT("value")));
				Values->SetObjectField(Field, Entry);
			}
			else Names.Add(MakeShared<FJsonValueString>(Field));
		}
		if (!Names.IsEmpty()) Selected->SetArrayField(Name, MoveTemp(Names));
		if (!Values->Values.IsEmpty()) Selected->SetObjectField(Name, Values);
	}
	Rule->SetObjectField(bGroup ? Collection : TEXT("fields"), Selected);
	Out->SetObjectField(TEXT("rule"), Rule);
	return true;
}

TSharedRef<FJsonObject> ReflectedFieldRule(const FProperty& Property, const FJsonObject& Row, bool bEditable,
	const FFieldRuleContext& Context)
{
	auto Rule = MakeShared<FJsonObject>();
	FString Kind;
	Row.TryGetStringField(TEXT("kind"), Kind);
	Rule->SetStringField(TEXT("type"), Kind.IsEmpty() ? Property.GetCPPType() : Kind);
	Rule->SetBoolField(TEXT("editable"), bEditable);
	if (const auto Value = Row.TryGetField(TEXT("value"))) Rule->SetField(TEXT("value"), Value);
	DescribeType(Property, *Rule);
#if !UE_VERSION_OLDER_THAN(5, 9, 0)
	EvaluateCondition(Property, Context, *Rule);
	if (Property.GetFName()==GET_MEMBER_NAME_CHECKED(UMaterial,bEnableNewHLSLGenerator) && Context.Instance)
	{
		const auto* M=Cast<UMaterial>(Context.Instance);
		const auto* Function=Cast<UMaterialFunctionInterface>(Context.Instance);
		if (M || Function)
		{
			bool Override=false, Local=false;
			const auto* Mode=IConsoleManager::Get().FindConsoleVariable(TEXT("r.Material.Translator.EnableNew"));
			const bool bHasLocal=Row.TryGetBoolField(TEXT("value"),Local);
			if (Mode && bHasLocal && Rule->TryGetBoolField(TEXT("enabled"),Override))
			{
				const int32 ProjectMode=Mode->GetInt();
				const bool Disabled=bEnableRestrictiveMaterialMode || ProjectMode==0;
				const bool Actual=Context.bDraft ? !Disabled && (Override ? Local : ProjectMode==2) :
					M ? M->IsUsingNewHLSLGenerator() : Function->IsUsingNewHLSLGenerator();
				Rule->SetNumberField(TEXT("project_mode"),ProjectMode);
				Rule->SetBoolField(TEXT("effective_value"),Actual);
				Rule->SetStringField(TEXT("effective_source"),Disabled ? TEXT("project_disabled") :
					Override ? TEXT("asset_override") : TEXT("project_default"));
			}
			if (!Context.bDraft && M)
			{
				const auto* Resource=M->GetMaterialResource(GMaxRHIShaderPlatform);
				Rule->SetStringField(TEXT("compilation"),!Resource ? TEXT("no_resource") :
					!Resource->IsCompilationFinished() ? TEXT("pending") :
					Resource->GetCompileErrors().IsEmpty() ? TEXT("ready") : TEXT("failed"));
			}
		}
	}
	if (!Context.bDraft && Property.GetFName()==GET_MEMBER_NAME_CHECKED(ULightComponent, RayEndBias))
	{
		if (const auto* Light = Cast<ULightComponent>(Context.Instance))
		{
			const float Bias = Light->GetRayEndBias();
			if (Bias >= 0) Rule->SetNumberField(TEXT("effective_value"), Bias);
			Rule->SetStringField(TEXT("effective_source"), Bias >= 0 ? TEXT("component") : TEXT("renderer"));
		}
	}
	if (Property.GetFName()==GET_MEMBER_NAME_CHECKED(UStaticMeshComponent, NavAreaClass)
		&& Property.GetOwnerClass() && Property.GetOwnerClass()->IsChildOf(UStaticMeshComponent::StaticClass()))
	{
		if (Context.bDraft)
			Rule->SetStringField(TEXT("effective_source"),TEXT("check_native_navigation_export"));
		else if (const auto* Component=Cast<UStaticMeshComponent>(Context.Instance))
		{
			const UStaticMesh* Mesh=Component->GetStaticMesh();
			const auto* Nav=Mesh ? Mesh->GetNavCollision() : nullptr;
			// Mirror the two protected 5.9 export predicates from the same public inputs.
			const bool bObstacle=Nav && (Component->bOverrideNavigationExport ? !!Component->bForceNavigationObstacle : Nav->IsDynamicObstacle());
			const bool bRelevant=Mesh && Component->CanEverAffectNavigation() && Component->IsNavigationRelevant();
			const UClass* Override=Component->bOverrideNavAreaClass ? Component->NavAreaClass.Get() : nullptr;
			Rule->SetBoolField(TEXT("navigation_relevant"),bRelevant);
			Rule->SetBoolField(TEXT("dynamic_obstacle"),bObstacle);
			Rule->SetStringField(TEXT("effective_source"), !bRelevant ? TEXT("not_exported") :
				bObstacle ? TEXT("dynamic_obstacle") : Override ? TEXT("component") : TEXT("mesh_or_default"));
			if (bRelevant && !bObstacle && Override)
				Rule->SetStringField(TEXT("effective_value"),Override->GetPathName());
		}
	}

#endif
	if (auto Leaf = NestedValueRule(Property, Row.TryGetField(TEXT("value")), bEditable, Context))
	{
		// A disabled container still prevents editing its selected member.
		bool bEnabled = true;
		if (Rule->TryGetBoolField(TEXT("enabled"), bEnabled) && !bEnabled) Leaf->SetBoolField(TEXT("enabled"), false);
		for (const TCHAR* Name : {TEXT("pending"), TEXT("condition"), TEXT("depends_on"), TEXT("visible")})
			if (!Leaf->HasField(Name)) if (const auto V = Rule->TryGetField(Name)) Leaf->SetField(Name, V);
		return Leaf.ToSharedRef();
	}
	return Rule;
}
}
