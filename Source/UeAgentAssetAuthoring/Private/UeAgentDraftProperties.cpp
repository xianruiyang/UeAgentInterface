#include "UeAgentDraftProperties.h"
#include "UeAgentJsonFields.h"

namespace UE::UAI::AssetEdit
{
	static TSharedPtr<FJsonValue> OwnedValue(const TSharedPtr<FJsonValue>& Value,const TCHAR* From,const TCHAR* To);
	// Only actual property records own the declaration. Native type definitions
	// are available through each field's rule instead of repeated row references.
	TSharedRef<FJsonObject> PropertyRows(const FJsonObject& Input, const TCHAR* From, const TCHAR* To)
	{
		auto Output = MakeShared<FJsonObject>();
		for (const auto& Group : Input.Values)
		{
			if (Group.Value->Type != EJson::Object) { Output->SetField(Group.Key, Group.Value); continue; }
			auto Rows = MakeShared<FJsonObject>();
			for (const auto& Field : Group.Value->AsObject()->Values)
			{
				if (Field.Value->Type != EJson::Object) { Rows->SetField(Field.Key, Field.Value); continue; }
				auto Row = MakeShared<FJsonObject>();
				for (const auto& Member : Field.Value->AsObject()->Values)
				{
					if (Member.Key == TEXT("definition") && FCString::Strcmp(To, TEXT("kind")) == 0) continue;
					Row->SetField(Member.Key == From ? FString(To) : UaiJson::Name(Member.Key),
						Member.Key == TEXT("value") ? OwnedValue(Member.Value, From, To) : Member.Value);
				}
				Rows->SetObjectField(Field.Key, Row);
			}
			Output->SetObjectField(Group.Key, Rows);
		}
		return Output;
	}

	TSharedPtr<FJsonValue> OwnedValue(const TSharedPtr<FJsonValue>& Value, const TCHAR* From, const TCHAR* To)
	{
		if (!Value) return Value;
		if (Value->Type == EJson::Array)
		{
			TArray<TSharedPtr<FJsonValue>> Items;
			for (const auto& Item : Value->AsArray()) Items.Add(OwnedValue(Item, From, To));
			return MakeShared<FJsonValueArray>(MoveTemp(Items));
		}
		const TSharedPtr<FJsonObject>* Owned = nullptr;
		const TSharedPtr<FJsonObject>* Properties = nullptr;
		if (Value->Type != EJson::Object || !Value->AsObject()->TryGetObjectField(TEXT("owned_object"), Owned)
			|| !(*Owned)->TryGetObjectField(TEXT("properties"), Properties)) return Value;
		auto Member = MakeShared<FJsonObject>(**Owned);
		Member->SetObjectField(TEXT("properties"), PropertyRows(**Properties, From, To));
		auto Result = MakeShared<FJsonObject>(*Value->AsObject());
		Result->SetObjectField(TEXT("owned_object"), Member);
		return MakeShared<FJsonValueObject>(Result);
	}

	TSharedPtr<FJsonValue> NativePropertyValue(const TSharedPtr<FJsonValue>& Value)
	{
		return OwnedValue(Value, TEXT("kind"), TEXT("type"));
	}
}
