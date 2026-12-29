#include "DomainAdapters/DataTableCurveTable/UeAgentTableDraft.h"
#include "UeAgentAssetSearchText.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "UeAgentEditDiscovery.h"
#include "UeAgentJsonFields.h"
#include "DomainAdapters/DataTableCurveTable/UeAgentCurveTableAuthoringApply.h"
#include "DomainAdapters/DataTableCurveTable/UeAgentCurveTableAuthoringState.h"
#include "DomainAdapters/DataTableCurveTable/UeAgentDataTableAuthoringApply.h"
#include "DomainAdapters/DataTableCurveTable/UeAgentDataTableAuthoringState.h"
#include "Composition/HjsonImport/UeAgentReflectedObjectRecord.h"
#include "Utilities/AuthoringCore/UeAgentDraftFactoryDeclaration.h"
#include "Utilities/AuthoringOperationApply/UeAgentAuthoringOperationCoordinator.h"
#include "UeAgentDraftProperties.h"
#include "UeAgentDocumentProvider.h"
#include "Utilities/UeAgentCurveJson.h"
#include "Curves/SimpleCurve.h"
#include "DataTableEditorUtils.h"
#include "Engine/CurveTable.h"
#include "Engine/DataTable.h"
#include "Factories/CurveTableFactory.h"
#include "Factories/DataTableFactory.h"
#include "Misc/PackageName.h"
#include "UObject/Package.h"

namespace UE::UAI::DomainAdapters::DataTableCurveTable
{
namespace
{
using namespace AssetEdit;
using FObject = TSharedPtr<FJsonObject>;
using FValue = TSharedPtr<FJsonValue>;
constexpr auto Entry = TEXT("table.hjson");

FString NativePath(const FTarget& Target)
{
	return Target.Package + TEXT(".") + FPackageName::GetShortName(Target.Package);
}

bool Failed(const Contract::FDiagnostic& Error, FIssue& Issue)
{
	Issue.File = Entry;
	return NativeDraftError(Issue, Error);
}

UeAgentDetailsAuthoringService::FCapturePolicy FieldPolicy()
{
	UeAgentDetailsAuthoringService::FCapturePolicy Policy;
	Policy.ExcludedProperties.Add(TEXT("RowStruct"));
	return Policy;
}

class FTableWrite final : public IPreparedWrite
{
public:
	FTarget Target;
	bool bCurve = false;
	FObject Values;
	TArray<FValue> Properties;

	bool Execute(bool bCheck, HjsonWorkspace::DomainAuthoring::FRootPropertyApplyOutcome& Outcome) const
	{
		UeAgentAuthoringOperationApply::FBackendOptions Options;
		Options.bPreflightOnly = bCheck;
		if (!bCheck) Outcome.FinalReadback = [](auto&) { return true; };
		const auto Apply = bCurve ? &ApplyCurveTableAuthoring : &ApplyDataTableAuthoring;
		return Apply(NativePath(Target), FGuid::NewGuid().ToString(), Values, Outcome, &Options, Properties, Target.Create.IsValid());
	}

	FWriteResult Commit() override
	{
		HjsonWorkspace::DomainAuthoring::FRootPropertyApplyOutcome Outcome;
		FWriteResult Result;
		Result.bSaved = Execute(false,Outcome);
		Result.State = Result.bSaved ? TEXT("saved") : Outcome.Diagnostic.RollbackSucceeded.Get(false)
			? TEXT("restored") : Outcome.Diagnostic.MutationStarted.Get(false) ? TEXT("unknown") : TEXT("not_started");
		if (!Result.bSaved) Failed(Outcome.Diagnostic,Result.Issue);
		return Result;
	}
};

class FTableProvider final : public IDocumentProvider
{
public:
	explicit FTableProvider(bool bInCurve) : bCurve(bInCurve) {}
	FString TypeId() const override { return bCurve ? TEXT("curve_table") : TEXT("data_table"); }
	const TCHAR* ShardedEntry() const override { return Entry; }
	TArray<FDocumentCollection> Collections() const override
	{
		return {{Entry, {TEXT("rows")}, TEXT("row"), true, {}, true}, FDocumentCollection::Properties(Entry)};
	}
	UFactory* Factory() const
	{
		if (bCurve) return GetMutableDefault<UCurveTableFactory>();
		return GetMutableDefault<UDataTableFactory>();
	}
	bool Supports(const UClass& Class) const override { return &Class == Factory()->GetSupportedClass(); }
	FObject CreationCandidate(const FString&) const override
	{
		auto Candidate=MakeShared<FJsonObject>();
		Candidate->SetStringField(TEXT("type"),Factory()->GetDisplayName().ToString());
		Candidate->SetStringField(TEXT("_factory"),Factory()->GetClass()->GetPathName());
		return Candidate;
	}
	bool MatchesCreation(const FJsonObject& Create) const override
	{
		FString Type;
		const FObject* Select=nullptr;
		if (Create.TryGetObjectField(TEXT("select"),Select) && (*Select)->GetStringField(TEXT("factory")) != Factory()->GetClass()->GetPathName()) return false;
		return Create.TryGetStringField(TEXT("type"),Type) && (Type == Factory()->GetDisplayName().ToString()
			|| Type.Equals(bCurve ? TEXT("Curve Table") : TEXT("Data Table"),ESearchCase::IgnoreCase));
	}
	TArray<FValue> CreationInputs() const override
	{
		auto Need=MakeShared<FJsonObject>();
		const FString Name=bCurve ? TEXT("interpolation") : TEXT("row_struct");
		Need->SetArrayField(TEXT("key"),{MakeShared<FJsonValueString>(TEXT("inputs")), MakeShared<FJsonValueString>(Name)});
		Need->SetStringField(TEXT("type"),bCurve ? TEXT("enum") : TEXT("UScriptStruct"));
		Need->SetStringField(TEXT("reason"),bCurve ? TEXT("Choose linear, constant or cubic interpolation.") : TEXT("Choose a native DataTable row structure."));
		if (bCurve) Need->SetArrayField(TEXT("values"),{MakeShared<FJsonValueString>(TEXT("linear")),MakeShared<FJsonValueString>(TEXT("constant")),MakeShared<FJsonValueString>(TEXT("cubic"))});
		return {MakeShared<FJsonValueObject>(Need)};
	}
	TSharedPtr<IDraftDeclaration> Declare(const FTarget& Target,FIssue& Issue) const override
	{
		auto Declaration=MakeShared<FDraftFactoryDeclaration>();
		Declaration->Seed=Native(Target,Declaration->Scope,Issue);
		return Declaration->Seed ? TSharedPtr<IDraftDeclaration>(Declaration) : nullptr;
	}
	bool Query(const FTarget& Target,const FJsonObject& Request,const TArray<FString>& Key,const FJsonObject* Draft,FObject& Out,FIssue& Issue) const override
	{
		FString Want;
		Request.TryGetStringField(TEXT("want"),Want);
		if (Want!=TEXT("addable") || Key!=TArray<FString>{TEXT("rows")})
		{
			if (!IDocumentProvider::Query(Target,Request,Key,Draft,Out,Issue)) return false;
			if (Want==TEXT("rules") && !Key.IsEmpty() && (Key[0]==TEXT("row_struct_ref") || Key[0]==TEXT("table_curve_mode")))
				Out->GetObjectField(TEXT("rule"))->SetBoolField(TEXT("editable"),false);
			return true;
		}
		UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
		auto* Object=Native(Target,Scratch,Issue);
		if (!Object) return false;
		FObject Row=MakeShared<FJsonObject>();
		if (bCurve)
		{
			const auto Mode=CastChecked<UCurveTable>(Object)->GetCurveTableMode();
			Row=Mode==ECurveTableMode::RichCurves ? UeAgentCurveJson::BuildFloatCurveJson(FRichCurve(),{},{},true,{})
				: UeAgentCurveJson::BuildSimpleCurveJson(FSimpleCurve(),{},{},true,{});
		}
		else
		{
			FObject Schema;
			Contract::FDiagnostic Error;
			if (!BuildDataTableRowSchema(*CastChecked<UDataTable>(Object),Schema,Error)) return Failed(Error,Issue);
			for (const auto& Cell:Schema->GetObjectField(TEXT("properties"))->Values)
				Row->SetField(Cell.Key,Cell.Value->AsObject()->TryGetField(TEXT("value")));
		}
		const FObject* Existing=nullptr;
		TSet<FName> Proposed;
		if (Draft && Draft->TryGetObjectField(TEXT("rows"),Existing))
			for (const auto& Pair : (*Existing)->Values) Proposed.Add(FName(*UaiJson::Name(Pair.Key)));
		auto Has=[&](const FString& Candidate)
		{
			const FName NativeName(*Candidate);
			if (Proposed.Contains(NativeName)) return true;
			return bCurve ? CastChecked<UCurveTable>(Object)->GetRowMap().Contains(NativeName) : CastChecked<UDataTable>(Object)->GetRowMap().Contains(NativeName);
		};
		const FString Name=AvailableKey(TEXT("Row"),{},Has);
		auto Item=MakeShared<FJsonObject>();
		bool bTemplate=false;
		Request.TryGetBoolField(TEXT("template"),bTemplate);
		FString Filter;
		Request.TryGetStringField(TEXT("text"),Filter);
		if (bTemplate)
		{
			const FObject* At=nullptr;
			Request.TryGetObjectField(TEXT("at"),At);
			SetCandidateEntry(*Item,At ? *At : nullptr,Name,Row);
		}
		else Item->SetStringField(TEXT("name"),Name);
		Out=MakeShared<FJsonObject>();
		TArray<FValue> Items;
		if (UE::UAI::FAssetSearchText(Filter).Matches(Name)) Items.Add(MakeShared<FJsonValueObject>(Item));
		Out->SetArrayField(TEXT("items"),Items);
		return true;
	}
	bool CaptureDocuments(const FTarget& Target,const TSet<FString>* Selection,IShardWriter& Writer,FIssue& Issue) const override
	{
		if (Selection && !Selection->Contains(Entry)) return true;
		UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
		auto* Object=Native(Target,Scratch,Issue);
		FObject Document;
		if (!Object || !Capture(*Object,Target,Document,Issue)) return false;
		return Writer.Put(Entry,Document.ToSharedRef(),nullptr,Issue);
	}
	bool PrepareEdits(const FTarget& Target,const TArray<FDocumentEdit>& Edits,TUniquePtr<IPreparedWrite>& Out,FIssue& Issue) const override
	{
		UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
		auto* Object=Native(Target,Scratch,Issue);
		FObject Document;
		if (!Object || !Capture(*Object,Target,Document,Issue)) return false;
		auto Write=MakeUnique<FTableWrite>();
		Write->Target=Target;
		Write->bCurve=bCurve;
		bool bRows=Target.Create.IsValid();
		for (const auto& Edit : Edits)
		{
			Issue.File=Edit.File; Issue.Key=Edit.Key;
			if (Edit.Key.IsEmpty() || Edit.File!=Entry) return Invalid(Issue,TEXT("Select a table field or row."));
			if (Edit.Key[0]==TEXT("properties"))
			{
				Contract::FDiagnostic Error;
				if (Edit.Key.Num()!=4 || Edit.Key.Last()!=TEXT("value")) return Invalid(Issue,TEXT("Select an editable table property."));
				if (!Composition::HjsonImport::ProjectObjectFieldEdit(*Object,Edit.Key[2],Edit.Key[1],Edit.Desired,FieldPolicy(),Write->Properties,Error)) return Failed(Error,Issue);
				continue;
			}
			if (Edit.Key[0]!=TEXT("rows")) return Invalid(Issue,TEXT("The table schema is selected at creation."));
			if (Edit.Key.Num()<2) return Invalid(Issue,TEXT("Select an individual table row."));
			WriteDraftValue(Document,Edit.Key,Edit.Desired);
			bRows=true;
		}
		if (bRows)
		{
			Write->Values=MakeShared<FJsonObject>();
			const TCHAR* Shape=bCurve ? TEXT("table_curve_mode") : TEXT("row_struct_ref");
			Write->Values->SetField(Shape,Document->TryGetField(Shape));
			auto Rows=MakeShared<FJsonObject>();
			for (const auto& Row : Document->GetObjectField(TEXT("rows"))->Values)
			{
				if (!Row.Value || Row.Value->Type!=EJson::Object) return Invalid(Issue,TEXT("A row must be an object."));
				auto Fields=MakeShared<FJsonObject>();
				if (bCurve)
				{
					auto Curve=MakeShared<FJsonObject>();
					Curve->SetStringField(TEXT("type"),TEXT("curve"));
					Curve->SetField(TEXT("value"),Row.Value);
					Fields->SetObjectField(TEXT("Curve"),Curve);
				}
				else for (const auto& Cell : Row.Value->AsObject()->Values)
				{
					auto Descriptor=MakeShared<FJsonObject>();
					Descriptor->SetField(TEXT("value"),Cell.Value);
					Fields->SetObjectField(Cell.Key,Descriptor);
				}
				auto NativeRow=MakeShared<FJsonObject>();
				NativeRow->SetObjectField(TEXT("properties"),Fields);
				Rows->SetObjectField(Row.Key,NativeRow);
			}
			Write->Values->SetObjectField(TEXT("rows"),Rows);
		}
		HjsonWorkspace::DomainAuthoring::FRootPropertyApplyOutcome Outcome;
		if (!Write->Execute(true,Outcome)) return Failed(Outcome.Diagnostic,Issue);
		Out=MoveTemp(Write);
		return true;
	}

private:
	bool bCurve;
	static bool Invalid(FIssue& Issue,const TCHAR* Reason)
	{
		Issue.Code=TEXT("table_input_invalid"); Issue.Message=Reason; return false;
	}
	UObject* Native(const FTarget& Target,UeAgentAuthoringNativeDefaults::FScratchScope& Scratch,FIssue& Issue) const
	{
		Contract::FDiagnostic Error;
		if (!(bCurve ? RegisterCurveTableAuthoringState(Error) : RegisterDataTableAuthoringState(Error))) {Failed(Error,Issue);return nullptr;}
		if (!Target.Create)
		{
			auto* Object=StaticLoadObject(Factory()->GetSupportedClass(),nullptr,*NativePath(Target));
			if (!Object) Invalid(Issue,TEXT("The selected table could not be loaded."));
			return Object;
		}
		const FObject* Inputs=nullptr;
		const FString Field=bCurve ? TEXT("interpolation") : TEXT("row_struct");
		FString Selected;
		if (!Target.Create->TryGetObjectField(TEXT("inputs"),Inputs) || !(*Inputs)->TryGetStringField(Field,Selected))
		{ Issue={TEXT("missing_creation_input"),TEXT("Choose the table factory input."),{TEXT("inputs"),Field}}; return nullptr; }
		auto* Package=Scratch.CreateScratchPackage(Error);
		if (!Package) {Failed(Error,Issue);return nullptr;}
		UObject* Object=nullptr;
		if (bCurve)
		{
			if (Selected!=TEXT("linear") && Selected!=TEXT("constant") && Selected!=TEXT("cubic")) {Invalid(Issue,TEXT("Choose linear, constant or cubic interpolation."));return nullptr;}
			auto* Table=Cast<UCurveTable>(Factory()->FactoryCreateNew(UCurveTable::StaticClass(),Package,TEXT("Table"),RF_Public,nullptr,GWarn));
			if (Table)
			{
				Table->EmptyTable();
				if (Selected==TEXT("cubic")) Table->AddRichCurve(TEXT("Curve"));
				else Table->AddSimpleCurve(TEXT("Curve")).SetKeyInterpMode(Selected==TEXT("linear") ? RCIM_Linear : RCIM_Constant);
			}
			Object=Table;
		}
		else
		{
			auto* Struct=LoadObject<UScriptStruct>(nullptr,*Selected);
			if (!Struct || !FDataTableEditorUtils::IsValidTableStruct(Struct)) {Invalid(Issue,TEXT("Choose a valid DataTable row structure."));return nullptr;}
			auto* TableFactory=NewObject<UDataTableFactory>();
			TableFactory->Struct=Struct;
			Object=TableFactory->FactoryCreateNew(UDataTable::StaticClass(),Package,TEXT("Table"),RF_Public,nullptr,GWarn);
		}
		if (!Object || !Scratch.AdoptObjectFromScratchPackage(Object,Error)) {Failed(Error,Issue);return nullptr;}
		return Object;
	}
	bool Capture(UObject& Object,const FTarget& Target,FObject& Result,FIssue& Issue) const
	{
		Contract::FDiagnostic Error;
		auto Table=MakeShared<FJsonObject>();
		if (bCurve)
		{
			FObject Data;
			if (!CaptureCurveTableRows(*CastChecked<UCurveTable>(&Object),Data,Error)) return Failed(Error,Issue);
			Table=Data.ToSharedRef();
		}
		else if (!CaptureDataTableRows(*CastChecked<UDataTable>(&Object),NativePath(Target),Table,Error)) return Failed(Error,Issue);
		auto Rows=MakeShared<FJsonObject>();
		for (const auto& Row : Table->GetObjectField(TEXT("rows"))->Values)
		{
			auto Fields=Row.Value->AsObject()->GetObjectField(TEXT("properties"));
			if (bCurve) Rows->SetField(Row.Key,Fields->GetObjectField(TEXT("Curve"))->TryGetField(TEXT("value")));
			else
			{
				auto Cells=MakeShared<FJsonObject>();
				for (const auto& Field : Fields->Values) Cells->SetField(Field.Key,Field.Value->AsObject()->TryGetField(TEXT("value")));
				Rows->SetObjectField(Row.Key,Cells);
			}
		}
		Table->SetObjectField(TEXT("rows"),Rows);
		Table->RemoveField(TEXT("row_schema"));
		FObject Fields,Definitions;
		if (!Composition::HjsonImport::CaptureReflectedObjectRecord(Object,FieldPolicy(),Fields,Definitions,Error)) return Failed(Error,Issue);
		Table->SetObjectField(TEXT("properties"),PropertyRows(*Fields,TEXT("type"),TEXT("kind")));
		Result=Table;
		return true;
	}
};
}
void RegisterTableDrafts()
{
	AssetEdit::RegisterProvider(MakeShared<FTableProvider>(false));
	AssetEdit::RegisterProvider(MakeShared<FTableProvider>(true));
}
void UnregisterTableDrafts()
{
	AssetEdit::UnregisterProvider(TEXT("data_table"));
	AssetEdit::UnregisterProvider(TEXT("curve_table"));
}
}
