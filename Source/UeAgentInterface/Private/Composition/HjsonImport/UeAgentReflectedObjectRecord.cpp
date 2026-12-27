#include "Composition/HjsonImport/UeAgentReflectedObjectRecord.h"
#include "UeAgentDraftProperties.h"
#include "UeAgentJsonFields.h"

#include "Composition/HjsonImport/UeAgentSemanticWorkspaceImport.h"
#include "Core/HjsonWorkspace/UeAgentAuthoringComposition.h"
#include "Core/HjsonWorkspace/UeAgentSemanticWorkspaceIO.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringDiagnostics.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "UObject/Class.h"
#include "UObject/UnrealType.h"

namespace UE::UAI::Composition::HjsonImport
{
	namespace
	{
		bool ProjectRecordChanges(const UeAgentAuthoringState::FStateSnapshot& Snapshot, const UObject& Owner,
			const TSharedPtr<FJsonObject>& Properties, TArray<TSharedPtr<FJsonValue>>& Changes, UE::UAI::Contract::FDiagnostic& OutError)
		{
			FString Text;
			const auto Writer = TJsonWriterFactory<>::Create(&Text);
			if (!FJsonSerializer::Serialize(Properties.ToSharedRef(), Writer))
			{
				OutError = UE::UAI::Contract::FDiagnostic::Failure(TEXT("reflected_record_json_invalid"),
					TEXT("The reflected property record could not be serialized as JSON"), TEXT("authoring"), Owner.GetPathName());
				OutError.SourceKind = TEXT("native_result");
				OutError.PropertyPath = TEXT("properties.serialization_succeeded");
				OutError.ActualValue = MakeShared<FJsonValueBoolean>(false);
				OutError.ExpectedValue = MakeShared<FJsonValueBoolean>(true);
				OutError.ActualValuePresent = true;
				OutError.ExpectedValuePresent = true;
				return false;
			}
			auto Resources = HjsonWorkspace::MakeSemanticWorkspaceResourceTracker();
			HjsonWorkspace::FHjsonDocumentPtr Parsed;
			HjsonWorkspace::FWorkspaceError ParseError;
			if (!HjsonWorkspace::TryParseHjsonDocument(Text, TEXT("object_properties"), Resources, Parsed, ParseError))
			{ OutError = ParseError.GetDiagnostic(); return false; }
			FSemanticWorkspaceImportError Error;
			if (!TryProjectReflectedPropertyValues(Snapshot, *Parsed->GetRoot(), Resources, Changes, Error))
			{ OutError = Error; return false; }
			return true;
		}
	}
namespace
{
	struct FExplicitField
	{
		FString Category;
		FString Name;
		TSharedPtr<FJsonValue> Value;
	};

	// Only the requested fields supply schema. A matching default never removes an explicit edit.
	bool ProjectExplicitFields(const UObject& Owner, TConstArrayView<FExplicitField> Fields,
		const UeAgentDetailsAuthoringService::FCapturePolicy& Policy,
		TArray<TSharedPtr<FJsonValue>>& Changes, Contract::FDiagnostic& Error)
	{
		if (Fields.IsEmpty()) return true;
		const FName First(*Fields[0].Name);
		TSet<FName> Names;
		for (int32 Index=1; Index<Fields.Num(); ++Index) Names.Add(FName(*Fields[Index].Name));
		auto Selected=Policy;
		Selected.IncludeProperty=[&,Qualified=Policy.IncludeProperty](const FProperty* Property,const void* Data,const UObject* Source)
		{
			return Property && (Property->GetFName()==First || Names.Contains(Property->GetFName()))
				&& (!Qualified || Qualified(Property,Data,Source));
		};
		UeAgentAuthoringState::FStateSnapshot Snapshot;
		if (!UeAgentDetailsAuthoringService::CaptureObjectSnapshot(&Owner,Selected,Snapshot,Error)) return false;
		TSharedPtr<FJsonObject> Native,Definitions;
		HjsonWorkspace::FWorkspaceError Projection;
		if (!HjsonWorkspace::TryProjectReflectedRecord(Snapshot,Native,Definitions,Projection,true))
		{ Error=Projection.GetDiagnostic(); return false; }
		for (const auto& Field : Fields)
		{
			const TSharedPtr<FJsonObject>* Group=nullptr;
			const TSharedPtr<FJsonObject>* Row=nullptr;
			if (!Native->TryGetObjectField(Field.Category,Group) || !(*Group)->TryGetObjectField(Field.Name,Row))
			{
				Error=Contract::FDiagnostic::Failure(TEXT("property_missing"),
					FString::Printf(TEXT("The selected property '%s.%s' is unavailable at this location."),*Field.Category,*Field.Name));
				Error.PropertyPath=Field.Name;
				return false;
			}
			(*Row)->SetField(TEXT("value"),AssetEdit::NativePropertyValue(Field.Value));
		}
		// The projector replaces its output. Append only after the entire selection succeeds.
		TArray<TSharedPtr<FJsonValue>> Projected;
		if (!ProjectRecordChanges(Snapshot,Owner,Native,Projected,Error)) return false;
		if (Changes.IsEmpty()) Changes = MoveTemp(Projected);
		else Changes.Append(MoveTemp(Projected));
		return true;
	}
}

bool ProjectObjectFieldEdit(const UObject& Owner,const FString& Field,const FString& Category,
	const TSharedPtr<FJsonValue>& Value,const UeAgentDetailsAuthoringService::FCapturePolicy& Policy,
	TArray<TSharedPtr<FJsonValue>>& Changes,Contract::FDiagnostic& Error)
{
	const FExplicitField Edit{Category,Field,Value};
	return ProjectExplicitFields(Owner,MakeArrayView(&Edit,1),Policy,Changes,Error);
}

bool ReadObjectFieldEdits(const UObject& Owner,const TSharedPtr<const FJsonObject>& Spec,
	const UeAgentDetailsAuthoringService::FCapturePolicy& Policy,TSharedPtr<FJsonObject>& Document,
	Contract::FDiagnostic& Error)
{
	const TSharedPtr<FJsonObject>* Groups=nullptr;
	if (!Spec || !Spec->TryGetObjectField(TEXT("properties"),Groups)
		|| (*Groups)->HasTypedField<EJson::String>(TEXT("schema")) || (*Groups)->HasTypedField<EJson::Array>(TEXT("properties")))
		return UeAgentDetailsAuthoringService::ReadPropertyPayload(Spec,TEXT("properties"),Document,Error);

	Error.Reset();
	Document.Reset();
	TArray<FExplicitField> Fields;
	for (const auto& Group:(*Groups)->Values)
	{
		const FString& Category=UaiJson::Name(Group.Key);
		const TSharedPtr<FJsonObject>* Rows=nullptr;
		if (!Group.Value || !Group.Value->TryGetObject(Rows))
		{
			Error=Contract::FDiagnostic::Failure(TEXT("invalid_property_group"),
				FString::Printf(TEXT("Group editable properties under '%s' by field name."),*Category));
			Error.PropertyPath=Category;
			return false;
		}
		for (const auto& Pair:(*Rows)->Values)
		{
			const FString& Field=UaiJson::Name(Pair.Key);
			const TSharedPtr<FJsonObject>* Row=nullptr;
			const auto Value=Pair.Value && Pair.Value->TryGetObject(Row) ? (*Row)->TryGetField(TEXT("value")) : nullptr;
			// JSON null has a value object, unlike a missing member.
			if (!Value)
			{
				Error=Contract::FDiagnostic::Failure(TEXT("invalid_property"),
					FString::Printf(TEXT("Supply properties.%s.%s.value."),*Category,*Field));
				Error.PropertyPath=Field;
				return false;
			}
			Fields.Add({Category,Field,Value});
		}
	}
	if (Fields.IsEmpty()) return true;
	TArray<TSharedPtr<FJsonValue>> Descriptors;
	if (!ProjectExplicitFields(Owner,Fields,Policy,Descriptors,Error)) return false;
	return UeAgentDetailsAuthoringService::NormalizePropertyPayload(
		MakeShared<FJsonValueArray>(MoveTemp(Descriptors)),Document,Error);
}

bool PrepareObjectFieldEditsForReplay(const UObject& Owner, const TSharedPtr<FJsonObject>& WorkingSpec,
	const UeAgentDetailsAuthoringService::FCapturePolicy& Policy, TSharedPtr<FJsonObject>& Document,
	Contract::FDiagnostic& Error)
{
	if (!ReadObjectFieldEdits(Owner, WorkingSpec, Policy, Document, Error)) return false;
	// Keep the descriptor objects that ApplyScopedProperties updates in place.
	// Reprojecting the original sparse values would mint new localized text keys.
	if (Document) WorkingSpec->SetObjectField(TEXT("properties"), Document);
	return true;
}

bool CaptureReflectedObjectRecord(const UObject& Object,
		const UeAgentDetailsAuthoringService::FCapturePolicy& Policy,
		TSharedPtr<FJsonObject>& OutProperties, TSharedPtr<FJsonObject>& OutDefinitions, UE::UAI::Contract::FDiagnostic& OutError)
	{
		UeAgentAuthoringState::FStateSnapshot Snapshot;
			if (!UeAgentDetailsAuthoringService::CaptureObjectSnapshot(&Object, Policy, Snapshot, OutError)) return false;
		HjsonWorkspace::FWorkspaceError Error;
		if (!HjsonWorkspace::TryProjectReflectedRecord(Snapshot, OutProperties, OutDefinitions, Error, true))
		{ OutError = Error.GetDiagnostic(); return false; }
		return true;
	}

	bool PrepareReflectedObjectRecord(UObject& Object,
		const UeAgentDetailsAuthoringService::FCapturePolicy& Policy,
		const TSharedPtr<FJsonObject>& Properties,
		UeAgentAuthoringObjectApply::FPreparedApply& OutPrepared, UE::UAI::Contract::FDiagnostic& OutError)
	{
		UeAgentAuthoringState::FStateSnapshot Snapshot;
			if (!Properties.IsValid()) return true;
		if (!UeAgentDetailsAuthoringService::CaptureObjectSnapshot(&Object, Policy, Snapshot, OutError)) return false;
		TArray<TSharedPtr<FJsonValue>> Changes;
		if (!ProjectRecordChanges(Snapshot, Object, Properties, Changes, OutError)) return false;
		UeAgentAuthoringObjectApply::FOptions Options;
		Options.bAllowDomainAuthorizedOwners = true;
		Options.bCompactValues = true;
		Options.AuthorizeProperty = Policy.AuthorizeProperty;
		UeAgentAuthoringObjectApply::FFailure Failure;
		if (!UeAgentAuthoringObjectApply::PrepareObject(&Object, Changes, Options, OutPrepared, Failure))
		{ OutError = Failure.Diagnostic; return false; }
		return true;
	}

	bool CaptureReflectedStructRecord(UStruct& Type, const void* Data, UObject& Owner,
		const TArray<FString>& PropertyPaths, const UeAgentDetailsAuthoringService::FCapturePolicy& Policy,
		TSharedPtr<FJsonObject>& OutProperties, TSharedPtr<FJsonObject>& OutDefinitions, UE::UAI::Contract::FDiagnostic& OutError)
	{
		UeAgentAuthoringState::FStateSnapshot Snapshot;
		TSharedPtr<FJsonObject> Document;
		if (!UeAgentDetailsAuthoringService::CaptureStructPropertyPaths(&Type, Data, Owner.GetPathName(),
			&Owner, PropertyPaths, Policy, Document, OutError, &Snapshot)) return false;
		HjsonWorkspace::FWorkspaceError Error;
		if (!HjsonWorkspace::TryProjectReflectedRecord(Snapshot, OutProperties, OutDefinitions, Error, true))
		{ OutError = Error.GetDiagnostic(); return false; }
		return true;
	}

	bool PrepareReflectedStructRecord(UStruct& Type, void* Data, UObject& Owner,
		const TArray<FString>& PropertyPaths, const UeAgentDetailsAuthoringService::FCapturePolicy& Policy,
		const TSharedPtr<FJsonObject>& Properties, const UeAgentAuthoringObjectApply::FOptions& Options,
		UeAgentAuthoringObjectApply::FPreparedApply& OutPrepared, UE::UAI::Contract::FDiagnostic& OutError)
	{
		if (!Properties.IsValid()) return true;
		UeAgentAuthoringState::FStateSnapshot Snapshot;
		TSharedPtr<FJsonObject> Document;
		if (!UeAgentDetailsAuthoringService::CaptureStructPropertyPaths(&Type, Data, Owner.GetPathName(),
			&Owner, PropertyPaths, Policy, Document, OutError, &Snapshot)) return false;
		TArray<TSharedPtr<FJsonValue>> Changes;
		if (!ProjectRecordChanges(Snapshot, Owner, Properties, Changes, OutError)) return false;
		UeAgentAuthoringObjectApply::FFailure Failure;
		auto ApplyOptions = Options;
		ApplyOptions.bCompactValues = true;
		if (!UeAgentAuthoringObjectApply::PrepareStruct(&Type, Data, &Owner, Changes, ApplyOptions, OutPrepared, Failure))
		{ OutError = Failure.Diagnostic; return false; }
		return true;
	}
}
