#include "BlueprintDraft.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "UeAgentEditDiscovery.h"
#include "UeAgentJsonFields.h"
#include "Animation/WidgetAnimation.h"
#include "Blueprint/WidgetTree.h"
#include "Components/PanelSlot.h"
#include "Components/PanelWidget.h"
#include "Components/Widget.h"
#include "Composition/HjsonImport/UeAgentReflectedObjectRecord.h"
#include "Core/ContentDiscovery/UeAgentDraftCandidateSelector.h"
#include "Domains/UMG/Authoring/UeAgentUmgAnimationState.h"
#include "Domains/UMG/Authoring/UeAgentUmgAuthoringState.h"
#include "Misc/ScopeExit.h"
#include "QueryOwners/UmgWidget/UeAgentUmgWidgetQueryOwner.h"
#include "WidgetBlueprint.h"
#include "UObject/Package.h"

namespace UE::UAI::BlueprintDraft
{
namespace
{
UeAgentDetailsAuthoringService::FCapturePolicy FieldsFor(const UObject& Object)
{
	UeAgentDetailsAuthoringService::FCapturePolicy Fields;
	if (Object.IsA<UWidget>()) Fields.ExcludedProperties = UeAgentUmgAuthoring::WidgetStructuralProperties();
	else Fields.ExcludedProperties = {TEXT("Content"), TEXT("Parent")};
	return Fields;
}
bool PutFields(UObject& Owner, const FObject& Row, FIssue& Issue)
{
	FObject Values, Definitions;
	Contract::FDiagnostic Cause;
	if (!Composition::HjsonImport::CaptureReflectedObjectRecord(Owner,FieldsFor(Owner),Values,Definitions,Cause)) return AssetEdit::NativeDraftError(Issue, Cause);
	Row->SetObjectField(TEXT("properties"), Values);
	return true;
}
FObject BindingRow(const FDelegateEditorBinding& Binding)
{
	auto Record = MakeShared<FJsonObject>();
	Record->SetStringField(TEXT("widget_name"),Binding.ObjectName);
	Record->SetStringField(TEXT("property_name"),Binding.PropertyName.ToString());
	if (Binding.Kind == EBindingKind::Property)
	{
		Record->SetStringField(TEXT("binding_kind"),TEXT("property_variable"));
		Record->SetStringField(TEXT("source_variable_name"),Binding.SourceProperty.ToString());
	}
	else
	{
		Record->SetStringField(TEXT("binding_kind"),TEXT("function"));
		Record->SetStringField(TEXT("function_name"),Binding.FunctionName.ToString());
	}
	return Record;
}
bool IsRemoved(const FValue& Value)
{
	bool Removed = false;
	return !Value || (Value->Type==EJson::Object && Value->AsObject()->TryGetBoolField(TEXT("$delete"),Removed) && Removed);
}
bool SetWidgetField(UObject& Object, const FObject& Record, const TArray<FString>& Path, const FValue& Value, FIssue& Issue)
{
	if (Path.Num()!=3 || Path[2]!=TEXT("value") || !Value) return Error(Issue,TEXT("widget_property_invalid"),TEXT("Select the value of an editable widget or slot property."));
	const TArray<FValue>* Prior=nullptr;
	TArray<FValue> Values;
	if (Record->TryGetArrayField(TEXT("properties"),Prior)) Values=*Prior;
	Contract::FDiagnostic Cause;
	if (!Composition::HjsonImport::ProjectObjectFieldEdit(Object,Path[1],Path[0],Value,FieldsFor(Object),Values,Cause)) return AssetEdit::NativeDraftError(Issue, Cause);
	Record->SetArrayField(TEXT("properties"),Values);
	return true;
}
bool PutNewProperties(UObject& Object, const FObject& Authored, const FObject& Record, FIssue& Issue)
{
	for (const auto& Category : Authored->Values)
	{
		const FObject* Fields=nullptr;
		if (!Category.Value->TryGetObject(Fields)) return Error(Issue,TEXT("widget_property_group_invalid"),TEXT("A property group must contain named fields."));
		for (const auto& Field : (*Fields)->Values)
		{
			const FObject* Row=nullptr;
			if (!Field.Value->TryGetObject(Row)) return Error(Issue,TEXT("widget_property_invalid"),TEXT("A property must contain its typed value."));
			if (!SetWidgetField(Object,Record,{UaiJson::Name(Category.Key),UaiJson::Name(Field.Key),TEXT("value")},(*Row)->TryGetField(TEXT("value")),Issue)) return false;
		}
	}
	return true;
}
}
bool ReadWidgets(UWidgetBlueprint& BP,const FTarget& Target,IShardWriter& Writer,FIssue& Issue)
{
	auto Document=MakeShared<FJsonObject>(), Rows=MakeShared<FJsonObject>(), Ids=MakeShared<FJsonObject>();
	TArray<UWidget*> All;
	BP.WidgetTree->GetAllWidgets(All);
	for (auto* Widget: All)
	{
		auto Row=MakeShared<FJsonObject>();
		const FString Name=Widget->GetName();
		Row->SetStringField(TEXT("name"),Name);
		Row->SetStringField(TEXT("class"),Widget->GetClass()->GetPathName());
		Row->SetBoolField(TEXT("make_variable"),Widget->bIsVariable);
		auto* Parent=Widget->GetParent();
		Row->SetStringField(TEXT("parent"),Parent ? Parent->GetName() : FString());
		if (Parent) Row->SetNumberField(TEXT("index"),Parent->GetChildIndex(Widget));
		if (!PutFields(*Widget,Row,Issue)) return false;
		if (Widget->Slot)
		{
			auto Slot=MakeShared<FJsonObject>();
			Slot->SetStringField(TEXT("class"),Widget->Slot->GetClass()->GetPathName());
			if (!PutFields(*Widget->Slot,Slot,Issue)) return false;
			Row->SetObjectField(TEXT("slot"),Slot);
		}
		Rows->SetObjectField(Name,Row);
		if (const FGuid* Id=BP.WidgetVariableNameToGuidMap.Find(Widget->GetFName())) Ids->SetStringField(Name,Id->ToString());
	}
	Document->SetObjectField(TEXT("widgets"),Rows);
	auto Bindings=MakeShared<FJsonObject>(), Animations=MakeShared<FJsonObject>();
	for (const auto& Binding:BP.Bindings)
		Bindings->SetObjectField(Binding.ObjectName+TEXT(".")+Binding.PropertyName.ToString(),BindingRow(Binding));
	for (const UWidgetAnimation* Animation:BP.Animations)
	{
		if (!Animation) continue;
		FObject Scene;
		Contract::FDiagnostic Cause;
		if (!UeAgentUmgAuthoring::TryReadAnimationState(*Animation,Target.Package,Scene,Cause)) return AssetEdit::NativeDraftError(Issue, Cause);
		Animations->SetObjectField(Animation->GetName(),Scene);
	}
	Document->SetObjectField(TEXT("bindings"),Bindings);
	Document->SetObjectField(TEXT("animations"),Animations);
	return Writer.Put(Widgets,Document,Target.Create ? nullptr : TSharedPtr<FJsonObject>(Ids),Issue);
}
bool WidgetChoices(UWidgetBlueprint& BP,const FJsonObject& Request,FObject& Out,FIssue& Issue,const FJsonObject* Draft)
{
	using namespace QueryOwners::UmgWidget;
	FUmgWidgetCandidateQueryResult Catalog;
	Contract::FDiagnostic Cause;
	if (!TryQueryUmgWidgetCandidates(BP,{},Catalog,Cause)) return AssetEdit::NativeDraftError(Issue, Cause);
	TArray<ContentDiscovery::FNameSelectionEntry> Choices;
	for (const auto& Widget:Catalog.Candidates) Choices.Add({Widget.Name,Widget.Id,Widget.SelectionFields});
	FString Search=String(Request,TEXT("text"));
	bool Template=false;Request.TryGetBoolField(TEXT("template"),Template);
	TSet<FName> Proposed;
	const FObject* Existing=nullptr;
	if (Template && Draft && Draft->TryGetObjectField(TEXT("widgets"),Existing))
		for (const auto& Pair : (*Existing)->Values)
		{
			Proposed.Add(FName(*Pair.Key));
			FString Label;
			if (Pair.Value->Type==EJson::Object && Pair.Value->AsObject()->TryGetStringField(TEXT("name"),Label))
				Proposed.Add(FName(*Label));
		}
	TArray<FValue> Result;
	for (int32 I=0;I<Catalog.Candidates.Num();++I)
	{
		const auto& Widget=Catalog.Candidates[I];
		if (!Widget.bSupported || (!Widget.Name.Contains(Search) && !Widget.Label.Contains(Search) && !Widget.ClassPath.Contains(Search))) continue;
		FObject Selector;
		if (!ContentDiscovery::DraftCandidateSelector(Choices,I,Selector,Cause)) return AssetEdit::NativeDraftError(Issue, Cause);
		FObject Item=Selector;
		if (Template)
		{
			const FString Name=AssetEdit::AvailableKey(FSoftClassPath(Widget.ClassPath).GetAssetName(),{},[&](const FString& Id)
			{
				const FName Key(*Id);
				return Proposed.Contains(Key) || BP.WidgetTree->FindWidget(Key)!=nullptr;
			});
			auto Row=MakeShared<FJsonObject>();
			Row->SetObjectField(TEXT("candidate"),Selector); Row->SetStringField(TEXT("name"),Name);
			if (UWidget* Root=BP.WidgetTree->RootWidget) Row->SetStringField(TEXT("parent"),Root->GetName());
			Item=MakeShared<FJsonObject>();
			const FObject* At=nullptr;
			Request.TryGetObjectField(TEXT("at"),At);
			AssetEdit::SetCandidateEntry(*Item,At ? *At : nullptr,Name,Row);
		}
		Result.Add(MakeShared<FJsonValueObject>(Item));
	}
	Out=MakeShared<FJsonObject>();Out->SetArrayField(TEXT("items"),Result);
	return true;
}
bool PrepareWidgetEdits(UWidgetBlueprint& BP,const TArray<FDocumentEdit>& Edits,const FObject& Extension,FIssue& Issue)
{
	for (const auto& Edit:Edits)
	{
		if (Edit.File!=Widgets) continue;
		// Native field conversion can replace the diagnostic. Attach the
		// selected widget path to the failure, not to a previous successful row.
		ON_SCOPE_EXIT
		{
			if (!Issue.Code.IsEmpty())
			{
				Issue.File = Widgets;
				if (Issue.Key.IsEmpty()) Issue.Key = Edit.Key;
			}
		};
		const auto& Key=Edit.Key;
		if (Key.Num()<2) return Error(Issue,TEXT("widget_member_required"),TEXT("Select a named widget, binding or animation."));
		const FString& Name=Key[1];
		if (Key[0]==TEXT("widgets"))
		{
			auto* Widget=BP.WidgetTree->FindWidget(FName(*Name));
			FString Id=TEXT("widget:")+Name;
			if (Widget) if (const FGuid* Bound=BP.WidgetVariableNameToGuidMap.Find(Widget->GetFName())) Id=Bound->ToString();
			auto Row=Group(Group(Group(Extension,TEXT("widget_tree")),TEXT("widgets")),Id);
			if (Key.Num()==2)
			{
				if (IsRemoved(Edit.Desired)) {Row->SetStringField(TEXT("operation"),TEXT("remove"));continue;}
				const FObject* Input=nullptr;
				if (!Edit.Desired->TryGetObject(Input)) return Error(Issue,TEXT("widget_record_required"),TEXT("A new widget requires a native class or palette candidate."));
				auto Declaration=*Input;
				if (!AssetEdit::NormalizeCandidateChoice(Declaration,Issue)) return false;
				Row->Values=Declaration->Values;
				Row->SetStringField(TEXT("operation"),Widget ? TEXT("update") : TEXT("create"));
				if (!Row->HasField(TEXT("name"))) Row->SetStringField(TEXT("name"),Name);
				const FObject* Properties=nullptr;
				if (Row->TryGetObjectField(TEXT("properties"),Properties))
				{
					FObject Authored=*Properties;
					Row->RemoveField(TEXT("properties"));
					UClass* Class=Widget ? Widget->GetClass() : FSoftClassPath(String(*Row,TEXT("class"))).TryLoadClass<UWidget>();
					if (!Class) return Error(Issue,TEXT("widget_class_required"),TEXT("Choose a native widget class to initialize its properties."));
					if (!PutNewProperties(*Class->GetDefaultObject(),Authored,Row,Issue)) return false;
				}
				continue;
			}
			if (!Widget) return Error(Issue,TEXT("widget_missing"),TEXT("The selected widget does not exist on this asset."));
			if (Key[2]==TEXT("properties") || Key[2]==TEXT("slot"))
			{
				const bool Slot=Key[2]==TEXT("slot");
				if (Slot && (!Widget->Slot || Key.Num()<4 || Key[3]!=TEXT("properties"))) return Error(Issue,TEXT("slot_native_owner"),TEXT("The parent panel determines the slot class and its editable fields."));
				TArray<FString> Field=Key;Field.RemoveAt(0,Slot ? 4 : 3);
				if (!SetWidgetField(Slot ? *static_cast<UObject*>(Widget->Slot.Get()) : *static_cast<UObject*>(Widget),Slot ? Group(Row,TEXT("slot")) : Row,Field,Edit.Desired,Issue)) return false;
			}
			else if (Key.Num()==3 && Edit.Desired) Row->SetField(Key[2],Edit.Desired);
			else return Error(Issue,TEXT("widget_field_unknown"),TEXT("Choose an editable widget field."));
		}
		else if (Key[0]==TEXT("bindings") || Key[0]==TEXT("animations"))
		{
			auto Row=Group(Group(Extension,Key[0]),Name);
			if (Key[0]==TEXT("bindings"))
			{
				for (const auto& Binding:BP.Bindings)
					if (Name==Binding.ObjectName+TEXT(".")+Binding.PropertyName.ToString() && Row->Values.IsEmpty()) Row->Values=BindingRow(Binding)->Values;
			}
			else if (Row->Values.IsEmpty())
			{
				for (const UWidgetAnimation* Anim:BP.Animations) if (Anim && Anim->GetName()==Name)
				{
					FObject Original;
					Contract::FDiagnostic Cause;
					if (!UeAgentUmgAuthoring::TryReadAnimationState(*Anim,BP.GetOutermost()->GetName(),Original,Cause)) return AssetEdit::NativeDraftError(Issue, Cause);
					Row->Values=Original->Values; break;
				}
			}
			if (Key.Num()==2)
			{
				if (IsRemoved(Edit.Desired)) Row->SetStringField(TEXT("operation"),TEXT("remove"));
				else if (Edit.Desired && Edit.Desired->Type==EJson::Object) Row->Values=Edit.Desired->AsObject()->Values;
				else return Error(Issue,TEXT("widget_entry_invalid"),TEXT("The selected entry requires native fields."));
			}
			else { TArray<FString> Field=Key;Field.RemoveAt(0,2);WriteDraftValue(Row,Field,Edit.Desired); }
		}
		else return Error(Issue,TEXT("widget_collection_unknown"),TEXT("Choose widgets, bindings or animations."));
	}
	return true;
}
}
