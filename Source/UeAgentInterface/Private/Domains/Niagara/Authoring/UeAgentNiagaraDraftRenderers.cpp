#include "Domains/Niagara/Authoring/UeAgentNiagaraDraftRenderers.h"
#include "UeAgentAssetSearchText.h"
#include "UeAgentEditDiscovery.h"
#include "Core/ContentDiscovery/PaletteSearch/UeAgentPaletteSearchNaming.h"
#include "Utilities/AuthoringCore/UeAgentDraftFieldRule.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "Composition/HjsonImport/UeAgentReflectedObjectRecord.h"
#include "Domains/Niagara/Authoring/UeAgentNiagaraAuthoringApplyProvider.h"
#include "UObject/SoftObjectPath.h"
#include "UeAgentJsonFields.h"
#include "NiagaraEmitter.h"
#include "NiagaraEmitterHandle.h"
#include "NiagaraEditorModule.h"
#include "Modules/ModuleManager.h"
#include "NiagaraRendererProperties.h"
#include "NiagaraSystem.h"
#include "UObject/UnrealType.h"

namespace UeAgentNiagaraAuthoring
{
using namespace UE::UAI::AssetEdit;
namespace
{
using FObject=TSharedPtr<FJsonObject>;
FObject Group(FJsonObject& Parent,const FString& Name)
{
	const FObject* Existing=nullptr;
	if (Parent.TryGetObjectField(Name,Existing)) return *Existing;
	auto Value=MakeShared<FJsonObject>();
	Parent.SetObjectField(Name,Value);
	return Value;
}

// Direct object slots belong to the shared property codec. Binding structs
// have their own validated source/namespace model and are never projected twice.
UeAgentDetailsAuthoringService::FCapturePolicy RendererSlots()
{
	UeAgentDetailsAuthoringService::FCapturePolicy Policy;
	Policy.IncludeProperty=[](const FProperty* Field,const void*,const UObject*)
	{
		return CastField<FObjectPropertyBase>(Field) && !Field->HasAnyPropertyFlags(CPF_InstancedReference | CPF_ContainsInstancedReference);
	};
	return Policy;
}

FVersionedNiagaraEmitter RendererOwner(UObject& Asset,const TArray<FString>& Key)
{
	if (auto* Emitter=Cast<UNiagaraEmitter>(&Asset)) return {Emitter,Emitter->GetExposedVersion().VersionGuid};
	if (auto* System=Cast<UNiagaraSystem>(&Asset))
		for (const auto& Handle:System->GetEmitterHandles())
			if (Handle.GetName().ToString()==Key[1]) return Handle.GetInstance();
	return {};
}

void AppendRendererField(FJsonObject& Row,const TSharedPtr<FJsonValue>& Change)
{
	auto Props=Group(Row,TEXT("properties"));
	TArray<TSharedPtr<FJsonValue>>* Changes=nullptr;
	if (const auto Values=Props->TryGetField(TEXT("properties")); Values && Values->TryGetArray(Changes))
		Changes->Add(Change);
	else Props->SetArrayField(TEXT("properties"),{Change});
}

bool AddRendererSlots(FJsonObject& Row,const UObject& Renderer,const TSharedPtr<FJsonObject>& Spec,FIssue& Issue)
{
	// Input uses the grouped public form only. Never accept an internal descriptor payload here.
	if (!Spec->HasField(TEXT("properties"))) return true;
	const FObject* Groups=nullptr;
	if (!Spec->TryGetObjectField(TEXT("properties"),Groups) || (*Groups)->HasTypedField<EJson::String>(TEXT("schema")) ||
		(*Groups)->HasTypedField<EJson::Array>(TEXT("properties")))
	{
		Issue.Code=TEXT("invalid_property");
		Issue.Message=TEXT("Set properties.<group>.<field>.value on the renderer.");
		return false;
	}
	FObject Document;
	UE::UAI::Contract::FDiagnostic Error;
	if (!UE::UAI::Composition::HjsonImport::ReadObjectFieldEdits(Renderer,Spec,RendererSlots(),Document,Error))
		return NativeDraftError(Issue,Error);
	if (Document) Row.SetObjectField(TEXT("properties"),Document);
	return true;
}

// Keep the authored source until the native renderer has its final source mode.
bool AddBinding(FJsonObject& Row, UClass* RendererClass, const FString& Name, const FString& Attribute)
{
	auto* Field = RendererClass ? FindFProperty<FStructProperty>(RendererClass, *Name) : nullptr;
	if (!Field || Field->Struct != FNiagaraVariableAttributeBinding::StaticStruct() || !Field->HasAnyPropertyFlags(CPF_Edit)) return false;
	auto Change = MakeShared<FJsonObject>();
	Change->SetStringField(TEXT("property_path"), Field->GetName());
	Change->SetStringField(TEXT("value"), Attribute);
	AppendRendererField(Row,MakeShared<FJsonValueObject>(Change));
	return true;
}
}
void FindRendererTypes(const FJsonObject& Request,TSharedPtr<FJsonObject>& Out,const FJsonObject* Existing)
{
	FString Text;
	bool bTemplate=false;
	Request.TryGetStringField(TEXT("text"),Text);
	Request.TryGetBoolField(TEXT("template"),bTemplate);
	const UE::UAI::FAssetSearchText SearchText(Text);
	TArray<TSharedPtr<FJsonValue>> Rows;
	const auto& Editor=FModuleManager::LoadModuleChecked<FNiagaraEditorModule>(TEXT("NiagaraEditor"));
	for (const auto& Choice:Editor.GetRendererCreationInfos())
	{
		const FString Class=Choice.RendererClassPath.GetAssetName().ToString(), Name=Choice.DisplayName.ToString();
		if (!SearchText.MatchesAny({Name, Class, UeAgentPaletteSearch::MenuNameFromText(Choice.DisplayName)})) continue;
		auto Row=MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("name"),Name);
		if (bTemplate)
		{
			FString Stem=Class;
			Stem.RemoveFromStart(TEXT("Niagara"));Stem.RemoveFromEnd(TEXT("Properties"));
			const auto NameKey=AvailableKey(Stem,{},[&](const FString& Id){return Existing && Existing->HasField(Id);});
			auto Renderer=MakeShared<FJsonObject>();
			Renderer->SetStringField(TEXT("type"),Class);
			const FObject* At=nullptr;
			Request.TryGetObjectField(TEXT("at"),At);
			SetCandidateEntry(*Row,At ? *At : nullptr,NameKey,Renderer);
		}
		Rows.Add(MakeShared<FJsonValueObject>(Row));
	}
	Out=MakeShared<FJsonObject>();Out->SetArrayField(TEXT("items"),MoveTemp(Rows));
}
static void ReadBindings(UNiagaraRendererProperties& Renderer,FJsonObject& Row)
{
	auto Bindings=Group(Row,TEXT("bindings"));
	for (TFieldIterator<FStructProperty> It(Renderer.GetClass());It;++It)
	{
		if (It->Struct!=FNiagaraVariableAttributeBinding::StaticStruct() || !It->HasAnyPropertyFlags(CPF_Edit)) continue;
		const auto* Binding=It->ContainerPtrToValuePtr<FNiagaraVariableAttributeBinding>(&Renderer);
		const auto& Parameter=Binding->GetParamMapBindableVariable();
		auto Field=Group(*Bindings,It->GetName());
		Field->SetStringField(TEXT("from"),Parameter.GetName().IsNone() ? FString() : Parameter.GetName().ToString());
		Field->SetStringField(TEXT("type"),Binding->GetType().GetName());
	}
}
bool DescribeRenderer(UObject& Asset,const FJsonObject& Request,const TArray<FString>& Key,int32 Depth,
	const FJsonObject* Draft,FObject& Out,FIssue& Issue)
{
	FString Source;
	Request.TryGetStringField(TEXT("source"),Source);
	const auto Member=Source==TEXT("ue") ? nullptr : DraftMember(Draft,Key,Depth);
	const auto* Data=RendererOwner(Asset,Key).GetEmitterData();
	UNiagaraRendererProperties* Native=nullptr;
	if (Data)
		for (auto* Item:Data->GetRenderers())
			if (Item && Item->GetName()==Key[Depth-1]) { Native=Item; break; }
	FString Type;
	if (!Native && Member && Member->TryGetStringField(TEXT("type"),Type))
	{
		const auto& Editor=FModuleManager::LoadModuleChecked<FNiagaraEditorModule>(TEXT("NiagaraEditor"));
		for (const auto& Choice:Editor.GetRendererCreationInfos())
		{
			if (Type!=Choice.RendererClassPath.GetAssetName().ToString()) continue;
			UClass* Class=FSoftClassPath(Choice.RendererClassPath.ToString()).TryLoadClass<UNiagaraRendererProperties>();
			if (Class && !Class->HasAnyClassFlags(CLASS_Abstract))
				Native=NewObject<UNiagaraRendererProperties>(GetTransientPackage(),Class,NAME_None,RF_Transient);
			break;
		}
	}
	if (!Native)
	{
		Issue={TEXT("niagara_renderer_binding_missing"),TEXT("Select a native renderer type."),Key};return false;
	}
	const bool bFields=Key.Num()==Depth || Key[Depth]==TEXT("properties");
	if (bFields && !DescribeMemberProperties(*Native,RendererSlots(),Request,Key,Depth,Out,Issue,Member ? Draft : nullptr)) return false;
	if (bFields && Key.Num()>Depth) return true;
	if (!Out) Out=MakeShared<FJsonObject>();
	auto Rule=Group(*Out,TEXT("rule"));
	Rule->SetStringField(TEXT("write"),TEXT("Keep type. Set properties.<group>.<field>.value for asset slots, bindings.<field>.from for particle attributes. Binding types are read-only."));
	ReadBindings(*Native,*Rule);
	const FObject *Bindings=nullptr,*Existing=nullptr;
	Rule->TryGetObjectField(TEXT("bindings"),Bindings);
	if (Member && Member->TryGetObjectField(TEXT("bindings"),Existing)) for (const auto& Pair:(*Existing)->Values)
	{
		const FObject *Row=nullptr, *Field=nullptr;
		if (Pair.Value->TryGetObject(Row) && (*Bindings)->TryGetObjectField(UaiJson::Name(Pair.Key),Field))
			if (auto From=(*Row)->TryGetField(TEXT("from"))) (*Field)->SetField(TEXT("from"),From);
	}
	if (Key.IsValidIndex(Depth+1))
	{
		const FObject* Row=nullptr;
		if (!(*Bindings)->TryGetObjectField(Key[Depth+1],Row))
		{
			Issue={TEXT("niagara_renderer_binding_missing"),TEXT("Choose an editable binding."),Key};return false;
		}
		auto Selected=*Row;
		Rule->RemoveField(TEXT("bindings"));
		Rule->SetObjectField(TEXT("binding"),Selected);
	}
	return true;
}

bool ReadDraftRenderers(const FVersionedNiagaraEmitter& Emitter,FJsonObject& Owner,FIssue& Issue)
{
	const auto* Data=Emitter.GetEmitterData();
	if (!Data) return true;
	auto Rows=Group(Owner,TEXT("renderers"));
	for (auto* Renderer : Data->GetRenderers())
	{
		if (!Renderer) continue;
		auto Row=Group(*Rows,Renderer->GetName());
		Row->SetStringField(TEXT("type"),Renderer->GetClass()->GetName());
		ReadBindings(*Renderer,*Row);
		FObject Slots,Definitions;
		UE::UAI::Contract::FDiagnostic Error;
		if (!UE::UAI::Composition::HjsonImport::CaptureReflectedObjectRecord(*Renderer,RendererSlots(),Slots,Definitions,Error))
			return NativeDraftError(Issue,Error);
		if (Slots && Slots->Values.Num()) Row->SetObjectField(TEXT("properties"),Slots);
	}
	return true;
}

bool PlanRendererEdit(UObject& Asset,const FDocumentEdit& Edit,FAssetApplyRequest& Request,FIssue& Issue)
{
	const bool bSystem=Asset.IsA<UNiagaraSystem>();
	const int32 Start=bSystem ? 2 : 0;
	const auto& Key=Edit.Key;
	const bool bMember=Key.Num()==Start+2;
	const bool bSlot=Key.Num()==Start+6 && Key[Start+2]==TEXT("properties") && Key.Last()==TEXT("value");
	if (!bMember && !bSlot && (Key.Num()!=Start+5 || Key[Start+2]!=TEXT("bindings") || Key.Last()!=TEXT("from")))
	{
		Issue={TEXT("niagara_renderer_field_invalid"),TEXT("Select a renderer property value or binding source."),Key}; return false;
	}
	const FString EmitterName=bSystem ? Key[1] : FString();
	const auto Version=RendererOwner(Asset,Key);
	auto* Data=Version.GetEmitterData();
	FString Attribute;
	if (!Data || (!bMember && !bSlot && (!Edit.Desired || !Edit.Desired->TryGetString(Attribute))))
	{
		Issue={TEXT("niagara_renderer_binding_invalid"),TEXT("Choose a Niagara attribute on the selected emitter."),Key}; return false;
	}
	if (!Request.Emitters) Request.Emitters=MakeShared<FJsonObject>();
	auto Owner=Group(*Request.Emitters,bSystem ? EmitterName : TEXT("Definition"));
	auto Selector=Group(*Owner,TEXT("target"));
	if (bSystem) Selector->SetStringField(TEXT("emitter_name"),EmitterName);
	auto Rows=Group(*Owner,TEXT("renderers"));
	bool Found=false;
	const auto& Renderers=Data->GetRenderers();
	for (int32 Index=0; Index<Renderers.Num(); ++Index)
	{
		auto* Renderer=Renderers[Index];
		if (!Renderer) continue;
		// The native renderer transaction accepts complete collection membership.
		// Only changed fields contribute property intents.
		auto Row=Group(*Rows,Renderer->GetName());
		Row->SetNumberField(TEXT("renderer_index"),Index);
		if (Renderer->GetName()!=Key[Start+1]) continue;
		if (bMember)
		{
			bool bDelete=!Edit.Desired;
			if (Edit.Desired && Edit.Desired->Type==EJson::Object) Edit.Desired->AsObject()->TryGetBoolField(TEXT("$delete"),bDelete);
			if (bDelete) Row->SetBoolField(TEXT("remove"),true);
			else {Issue={TEXT("niagara_renderer_binding_invalid"),TEXT("Edit a property or binding on the existing renderer."),Key};return false;}
			Found=true;continue;
		}
		if (bSlot)
		{
			UE::UAI::Contract::FDiagnostic Error;
			TArray<TSharedPtr<FJsonValue>> Descriptors;
			if (!UE::UAI::Composition::HjsonImport::ProjectObjectFieldEdit(*Renderer,Key[Start+4],Key[Start+3],Edit.Desired,RendererSlots(),Descriptors,Error))
				return NativeDraftError(Issue,Error);
			for (const auto& Change:Descriptors) AppendRendererField(*Row,Change);
			Found=true;
		}
		else Found = AddBinding(*Row, Renderer->GetClass(), Key[Start+3], Attribute);
	}
	if (!Found && bMember && Edit.Desired && Edit.Desired->Type==EJson::Object)
	{
		FString Type;
		Edit.Desired->AsObject()->TryGetStringField(TEXT("type"),Type);
		const auto& Editor=FModuleManager::LoadModuleChecked<FNiagaraEditorModule>(TEXT("NiagaraEditor"));
		for (const auto& Choice:Editor.GetRendererCreationInfos())
		{
			if (Type!=Choice.RendererClassPath.GetAssetName().ToString()) continue;
			const auto Spec = Edit.Desired->AsObject();
			const FObject* Bindings = nullptr;
			if ((Spec->HasField(TEXT("bindings")) && !Spec->TryGetObjectField(TEXT("bindings"), Bindings)) ||
				Spec->Values.Num() != 1 + (Bindings ? 1 : 0) + (Spec->HasField(TEXT("properties")) ? 1 : 0))
			{
				Issue={TEXT("niagara_renderer_creation_invalid"),TEXT("Use type with optional properties.<group>.<field>.value and bindings.<field>.from."),Key};return false;
			}
			auto Added = Group(*Rows, Key[Start+1]);
			Added->SetStringField(TEXT("renderer_class"), Choice.RendererClassPath.ToString());
			UClass* RendererClass = FSoftClassPath(Choice.RendererClassPath.ToString()).TryLoadClass<UNiagaraRendererProperties>();
			if (!RendererClass || RendererClass->HasAnyClassFlags(CLASS_Abstract)) break;
			if (Spec->HasField(TEXT("properties")))
			{
				auto* Preview=NewObject<UNiagaraRendererProperties>(GetTransientPackage(),RendererClass,NAME_None,RF_Transient);
				if (!AddRendererSlots(*Added,*Preview,Spec,Issue)) return false;
			}
			if (Bindings)
			{
				for (const auto& Pair : (*Bindings)->Values)
				{
					const FObject* Source = nullptr;
					if (!Pair.Value->TryGetObject(Source) || !(*Source)->HasTypedField<EJson::String>(TEXT("from")) ||
						(*Source)->Values.Num() != ((*Source)->HasTypedField<EJson::String>(TEXT("type")) ? 2 : 1) ||
						!AddBinding(*Added, RendererClass, UaiJson::Name(Pair.Key), (*Source)->GetStringField(TEXT("from"))))
					{
						Issue={TEXT("niagara_renderer_binding_invalid"),TEXT("Choose an editable binding and set its from attribute."),Key};
						Issue.Key.Append({TEXT("bindings"), UaiJson::Name(Pair.Key), TEXT("from")});
						return false;
					}
				}
			}
			Found=true;break;
		}
	}
	if (!Found) Issue={TEXT("niagara_renderer_binding_missing"),TEXT("Choose a renderer from the native menu or a binding on an existing renderer."),Key};
	return Found;
}
}
