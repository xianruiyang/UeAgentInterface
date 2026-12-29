#include "Utilities/AuthoringCore/UeAgentNativeDocumentDraft.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "AssetToolsModule.h"
#include "Core/HjsonWorkspace/UeAgentDraftServices.h"
#include "Composition/HjsonImport/UeAgentReflectedObjectRecord.h"
#include "Factories/Factory.h"
#include "IAssetTools.h"
#include "Misc/PackageName.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringReflectionDescriptors.h"
#include "Utilities/AuthoringCore/UeAgentDraftFieldRule.h"

namespace UE::UAI::AssetEdit
{
FNativeDocumentDraft::FNativeDocumentDraft(FString InType, FString InLabel, FString InFile, UClass* InClass)
	: Type(MoveTemp(InType)), Label(MoveTemp(InLabel)), File(MoveTemp(InFile)), AssetClass(InClass) {}

UFactory* FNativeDocumentDraft::Factory() const
{
	UFactory* Match = nullptr;
	for (UFactory* Candidate : HjsonWorkspace::FScopedDraftFactories::Enumerate(FAssetToolsModule::GetModule().Get()))
	{
		if (!Candidate || Candidate->GetSupportedClass() != AssetClass || !Candidate->CanCreateNew() || !Candidate->ShouldShowInNewMenu()) continue;
		if (Match) return nullptr;
		Match = Candidate;
	}
	return Match;
}
TSharedPtr<FJsonObject> FNativeDocumentDraft::CreationCandidate(const FString&) const
{
	auto* Match = Factory();
	if (!Match) return nullptr;
	auto Result = MakeShared<FJsonObject>();
	Result->SetStringField(TEXT("type"), Match->GetDisplayName().ToString());
	Result->SetStringField(TEXT("_factory"), Match->GetClass()->GetPathName());
	return Result;
}
bool FNativeDocumentDraft::MatchesCreation(const FJsonObject& Create) const
{
	FString Name;
	if (Create.HasField(TEXT("inputs")) || !Create.TryGetStringField(TEXT("type"), Name)) return false;
	const auto Match = CreationCandidate({});
	if (!Match) return false;
	const TSharedPtr<FJsonObject>* Select = nullptr;
	FString FactoryPath;
	if (Create.TryGetObjectField(TEXT("select"), Select)
		&& (!(*Select)->TryGetStringField(TEXT("factory"), FactoryPath) || FactoryPath != Match->GetStringField(TEXT("_factory")))) return false;
	return Name.Equals(Label, ESearchCase::IgnoreCase) || Name == Match->GetStringField(TEXT("type"));
}
FString FNativeDocumentDraft::ObjectPath(const FTarget& Target)
{
	return Target.Package + TEXT(".") + FPackageName::GetShortName(Target.Package);
}
TSharedPtr<IDraftDeclaration> FNativeDocumentDraft::Declare(const FTarget& Target, FIssue& Issue) const
{
	auto* Match = Factory();
	if (!Match) { Issue = {TEXT("factory_unavailable"), TEXT("The selected editor factory is unavailable.")}; return nullptr; }
	auto Result = MakeShared<FDraftFactoryDeclaration>();
	Contract::FDiagnostic Error;
	auto* Outer = Result->Scope.CreateScratchPackage(Error);
	if (Outer)
		Result->Seed = Match->FactoryCreateNew(AssetClass, Outer, FName(*FPackageName::GetShortName(Target.Package)), RF_Public | RF_Transactional, nullptr, GWarn);
	if (!Result->Seed || !Result->Scope.AdoptObjectFromScratchPackage(Result->Seed, Error))
	{
		Issue = {TEXT("factory_defaults_unavailable"), Error.IsEmpty() ? TEXT("The selected factory did not create its draft defaults.") : Error.PublicMessage};
		return nullptr;
	}
	return Result;
}
UObject* FNativeDocumentDraft::Native(const FTarget& Target, TSharedPtr<IDraftDeclaration>& Seed, FIssue& Issue) const
{
	if (Target.Create)
	{
		Seed = Declare(Target, Issue);
		return Seed ? Seed->Object() : nullptr;
	}
	auto* Result = StaticLoadObject(AssetClass, nullptr, *ObjectPath(Target));
	if (!Result) Issue = {TEXT("asset_unavailable"), TEXT("The selected native asset could not be loaded.")};
	return Result;
}
bool FNativeDocumentDraft::CaptureDocuments(const FTarget& Target, const TSet<FString>* Selected, IShardWriter& Writer, FIssue& Issue) const
{
	if (Selected && !Selected->Contains(File)) return true;
	TSharedPtr<IDraftDeclaration> Seed;
	auto* Object = Native(Target, Seed, Issue);
	TSharedPtr<FJsonObject> Document;
	return Object && Read(*Object, Target, Document, Issue) && Writer.Put(File, Document.ToSharedRef(), nullptr, Issue);
}
bool FNativeDocumentDraft::QueryWithRootProperties(const FTarget& Target, const FJsonObject& Request,
	const TArray<FString>& Key, const FJsonObject* Draft, TSharedPtr<FJsonObject>& Out, FIssue& Issue,
	const UeAgentDetailsAuthoringService::FCapturePolicy& Policy) const
{
	FString Want;
	if (Key.Num() < 3 || Key[0] != TEXT("properties") || (Key.Num()>4 && Key[3]!=TEXT("value"))
		|| !Request.TryGetStringField(TEXT("want"), Want) || Want != TEXT("rules"))
		return IDocumentProvider::Query(Target, Request, Key, Draft, Out, Issue);

	// A live field query needs the domain's filtered root properties, never the
	// animation samples, stage graph or rig hierarchy. Keep draft values local.
	FJsonObject Live;
	UObject* RuleOwner = nullptr;
	TSharedPtr<IDraftDeclaration> Seed;
	if (!Draft)
	{
		const TSharedPtr<FJsonObject>* At = nullptr;
		FString Selected;
		if (Request.TryGetObjectField(TEXT("at"), At) && (*At)->TryGetStringField(TEXT("file"), Selected)
			&& !Selected.IsEmpty() && Selected != File)
			return IDocumentProvider::Query(Target, Request, Key, Draft, Out, Issue);
		auto* Object = Native(Target, Seed, Issue);
		if (!Object || !CaptureRootProperties(*Object, Live, Policy, Issue)) return false;
		RuleOwner = Object;
		Draft = &Live;
	}
	if (!IDocumentProvider::Query(Target, Request, Key, Draft, Out, Issue)) return false;
	auto Row = Out->GetObjectField(TEXT("rule"));
	if (Key.Num() == 4 && Key[3] != TEXT("value"))
	{
		Row->SetBoolField(TEXT("editable"), false);
		return true;
	}
	const FProperty* Field = FindFProperty<FProperty>(AssetClass, FName(*Key[2]));
	if (!Field || Policy.ExcludedProperties.Contains(Field->GetFName()) || !Row->HasField(TEXT("value")))
	{
		Row->SetBoolField(TEXT("editable"), false);
		return true;
	}
	const bool bEditable = UeAgentAuthoringReflection::IsEditableDeclaration(Field, AssetClass)
		|| (Policy.AuthorizeProperty && Policy.AuthorizeProperty(Field));
	if (Key.Num() > 4)
	{
		if (const auto Root = DraftMember(Draft, Key, 3))
			if (const auto Member = NestedValueRule(*Field, Root->TryGetField(TEXT("value")), bEditable,
				{AssetClass, nullptr, RuleOwner, &Request, &Key, !RuleOwner, 0}))
				Out->SetObjectField(TEXT("rule"), Member);
		return true;
	}
	const TSharedPtr<FJsonObject>* Groups = nullptr;
	Draft->TryGetObjectField(TEXT("properties"), Groups);
	auto Rule = ReflectedFieldRule(*Field, *Row, bEditable,
		{AssetClass, Groups ? Groups->Get() : nullptr, RuleOwner, &Request, &Key, !RuleOwner});
	// Preserve the public HJSON spelling, including collisions in definition names.
	for (const TCHAR* Name : {TEXT("type"), TEXT("definition")})
		if (const auto Value = Row->TryGetField(Name)) Rule->SetField(Name, Value);
	Out->SetObjectField(TEXT("rule"), Rule);
	return true;
}

bool FNativeDocumentDraft::CaptureRootProperties(UObject& Object, FJsonObject& Document,
	const UeAgentDetailsAuthoringService::FCapturePolicy& Policy, FIssue& Issue)
{
	Contract::FDiagnostic Error;
	TSharedPtr<FJsonObject> Properties, Definitions;
	if (!Composition::HjsonImport::CaptureReflectedObjectRecord(Object, Policy, Properties, Definitions, Error))
	{
		return NativeDraftError(Issue, Error);
	}
	Document.SetObjectField(TEXT("properties"), Properties);
	return true;
}

bool FNativeDocumentDraft::CollectRootPropertyEdits(UObject& Object, const TSharedRef<FJsonObject>& Edited,
	const TArray<FDocumentEdit>& Edits, const UeAgentDetailsAuthoringService::FCapturePolicy& Policy,
	TArray<TSharedPtr<FJsonValue>>& Changes, FIssue& Issue)
{
	TSet<FString> Selected;
	for (const auto& Edit : Edits)
	{
		const auto& Key = Edit.Key;
			if (Key.IsEmpty() || Key[0] != TEXT("properties")) continue;
		if (Key.Num() < 4 || Key[3] != TEXT("value"))
		{
				Issue = {TEXT("invalid_property"),
					TEXT("Edit properties/<group>/<property>/value in the destination draft. Keep its native type and definition; do not copy another asset's field declarations."), Key};
				Issue.File = Edit.File;
			return false;
		}
		if (Selected.Contains(Key[2])) continue;
		Selected.Add(Key[2]);
		auto Path = Key;
		Path.SetNum(4);
		Contract::FDiagnostic Error;
		if (!Composition::HjsonImport::ProjectObjectFieldEdit(Object, Key[2], Key[1], ReadDraftValue(Edited, Path),
			Policy, Changes, Error))
		{
			Issue.Key = Key;
			return NativeDraftError(Issue, Error);
		}
	}
	Edited->RemoveField(TEXT("properties"));
	return true;
}

bool FNativeDocumentDraft::PrepareEdits(const FTarget& Target, const TArray<FDocumentEdit>& Edits, TUniquePtr<IPreparedWrite>& Out, FIssue& Issue) const
{
	TSharedPtr<IDraftDeclaration> Seed;
	auto* Object = Native(Target, Seed, Issue);
	TSharedPtr<FJsonObject> Document;
	if (!Object || !Read(*Object, Target, Document, Issue)) return false;
	for (const auto& Edit : Edits)
	{
		if (Edit.File != File || Edit.Key.IsEmpty())
		{
			Issue.File = Edit.File;
			Issue.Key = Edit.Key;
			Issue.Code = TEXT("invalid_document_address");
			Issue.Message = TEXT("Select a field in the native authoring document.");
			return false;
		}
		// Document starts from current native state, so omitted siblings survive.
		const bool bRemove = IsDraftRemoval(Edit.Desired) && UsesCompleteMap(Edit.Key);
		WriteDraftValue(Document, Edit.Key, bRemove ? nullptr : Edit.Desired);
	}
	// Preparation concerns the whole document. Only the provider can attribute
	// an aggregated failure to a specific edit when there are multiple changes.
	Issue.File = File;
	if (Edits.Num() == 1) Issue.Key = Edits[0].Key;
	else Issue.Key.Reset();
	if (Plan(*Object, Target, Document.ToSharedRef(), Edits, Out, Issue)) return true;
	if (Issue.File.IsEmpty()) Issue.File = File;
	return false;
}
}
