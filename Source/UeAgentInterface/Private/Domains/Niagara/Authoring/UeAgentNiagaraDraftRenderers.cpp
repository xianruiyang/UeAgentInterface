#include "Domains/Niagara/Authoring/UeAgentNiagaraDraftRenderers.h"
#include "UeAgentEditDiscovery.h"
#include "Domains/Niagara/Authoring/UeAgentNiagaraAuthoringApplyProvider.h"
#include "Domains/Niagara/UeAgentNiagaraRendererBindings.h"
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
}
void FindRendererTypes(const FJsonObject& Request,TSharedPtr<FJsonObject>& Out,const FJsonObject* Existing)
{
	FString Text;
	bool bTemplate=false;
	Request.TryGetStringField(TEXT("text"),Text);
	Request.TryGetBoolField(TEXT("template"),bTemplate);
	TArray<TSharedPtr<FJsonValue>> Rows;
	const auto& Editor=FModuleManager::LoadModuleChecked<FNiagaraEditorModule>(TEXT("NiagaraEditor"));
	for (const auto& Choice:Editor.GetRendererCreationInfos())
	{
		const FString Class=Choice.RendererClassPath.GetAssetName().ToString(), Name=Choice.DisplayName.ToString();
		if (!Name.Contains(Text) && !Class.Contains(Text)) continue;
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
void ReadDraftRenderers(const FVersionedNiagaraEmitter& Emitter,FJsonObject& Owner)
{
	const auto* Data=Emitter.GetEmitterData();
	if (!Data) return;
	auto Rows=Group(Owner,TEXT("renderers"));
	for (auto* Renderer : Data->GetRenderers())
	{
		if (!Renderer) continue;
		auto Row=Group(*Rows,Renderer->GetName());
		Row->SetStringField(TEXT("type"),Renderer->GetClass()->GetName());
		auto Bindings=Group(*Row,TEXT("bindings"));
		for (TFieldIterator<FStructProperty> It(Renderer->GetClass());It;++It)
		{
			if (It->Struct!=FNiagaraVariableAttributeBinding::StaticStruct() || !It->HasAnyPropertyFlags(CPF_Edit)) continue;
			const auto* Binding=It->ContainerPtrToValuePtr<FNiagaraVariableAttributeBinding>(Renderer);
			const auto& Parameter=Binding->GetParamMapBindableVariable();
			auto Field=Group(*Bindings,It->GetName());
			Field->SetStringField(TEXT("from"),Parameter.GetName().IsNone() ? FString() : Parameter.GetName().ToString());
			Field->SetStringField(TEXT("type"),Binding->GetType().GetName());
		}
	}
}

bool PlanRendererBinding(UObject& Asset,const FDocumentEdit& Edit,FAssetApplyRequest& Request,FIssue& Issue)
{
	const bool bSystem=Asset.IsA<UNiagaraSystem>();
	const int32 Start=bSystem ? 2 : 0;
	const auto& Key=Edit.Key;
	const bool bMember=Key.Num()==Start+2;
	if (!bMember && (Key.Num()!=Start+5 || Key[Start+2]!=TEXT("bindings") || Key.Last()!=TEXT("from")))
	{
		Issue={TEXT("niagara_renderer_field_invalid"),TEXT("Select the source of an existing renderer binding."),Key}; return false;
	}
	FVersionedNiagaraEmitter Version;
	FString EmitterName;
	if (auto* System=Cast<UNiagaraSystem>(&Asset))
	{
		EmitterName=Key[1];
		for (const auto& Handle:System->GetEmitterHandles()) if (Handle.GetName().ToString()==EmitterName) Version=Handle.GetInstance();
	}
	else if (auto* Emitter=Cast<UNiagaraEmitter>(&Asset)) Version={Emitter,Emitter->GetExposedVersion().VersionGuid};
	auto* Data=Version.GetEmitterData();
	FString Attribute;
	if (!Data || (!bMember && (!Edit.Desired || !Edit.Desired->TryGetString(Attribute))))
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
		// Attach a property intent only to the binding selected in this draft.
		auto Row=Group(*Rows,Renderer->GetName());
		Row->SetNumberField(TEXT("renderer_index"),Index);
		if (Renderer->GetName()!=Key[Start+1]) continue;
		if (bMember)
		{
			bool bDelete=!Edit.Desired;
			if (Edit.Desired && Edit.Desired->Type==EJson::Object) Edit.Desired->AsObject()->TryGetBoolField(TEXT("$delete"),bDelete);
			if (bDelete) Row->SetBoolField(TEXT("remove"),true);
			else {Issue={TEXT("niagara_renderer_binding_invalid"),TEXT("Edit a binding on the existing renderer."),Key};return false;}
			Found=true;continue;
		}
		auto* Field=FindFProperty<FStructProperty>(Renderer->GetClass(),*Key[Start+3]);
		if (!Field || Field->Struct!=FNiagaraVariableAttributeBinding::StaticStruct() || !Field->HasAnyPropertyFlags(CPF_Edit)) continue;
		auto Binding=*Field->ContainerPtrToValuePtr<FNiagaraVariableAttributeBinding>(Renderer);
		Binding.SetValue(FName(*Attribute),Version,Renderer->GetCurrentSourceMode());
		auto Change=MakeShared<FJsonObject>();
		Change->SetStringField(TEXT("property_path"),Field->GetName());
		Change->SetField(TEXT("value"),UeAgentNiagaraRendererBindings::EncodeAuthoringBinding(*Field,Binding,*Renderer));
		auto Props=Group(*Row,TEXT("properties"));
		const TArray<TSharedPtr<FJsonValue>>* Existing=nullptr;
		Props->TryGetArrayField(TEXT("properties"),Existing);
		TArray<TSharedPtr<FJsonValue>> Changes=Existing ? *Existing : TArray<TSharedPtr<FJsonValue>>();
		Changes.Add(MakeShared<FJsonValueObject>(Change)); Props->SetArrayField(TEXT("properties"),Changes);
		Found=true;
	}
	if (!Found && bMember && Edit.Desired && Edit.Desired->Type==EJson::Object)
	{
		FString Type;
		Edit.Desired->AsObject()->TryGetStringField(TEXT("type"),Type);
		const auto& Editor=FModuleManager::LoadModuleChecked<FNiagaraEditorModule>(TEXT("NiagaraEditor"));
		for (const auto& Choice:Editor.GetRendererCreationInfos())
		{
			if (Type!=Choice.RendererClassPath.GetAssetName().ToString()) continue;
			if (Edit.Desired->AsObject()->Values.Num()!=1)
			{Issue={TEXT("niagara_renderer_creation_invalid"),TEXT("Create the renderer type before binding its native fields."),Key};return false;}
			auto Added=Group(*Rows,Key[Start+1]);
			Added->SetStringField(TEXT("renderer_class"),Choice.RendererClassPath.ToString());
			Found=true;break;
		}
	}
	if (!Found) Issue={TEXT("niagara_renderer_binding_missing"),TEXT("Choose a renderer from the native menu or a binding on an existing renderer."),Key};
	return Found;
}
}
