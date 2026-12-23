#include "DomainAdapters/AssetSimple/UeAgentProfileItemLayout.h"
#include "UObject/Package.h"

namespace UE::UAI::DomainAdapters::AssetSimple
{
namespace
{
using FObject=TSharedPtr<FJsonObject>;
using FValue=TSharedPtr<FJsonValue>;
const TCHAR* References[]={TEXT("parent"),TEXT("source"),TEXT("target"),TEXT("linked_slot"),TEXT("linked_state"),TEXT("color_ref")};
FString Field(const FObject& Row,const TCHAR* Name)
{
	FString Value;
	Row->TryGetStringField(Name,Value);
	return Value;
}
FObject Copy(const FObject& Object)
{
	auto Result=MakeShared<FJsonObject>();
	Result->Values=Object->Values;
	return Result;
}
bool Invalid(AssetEdit::FIssue& Issue,const TCHAR* Message)
{
	Issue.Code=TEXT("invalid_tree_item");Issue.Message=Message;return false;
}
FObject NamedFields(const FObject& Descriptor)
{
	auto Fields=MakeShared<FJsonObject>();
	const TArray<FValue>* Rows=nullptr;
	if (Descriptor->TryGetArrayField(TEXT("properties"),Rows))
		for (const auto& Value:*Rows)
		{
			const auto Row=Value->AsObject();
			if (const auto V=Row->TryGetField(TEXT("value"))) Fields->SetField(Field(Row,TEXT("property_path")),V);
		}
	return Fields;
}
bool RestoreFields(const FObject& Fields,const FObject& Original,FObject& Result,AssetEdit::FIssue& Issue)
{
	TArray<FValue> Restored;
	TSet<FString> Known;
	for (const auto& Descriptor:Original->GetArrayField(TEXT("properties")))
	{
		auto Row=Copy(Descriptor->AsObject());
		const auto Name=Field(Row,TEXT("property_path"));
		Known.Add(Name);
		if (auto Authored=Fields->TryGetField(Name)) Row->SetField(TEXT("value"),Authored);
		Restored.Add(MakeShared<FJsonValueObject>(Row));
	}
	for (const auto& Pair:Fields->Values) if (!Known.Contains(Pair.Key)) return Invalid(Issue,TEXT("The field does not exist on this native item type."));
	Result=Copy(Original);
	Result->SetArrayField(TEXT("properties"),Restored);
	return true;
}
}
void FProfileItemLayout::Project(const FObject& State,const FObject& Previous,FObject& Document)
{
	Original=State;
	Document=Copy(State);
	Document->RemoveField(TEXT("bindable_structs"));
	const auto Items=State->GetObjectField(TEXT("items"));
	TMap<FString,FString> Prior;
	TSet<FString> Reserved;
	if (Previous) for (const auto& Row:Previous->Values) if (Items->HasField(Row.Value->AsString()))
	{ Prior.Add(Row.Value->AsString(),Row.Key);Reserved.Add(Row.Key); }
	TArray<FString> Keys;
	Items->Values.GetKeys(Keys);
	Keys.Sort([&](const FString& A,const FString& B){
		const auto Left=Items->GetObjectField(A),Right=Items->GetObjectField(B);
		const int32 OrderA=Left->GetIntegerField(TEXT("index")),OrderB=Right->GetIntegerField(TEXT("index"));
		return OrderA==OrderB ? A<B : OrderA<OrderB;
	});
	for (const auto& Id:Keys)
	{
		const auto Row=Items->GetObjectField(Id);
		FString Alias=Prior.FindRef(Id);
		if (Alias.IsEmpty())
		{
			Alias=(Id==TEXT("root") || Id==TEXT("parameters") || Id==TEXT("schema_settings") || Id==TEXT("editor_settings")) ? Id : Field(Row,TEXT("label"));
			if (Alias.IsEmpty() || Alias==TEXT("None")) Alias=Field(Row,TEXT("kind"));
			const auto Base=Alias;
			for (int32 Suffix=2;Reserved.Contains(Alias);++Suffix) Alias=Base+TEXT("#")+LexToString(Suffix);
		}
		Reserved.Add(Alias);
		PublicById.Add(Id,Alias);Bindings->SetStringField(Alias,Id);
	}
	auto Published=MakeShared<FJsonObject>();
	for (const auto& Id:Keys)
	{
		const auto Row=Copy(Items->GetObjectField(Id));
		for (const TCHAR* Machine:{TEXT("id"),TEXT("native_id"),TEXT("binding_state"),TEXT("source_path_state"),TEXT("target_path_state")}) Row->RemoveField(Machine);
		if (Field(Row,TEXT("kind"))==TEXT("behavior")) Row->RemoveField(TEXT("object_name"));
		for (const auto* Ref:References) if (const auto* Alias=PublicById.Find(Field(Row,Ref))) Row->SetStringField(Ref,*Alias);
		const FObject* Descriptor=nullptr;
		if (Row->TryGetObjectField(TEXT("properties"),Descriptor)) Row->SetObjectField(TEXT("properties"),NamedFields(*Descriptor));
		Published->SetObjectField(PublicById.FindChecked(Id),Row);
	}
	Document->SetObjectField(TEXT("items"),Published);
}
bool FProfileItemLayout::ToNative(const FObject& Document,FValue& Native,AssetEdit::FIssue& Issue)
{
	const FObject* Authored=nullptr;
	if (!Document || !Document->TryGetObjectField(TEXT("items"),Authored)) return Invalid(Issue,TEXT("The tree requires a named items collection."));
	const auto Existing=Original->GetObjectField(TEXT("items"));
	auto Result=Copy(Original);
	auto Items=MakeShared<FJsonObject>();
	for (const auto& FieldValue:Document->Values) if (FieldValue.Key!=TEXT("items")) Result->SetField(FieldValue.Key,FieldValue.Value);
	for (const auto& Pair:(*Authored)->Values)
	{
		const FObject* Row=nullptr;
		if (!Pair.Value->TryGetObject(Row)) return Invalid(Issue,TEXT("A tree item requires a named declaration."));
		if (!Bindings->HasField(Pair.Key))
		{
			const auto Kind=Field(*Row,TEXT("kind"));
			const auto Id=FGuid::NewGuid().ToString(EGuidFormats::DigitsWithHyphensLower);
			Bindings->SetStringField(Pair.Key,Kind==TEXT("color") ? TEXT("color:")+Id : Id);
		}
	}
	for (const auto& Pair:(*Authored)->Values)
	{
		const auto Source=Pair.Value->AsObject();
		const auto Kind=Field(Source,TEXT("kind"));
		auto Id=Bindings->GetStringField(Pair.Key);
		const FObject* Before=nullptr;
		Existing->TryGetObjectField(Id,Before);
		auto Row=Before ? Copy(*Before) : MakeShared<FJsonObject>();
		for (const auto& Val:Source->Values) if (Val.Key!=TEXT("properties")) Row->SetField(Val.Key,Val.Value);
		for (const auto* Ref:References)
		{
			const auto Alias=Field(Source,Ref);
			if (!Alias.IsEmpty())
			{
				FString Target;
				if (!Bindings->TryGetStringField(Alias,Target)) return Invalid(Issue,TEXT("An item reference does not resolve in this tree."));
				Row->SetStringField(Ref,Target);
			}
		}
		if (Kind==TEXT("behavior"))
		{
			Id=TEXT("behavior:")+Field(Row,TEXT("parent"))+TEXT(":")+LexToString(Row->GetIntegerField(TEXT("index")));
			if (!Before) Row->SetStringField(TEXT("object_name"),Field(Row,TEXT("class_path")).IsEmpty() ? FString() : MakeUniqueObjectName(GetTransientPackage(),UObject::StaticClass(),TEXT("Behavior")).ToString());
		}
		if (Kind==TEXT("binding") && !Before) Id=TEXT("binding:")+Field(Row,TEXT("target"))+TEXT(":" )+Field(Row,TEXT("target_path"));
		Row->SetStringField(TEXT("id"),Id);
		Bindings->SetStringField(Pair.Key,Id);
		const FObject* Fields=nullptr;
		if (Source->TryGetObjectField(TEXT("properties"),Fields))
		{
			const FObject* Descriptor=nullptr;
			FObject Restored;
			if (!Before || !(*Before)->TryGetObjectField(TEXT("properties"),Descriptor))
			{ if (!(*Fields)->Values.IsEmpty()) return Invalid(Issue,TEXT("Save the native item to expose its concrete properties.")); }
			else if (!RestoreFields(*Fields,*Descriptor,Restored,Issue)) return false;
			else Row->SetObjectField(TEXT("properties"),Restored);
		}
		Items->SetObjectField(Id,Row);
	}
	Result->SetObjectField(TEXT("items"),Items);
	Native=MakeShared<FJsonValueObject>(Result);
	return true;
}
}
