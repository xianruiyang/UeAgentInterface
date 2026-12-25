#include "DomainAdapters/ModelingGeometry/UeAgentModelingSolidPatch.h"
#include "UeAgentJsonFields.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

namespace UE::UAI::DomainAdapters::ModelingGeometry::Solid
{
	namespace
	{
		using FValue = TSharedPtr<FJsonValue>;
		FString ElementId(const FValue& Value)
		{
			FString Id;
			if (Value && Value->Type == EJson::Object) Value->AsObject()->TryGetStringField(TEXT("id"), Id);
			return Id;
		}

		bool ApplyAt(FValue& Current, const TArray<FString>& Keys, int32 Depth,
			const FString& Op, const FValue& Value, FString& Error)
		{
			if (Depth == Keys.Num())
			{
				if (Op == TEXT("remove")) { Current.Reset(); return true; }
				if (!Value) { Error = TEXT("Missing value for edit operation."); return false; }
				if (Op == TEXT("set")) { Current = Value; return true; }
				if (!Current || Current->Type != EJson::Array)
				{ Error = TEXT("append and order require an array target."); return false; }
				TArray<FValue> Items = Current->AsArray();
				if (Op == TEXT("append"))
				{
					Items.Add(Value);
				}
				else if (Op == TEXT("order") && Value->Type == EJson::Array)
				{
					TMap<FString, FValue> ById;
					for (const FValue& Item : Items) ById.Add(ElementId(Item), Item);
					if (ById.Num() != Items.Num() || ById.Contains(FString()) || Value->AsArray().Num() != Items.Num())
					{ Error = TEXT("order needs every unique element ID once."); return false; }
					Items.Reset();
					for (const FValue& Item : Value->AsArray())
					{
						FString Id;
						FValue Found;
						if (!Item || !Item->TryGetString(Id) || !ById.RemoveAndCopyValue(Id, Found))
						{ Error = TEXT("Unknown or duplicate ID in order."); return false; }
						Items.Add(Found);
					}
				}
				else { Error = TEXT("Expected set, remove, append, or order with an ID array."); return false; }
				Current = MakeShared<FJsonValueArray>(MoveTemp(Items));
				return true;
			}
			const FString& Key = Keys[Depth];
			if (Current && Current->Type == EJson::Object)
			{
				const TSharedPtr<FJsonObject>& Obj = Current->AsObject();
				FValue Child = UaiJson::FindRef(Obj->Values, Key);
				if (!Child && !(Depth + 1 == Keys.Num() && Op == TEXT("set")))
				{ Error = TEXT("Missing field: ") + Key; return false; }
				if (!ApplyAt(Child, Keys, Depth + 1, Op, Value, Error)) return false;
				if (Child) Obj->SetField(Key, Child); else Obj->RemoveField(Key);
				return true;
			}
			if (Current && Current->Type == EJson::Array)
			{
				TArray<FValue> Items = Current->AsArray();
				const int32 Index = Items.IndexOfByPredicate([&](const FValue& Item){ return ElementId(Item) == Key; });
				if (Index != INDEX_NONE)
				{
					if (!ApplyAt(Items[Index], Keys, Depth + 1, Op, Value, Error)) return false;
					if (!Items[Index]) Items.RemoveAt(Index);
					Current = MakeShared<FJsonValueArray>(MoveTemp(Items));
					return true;
				}
			}
			Error = TEXT("Path has no object field or named array element: ") + Key;
			return false;
		}
	}

	bool ApplyRecipeEdits(const TSharedPtr<FJsonObject>& Recipe,
		const TArray<TSharedPtr<FJsonValue>>& Changes, FString& Error)
	{
		FValue Root = MakeShared<FJsonValueObject>(Recipe);
		for (int32 Index = 0; Index < Changes.Num(); ++Index)
		{
			const FValue& Change = Changes[Index];
			FString Path, Op;
			if (!Change || Change->Type != EJson::Object ||
				!Change->AsObject()->TryGetStringField(TEXT("path"), Path) ||
				!Change->AsObject()->TryGetStringField(TEXT("op"), Op) || !Path.StartsWith(TEXT("/")) || Path.Len() < 2)
			{ Error = FString::Printf(TEXT("changes[%d] requires op and a non-root /path."), Index); return false; }
			TArray<FString> Keys;
			Path.Mid(1).ParseIntoArray(Keys, TEXT("/"), false);
			for (FString& Key : Keys)
			{
				Key.ReplaceInline(TEXT("~1"), TEXT("/"));
				Key.ReplaceInline(TEXT("~0"), TEXT("~"));
				if (Key.IsEmpty()) { Error = TEXT("Empty path component in ") + Path; return false; }
			}
			if (!ApplyAt(Root, Keys, 0, Op, UaiJson::FindRef(Change->AsObject()->Values, TEXT("value")), Error))
			{ Error = Path + TEXT(": ") + Error; return false; }
		}
		return true;
	}
}
