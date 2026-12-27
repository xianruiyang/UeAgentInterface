#include "MaterialDraft.h"
#include "UeAgentJsonFields.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "Composition/GraphCompound/UeAgentCompileReadback.h"
#include "Composition/HjsonImport/UeAgentReflectedObjectRecord.h"
#include "Domains/Material/Authoring/UeAgentMaterialAuthoringApplyProvider.h"
#include "Domains/Material/Authoring/UeAgentMaterialAuthoringDescriptors.h"
#include "Domains/Material/Authoring/UeAgentMaterialAuthoringRegistration.h"
#include "Domains/Material/Authoring/UeAgentMaterialAuthoringState.h"
#include "Domains/Material/Authoring/UeAgentMaterialInstanceAuthoring.h"
#include "Factories/MaterialFactoryNew.h"
#include "Factories/MaterialFunctionFactoryNew.h"
#include "Factories/MaterialFunctionMaterialLayerFactory.h"
#include "Factories/MaterialFunctionMaterialLayerBlendFactory.h"
#include "Factories/MaterialInstanceConstantFactoryNew.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Misc/PackageName.h"
#include "Modules/ModuleManager.h"
#include "UeAgentDraftProperties.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringNativeDefaults.h"
#include "Utilities/AuthoringCore/UeAgentDraftFactoryDeclaration.h"
#include "UObject/Package.h"

namespace UE::UAI::MaterialDraft
{
using namespace UeAgentMaterialAuthoring;
bool Fail(FIssue& Issue,const FString& Code,const FString& Message)
{Issue.Code=Code;Issue.Message=Message;return false;}
FString Field(const FJsonObject& Object,const TCHAR* Name)
{FString Text;Object.TryGetStringField(Name,Text);return Text;}
namespace
{
FString OperationKind(const FString& Type)
{return Type==TEXT("material_layer") || Type==TEXT("material_layer_blend") ? TEXT("material_function") : Type;}
FString ParentInput(const FTarget& Target)
{
	const FObject* Inputs=nullptr;
	return Target.Create && Target.Create->TryGetObjectField(TEXT("inputs"),Inputs) ? Field(**Inputs,TEXT("parent")) : FString();
}
UeAgentDetailsAuthoringService::FCapturePolicy Policy(UObject& Object)
{
	UeAgentDetailsAuthoringService::FCapturePolicy P;
	if (auto* E=Cast<UMaterialExpression>(&Object))
	{
		const auto Native=ExpressionPropertyPolicy(*E);
		P.ExcludedProperties=Native.ExcludedProperties;P.AuthorizeProperty=Native.Limits.AuthorizeProperty;
		P.ExcludedProperties.Append({TEXT("MaterialExpressionEditorX"),TEXT("MaterialExpressionEditorY"),TEXT("ExpressionGUID"),TEXT("Id")});
	}
	if (Object.IsA<UMaterialInstanceConstant>())
		P.ExcludedProperties={TEXT("ScalarParameterValues"),TEXT("VectorParameterValues"),TEXT("DoubleVectorParameterValues"),
			TEXT("TextureParameterValues"),TEXT("TextureCollectionParameterValues"),TEXT("RuntimeVirtualTextureParameterValues"),
			TEXT("SparseVolumeTextureParameterValues"),TEXT("FontParameterValues"),TEXT("StaticParameters")};
	return P;
}
}
UObject* Native(const FTarget& Target,const FString& Kind,UeAgentAuthoringNativeDefaults::FScratchScope& Scratch,FIssue& Issue)
{
	Contract::FDiagnostic Error;
	if (!RegisterAuthoring(Error)) {AssetEdit::NativeDraftError(Issue, Error);return nullptr;}
	if (!Target.Create)
	{
		auto* Object=LoadObject<UObject>(nullptr,*(Target.Package+TEXT(".")+FPackageName::GetShortName(Target.Package)));
		if (Object && GetAssetKind(Object)==OperationKind(Kind)) return Object;
		Fail(Issue,TEXT("material_unavailable"),TEXT("The material asset is unavailable."));return nullptr;
	}
	const auto Parent=ParentInput(Target);
	if (Kind==TEXT("material_instance") && Parent.IsEmpty())
	{Fail(Issue,TEXT("missing_creation_input"),TEXT("Choose the parent material in create.inputs.parent."));return nullptr;}
	auto* P=Scratch.CreateScratchPackage(Error);
	auto* Object=P ? CreateFactorySeed(OperationKind(Kind),P,NAME_None,RF_Transactional,Error,Kind,Parent) : nullptr;
	if (!Object || !Scratch.AdoptObjectFromScratchPackage(Object,Error)) {AssetEdit::NativeDraftError(Issue, Error);return nullptr;}
	return Object;
}
bool CaptureFields(UObject& Owner,FObject& Out,FIssue& Issue)
{
	FObject Values,Definitions;Contract::FDiagnostic Error;
	if (!Composition::HjsonImport::CaptureReflectedObjectRecord(Owner,Policy(Owner),Values,Definitions,Error))
		return AssetEdit::NativeDraftError(Issue, Error);
	Out=PropertyRows(*Values,TEXT("type"),TEXT("kind"));return true;
}
bool ProjectField(UObject& Owner,const FDocumentEdit& Edit,int32 Index,TArray<FValue>& Out,FIssue& Issue)
{
	if (Edit.Key.Num()!=Index+4 || Edit.Key.Last()!=TEXT("value")) return Fail(Issue,TEXT("invalid_field"),TEXT("Choose an editable property value."));
	Contract::FDiagnostic Error;
	TArray<FValue> Changes;
	if (!Composition::HjsonImport::ProjectObjectFieldEdit(Owner,Edit.Key[Index+2],Edit.Key[Index+1],Edit.Desired,Policy(Owner),Changes,Error))
		return AssetEdit::NativeDraftError(Issue, Error);
	Out.Append(MoveTemp(Changes));return true;
}
bool ProjectLayerEdit(const FDocumentEdit& Edit,int32 PathLength,FValue& Stack,FIssue& Issue)
{
	// The document differ returns the changed array under the stack, not
	// necessarily the entire stack. Preserve its sibling override and metadata.
	if (Edit.Key.Num()==PathLength)
	{
		Stack=Edit.Desired;
		return true;
	}
	if (!Stack || Stack->Type!=EJson::Object || Edit.Key.Num()!=PathLength+1
		|| !Stack->AsObject()->HasField(Edit.Key.Last()))
		return Fail(Issue,TEXT("invalid_layer_location"),TEXT("Edit the declared material layer collection or its override."));
	const auto Updated=MakeShared<FJsonObject>(*Stack->AsObject());
	Updated->SetField(Edit.Key.Last(),Edit.Desired);
	Stack=MakeShared<FJsonValueObject>(Updated);
	return true;
}
bool CaptureEntry(UObject& Object,FObject& Out,FIssue& Issue)
{
	Out=MakeShared<FJsonObject>();FObject Fields;
	if (!CaptureFields(Object,Fields,Issue)) return false;
	Out->SetObjectField(TEXT("properties"),Fields);
	auto* Instance=Cast<UMaterialInstanceConstant>(&Object);
	if (!Instance) {Out->SetStringField(TEXT("graph"),Graph);return true;}
	TArray<FValue> Parameters;
	Contract::FDiagnostic Error;
	if (!CaptureInstanceParameters(*Instance,Parameters,Error)) return AssetEdit::NativeDraftError(Issue, Error);
	auto Rows=MakeShared<FJsonObject>();
	for (const auto& V:Parameters)
	{
		auto Row=V->AsObject();const FString Name=Field(*Row,TEXT("parameter_name")),Association=Field(*Row,TEXT("association"));
		FString Key=Name;
		if (Association!=TEXT("global")) Key+=TEXT(" ")+Association+TEXT(" ")+FString::FromInt(Row->GetIntegerField(TEXT("parameter_index")));
		if (Rows->HasField(Key)) Key+=TEXT(" ")+Field(*Row,TEXT("parameter_kind"));
		Rows->SetObjectField(Key,Row);
	}
	Out->SetObjectField(TEXT("parameters"),Rows);FValue Layers;
	if (!CaptureInstanceLayers(*Instance,Layers,Error)) return AssetEdit::NativeDraftError(Issue, Error);
	if (Layers) Out->SetField(TEXT("layers"),Layers);
	return true;
}
namespace
{
// Native value decoding runs after the new expressions have been assigned ids.
// Recover the public field only from the failing expression and its actual row.
void LocateNewField(const FObject& Ids,const TArray<FDocumentEdit>& Edits,const Contract::FDiagnostic& Failure,FIssue& Issue)
{
	if (!Ids) return;
	for (const auto* Cause=&Failure;Cause;Cause=Cause->PublicCause.Get())
	{
		if (Cause->SubjectId.IsEmpty() || Cause->PropertyPath.IsEmpty()) continue;
		for (const auto& Edit:Edits)
		{
			if (Edit.File!=Graph || Edit.Key.Num()!=2 || !Edit.Desired || Edit.Desired->Type!=EJson::Object ||
				Field(*Ids,*Edit.Key[1])!=Cause->SubjectId) continue;
			const FObject* Groups=nullptr;
			if (!Edit.Desired->AsObject()->TryGetObjectField(TEXT("properties"),Groups)) continue;
			for (const auto& Group:(*Groups)->Values)
			{
				if (Group.Value->Type!=EJson::Object || !Group.Value->AsObject()->HasField(Cause->PropertyPath)) continue;
				Issue.File=Edit.File;
				Issue.Key={TEXT("nodes"),Edit.Key[1],TEXT("properties"),UaiJson::Name(Group.Key),Cause->PropertyPath,TEXT("value")};
				return;
			}
		}
	}
}

class FWrite final : public IPreparedWrite
{
public:
	FAssetApplyRequest Request;
	FObject Expressions;
	FWriteResult Commit() override
	{
		Request.bPreflightOnly=false;FAssetApplyResult Result;FWriteResult Out;
		if (!ApplyAsset(Request,Result))
		{
			Out.State=Result.bRollbackSucceeded ? TEXT("restored") :
				(Result.bRollbackAttempted || Result.Diagnostic.MutationStarted.Get(false)) ? TEXT("unknown") : TEXT("not_started");
			AssetEdit::NativeDraftError(Out.Issue,Result.Diagnostic);
			return Out;
		}
		Out.State=TEXT("saved");Out.bSaved=true;
		if (Request.bCompile) Out.Readback=UeAgentCompileReadback::AfterBatch(Request.AssetPath);
		FString Preview = RefreshPublishedGraph(Result.Asset);
		if (!Preview.IsEmpty())
		{
			Out.Readback = [Read = MoveTemp(Out.Readback), Status = MoveTemp(Preview)]()
			{
				TSharedPtr<FJsonObject> Details = Read ? Read() : nullptr;
				if (!Details) Details = MakeShared<FJsonObject>();
				Details->SetStringField(TEXT("editor_preview"), Status);
				return Details;
			};
		}
		if (Result.Asset) Out.PackageIdentity=Result.Asset->GetOutermost()->GetPersistentGuid();
		if (Expressions) Out.DocumentBindings.Add(Graph,Expressions);
		return Out;
	}
};
}
bool PrepareMaterial(const FString& Kind,const FTarget& Target,const TArray<FDocumentEdit>& Edits,TUniquePtr<IPreparedWrite>& Out,FIssue& Issue)
{
	UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
	auto* Owner=Native(Target,Kind,Scratch,Issue);if (!Owner) return false;
	auto Write=MakeUnique<FWrite>();auto& R=Write->Request;
	R.Operation=Target.Create ? UeAgentApplyInputContract::EOperation::Create : UeAgentApplyInputContract::EOperation::Update;
	R.AssetPath=Target.Package;R.AssetKind=OperationKind(Kind);R.bSave=true;R.bPreflightOnly=true;
	R.GraphContext.Policy=EGraphApplyPolicy::PreserveExisting;
	if (Target.Create) {R.CreationKind=Kind;R.CreationParent=ParentInput(Target);}
	if (Edits.ContainsByPredicate([](const FDocumentEdit& E){return E.File==Graph;}))
	{
		FGraph State;
		if (!State.Capture(*Owner,Target,false,Issue) || !State.Prepare(*Owner,Edits,R.Graph,Issue)) return false;
		R.GraphContext=MoveTemp(State.Context);
		Write->Expressions=State.Ids;
	}
	FObject EntryState;TMap<FString,FObject> ChangedParameters;
	for (const auto& E:Edits) if (E.File!=Graph)
	{
		Issue.File=E.File;Issue.Key=E.Key;
		if (E.File!=Entry || E.Key.IsEmpty()) return Fail(Issue,TEXT("invalid_material_location"),TEXT("Choose a material document field."));
		if (E.Key[0]==TEXT("properties")) {if (!ProjectField(*Owner,E,0,R.Properties,Issue)) return false;}
		else if (E.Key[0]==TEXT("parameters") && E.Key.Num()==3 && (E.Key[2]==TEXT("authored_override") || E.Key[2]==TEXT("value")))
		{
			if (!EntryState && !CaptureEntry(*Owner,EntryState,Issue)) return false;
			const FObject* Row=nullptr;if (!EntryState->GetObjectField(TEXT("parameters"))->TryGetObjectField(E.Key[1],Row))
				return Fail(Issue,TEXT("parameter_missing"),TEXT("Select a parameter declared by this material instance."));
			(*Row)->SetField(E.Key[2],E.Desired);ChangedParameters.Add(E.Key[1],*Row);
		}
		else if (E.Key[0]==TEXT("layers"))
		{
			if (!EntryState && !CaptureEntry(*Owner,EntryState,Issue)) return false;
			if (!R.InstanceLayers) R.InstanceLayers=EntryState->TryGetField(TEXT("layers"));
			if (!ProjectLayerEdit(E,1,R.InstanceLayers,Issue)) return false;
		}
		else return Fail(Issue,TEXT("immutable_material_field"),TEXT("Choose a native property, layer collection or parameter override."));
	}
	for (const auto& P:ChangedParameters) R.InstanceParameters.Add(MakeShared<FJsonValueObject>(P.Value));
	FAssetApplyResult Checked;
	if (!ApplyAsset(R,Checked))
	{
		// The native batch may reject any field. The previous loop's last edit
		// is not evidence for its location.
		if (Edits.Num() != 1) { Issue.File.Reset(); Issue.Key.Reset(); }
		LocateNewField(Write->Expressions,Edits,Checked.Diagnostic,Issue);
		return AssetEdit::NativeDraftError(Issue, Checked.Diagnostic);
	}
	Out=MoveTemp(Write);return true;
}
class FProvider final : public IDocumentProvider
{
	FString Kind,English;
	UFactory* Factory;
public:
	FProvider(FString K,FString Label,UFactory* F):Kind(MoveTemp(K)),English(MoveTemp(Label)),Factory(F){}
	FString TypeId() const override{return Kind;}
	const TCHAR* ShardedEntry() const override{return Entry;}
	TArray<FDocumentCollection> Collections() const override
	{
		if (Kind==TEXT("material_instance"))
			return {{Entry,{TEXT("parameters")},TEXT("parameter"),false,TEXT("parameter_name")},
				FDocumentCollection::Properties(Entry)};
		return {{Graph,{TEXT("nodes")},TEXT("node"),true,TEXT("name")},
			FDocumentCollection::Properties(Entry),
			FDocumentCollection::Properties(Graph,{TEXT("nodes"),TEXT("*"),TEXT("properties")})};
	}
	bool Supports(const UClass& Class) const override{return &Class==Factory->GetSupportedClass();}
	void RefreshSourcePackages(FTarget& T) const override
	{
		if (T.Create || Kind!=TEXT("material_instance")) return;
		UeAgentAuthoringNativeDefaults::FScratchScope Scratch;FIssue Issue;
		auto* Instance=Cast<UMaterialInstanceConstant>(Native(T,Kind,Scratch,Issue));
		if (!Instance) return;
		TMap<FString,FIoHash> Sources;
		for (UMaterialInterface* Current=Instance;Current;)
		{
			const auto Package=Current->GetOutermost()->GetName();
			if (Sources.Contains(Package)) break;
			Sources.Add(Package,T.SourcePackages.FindRef(Package));
			auto* ParentOwner=Cast<UMaterialInstance>(Current);
			Current=ParentOwner ? ParentOwner->Parent.Get() : nullptr;
		}
		T.SourcePackages=MoveTemp(Sources);
	}
	bool ChangesSince(const FTarget& T,const FString& Directory,const TSet<FString>& Packages,TArray<FDocumentEdit>& Edits,FIssue& Issue) const override
	{
		if (Kind==TEXT("material_instance") && !Packages.IsEmpty()) Edits.Add({Entry,{}});
		return IDocumentProvider::ChangesSince(T,Directory,Packages,Edits,Issue);
	}
	TSharedPtr<IDraftDeclaration> Declare(const FTarget& T,FIssue& I) const override
	{auto D=MakeShared<FDraftFactoryDeclaration>();D->Seed=Native(T,Kind,D->Scope,I);return D->Seed ? TSharedPtr<IDraftDeclaration>(D) : nullptr;}
	FObject CreationCandidate(const FString&) const override
	{auto C=MakeShared<FJsonObject>();C->SetStringField(TEXT("type"),Factory->GetDisplayName().ToString());C->SetStringField(TEXT("_factory"),Factory->GetClass()->GetPathName());return C;}
	bool MatchesCreation(const FJsonObject& C) const override
	{
		const FObject* S=nullptr;if (C.TryGetObjectField(TEXT("select"),S) && Field(**S,TEXT("factory"))!=Factory->GetClass()->GetPathName()) return false;
		auto T=Field(C,TEXT("type"));return T==Factory->GetDisplayName().ToString() || T.Equals(English,ESearchCase::IgnoreCase);
	}
	TArray<FValue> CreationInputs() const override
	{
		if (Kind!=TEXT("material_instance")) return {};
		auto Need=MakeShared<FJsonObject>();Need->SetArrayField(TEXT("key"),{MakeShared<FJsonValueString>(TEXT("inputs")),MakeShared<FJsonValueString>(TEXT("parent"))});
		Need->SetStringField(TEXT("type"),TEXT("MaterialInterface"));Need->SetStringField(TEXT("reason"),TEXT("Choose the instance parent material."));
		return {MakeShared<FJsonValueObject>(Need)};
	}
	bool CaptureDocuments(const FTarget& T,const TSet<FString>* Selection,IShardWriter& Writer,FIssue& Issue) const override
	{
		UeAgentAuthoringNativeDefaults::FScratchScope Scratch;auto* Owner=Native(T,Kind,Scratch,Issue);if (!Owner) return false;
		if (!Selection || Selection->Contains(Entry))
		{FObject Doc;if (!CaptureEntry(*Owner,Doc,Issue) || !Writer.Put(Entry,Doc.ToSharedRef(),nullptr,Issue)) return false;}
		if (Kind!=TEXT("material_instance") && (!Selection || Selection->Contains(Graph)))
		{FGraph G;if (!G.Capture(*Owner,T,true,Issue) || !Writer.Put(Graph,G.Doc.ToSharedRef(),T.Create ? nullptr : G.Ids,Issue)) return false;}
		if (!T.Create) Writer.TrackPackage(T.Package);return true;
	}
	bool PrepareEdits(const FTarget& T,const TArray<FDocumentEdit>& Edits,TUniquePtr<IPreparedWrite>& Out,FIssue& Issue) const override
	{return PrepareMaterial(Kind,T,Edits,Out,Issue);}
	bool Query(const FTarget& T,const FJsonObject& R,const TArray<FString>& K,const FJsonObject* D,FObject& Out,FIssue& I) const override
	{return QueryMaterial(Kind,T,R,K,D,Out,I);}
};
class FMaterialModule final : public IModuleInterface
{
	void StartupModule() override
	{
		RegisterProvider(MakeShared<FProvider>(TEXT("material"),TEXT("Material"),GetMutableDefault<UMaterialFactoryNew>()));
		RegisterProvider(MakeShared<FProvider>(TEXT("material_function"),TEXT("Material Function"),GetMutableDefault<UMaterialFunctionFactoryNew>()));
		RegisterProvider(MakeShared<FProvider>(TEXT("material_layer"),TEXT("Material Layer"),GetMutableDefault<UMaterialFunctionMaterialLayerFactory>()));
		RegisterProvider(MakeShared<FProvider>(TEXT("material_layer_blend"),TEXT("Material Layer Blend"),GetMutableDefault<UMaterialFunctionMaterialLayerBlendFactory>()));
		RegisterProvider(MakeShared<FProvider>(TEXT("material_instance"),TEXT("Material Instance"),GetMutableDefault<UMaterialInstanceConstantFactoryNew>()));
	}
	void ShutdownModule() override
	{for (const TCHAR* K:{TEXT("material"),TEXT("material_function"),TEXT("material_layer"),TEXT("material_layer_blend"),TEXT("material_instance")}) UnregisterProvider(K);}
};
}
IMPLEMENT_MODULE(UE::UAI::MaterialDraft::FMaterialModule,UeAgentAssetMaterial)
