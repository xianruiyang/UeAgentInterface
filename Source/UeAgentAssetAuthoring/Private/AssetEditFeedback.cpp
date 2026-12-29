#include "AssetEditFeedback.h"

#include "AssetEditDraft.h"
#include "UeAgentJsonFields.h"

namespace UE::UAI::AssetEdit
{
	namespace Feedback
	{
		using FValue = TSharedPtr<FJsonValue>;

		bool ContainsPath(const TArray<FString>& Parent, const TArray<FString>& Path)
		{
			if (Parent.Num() > Path.Num()) return false;
			for (int32 Index = 0; Index < Parent.Num(); ++Index)
				if (Parent[Index] != Path[Index]) return false;
			return true;
		}

		// Compare the opened and freshly captured native bindings. Similar names,
		// matching row counts and authored values cannot establish identity.
		using FObject = TSharedPtr<FJsonObject>;
		bool CollectIds(const FJsonObject& Nodes, const FObject& Bindings, TMap<FString,FGuid>& Out)
		{
			if (!Bindings) return false;
			TSet<FGuid> Seen;
			for (const auto& Pair : Nodes.Values)
			{
				const FString& Key = UaiJson::Name(Pair.Key);
				FString Id;
				FGuid Guid;
				if (!Bindings->TryGetStringField(Key, Id) || !FGuid::Parse(Id, Guid) ||
					!Guid.IsValid() || Seen.Contains(Guid)) return false;
				Seen.Add(Guid);
				Out.Add(Key, Guid);
			}
			return true;
		}

		FObject GraphReceipt(const FEditedDocument& Before, const FDocumentEdit& After)
		{
			const FObject* Opening = nullptr;
			if (!Before.Opened || !Before.Opened->TryGetObjectField(TEXT("nodes"), Opening) ||
				!Before.Bindings || !After.Bindings || !After.Current || After.Current->Type != EJson::Object) return {};
			const FObject Nodes = After.Current->AsObject();
			int32 Links = 0;
			for (const auto& Pair : Nodes->Values)
			{
				const FObject* Inputs = nullptr;
				if (Pair.Value->Type != EJson::Object || !Pair.Value->AsObject()->TryGetObjectField(TEXT("inputs"), Inputs)) return {};
				for (const auto& Input : (*Inputs)->Values)
				{
					if (Input.Value->Type != EJson::Object) return {};
					const FValue From = Input.Value->AsObject()->TryGetField(TEXT("from"));
					if (!From) continue;
					if (From->Type == EJson::Array) Links += From->AsArray().Num();
					else if (From->Type == EJson::Object) ++Links;
					else return {};
				}
			}
			auto Result = MakeShared<FJsonObject>();
			Result->SetNumberField(TEXT("nodes"), Nodes->Values.Num());
			Result->SetNumberField(TEXT("links"), Links);
			// A synthetic output or a missing/duplicate GUID makes a whole-graph
			// identity claim unsafe. Counts remain useful independently.
			TMap<FString,FGuid> OldIds, NewIds;
			if (!Before.bNew && CollectIds(**Opening, Before.Bindings, OldIds) &&
				CollectIds(*Nodes, After.Bindings, NewIds))
				Result->SetBoolField(TEXT("same_ids"), OldIds.OrderIndependentCompareEqual(NewIds));
			return Result;
		}

		// Include small scalars, never mirror an entire asset, graph, image or long text in a receipt.
		void Describe(FJsonObject& Row, const FString& Field, const FValue& Value)
		{
			if (!Value || Row.HasField(Field) || Row.HasField(Field + TEXT("_type"))) return;
			if (Value->Type == EJson::Object) Row.SetStringField(Field + TEXT("_type"), TEXT("object"));
			else if (Value->Type == EJson::Array) Row.SetStringField(Field + TEXT("_type"), TEXT("array"));
			else if (Value->Type == EJson::String && Value->AsString().Len() > 96)
				Row.SetStringField(Field + TEXT("_type"), TEXT("string"));
			else Row.SetField(Field, Value);
		}
	}

	void FEditFeedback::Select(const FString& File, const TArray<FString>& Key)
	{
		++Count;
		if (Samples.Num() < 3) Samples.Add({File, Key});
	}

	void FEditFeedback::Observe(const TArray<FDocumentEdit>& Native, const TMap<FString,FEditedDocument>& Openings)
	{
		for (const auto& Value : Native)
		{
			if (Value.Key.Num() != 1 || Value.Key[0] != TEXT("nodes") ||
				!Samples.ContainsByPredicate([&](const auto& S) { return S.File == Value.File; })) continue;
			const auto* Doc = Openings.Find(Value.File);
			if (Doc)
				if (auto Report = Feedback::GraphReceipt(*Doc, Value))
				{
					if (!Graphs) Graphs = MakeShared<FJsonObject>();
					Graphs->SetObjectField(Value.File, Report);
				}
		}
		for (auto& Sample : Samples)
		{
			// Resolve a key once from the native object that was actually
			// written. Chaining title changes would mix up swaps and cycles.
			for (const auto& Published : PublishedKeys)
			{
				if (Published.File!=Sample.File || Sample.Key.Num()<=Published.Collection.Num()
					|| !Feedback::ContainsPath(Published.Collection,Sample.Key)) continue;
				auto& Key=Sample.Key[Published.Collection.Num()];
				if (const auto* Actual=Published.Changes.Find(Key)) Key=*Actual;
				break;
			}
			const FDocumentEdit* Best = nullptr;
			for (const auto& Value : Native)
				if (Value.File == Sample.File && Value.Current &&
					(!Best || Value.Key.Num() > Best->Key.Num()) && Feedback::ContainsPath(Value.Key, Sample.Key))
					Best = &Value;
			if (!Best) continue;
			if (Best->Key.Num() == Sample.Key.Num()) Sample.Actual = Best->Current;
			else if (Best->Current->Type == EJson::Object)
			{
				auto Tail = Sample.Key;
				Tail.RemoveAt(0, Best->Key.Num(), EAllowShrinking::No);
				Sample.Actual = ReadDraftValue(Best->Current->AsObject(), Tail);
			}
			else continue;
			Sample.bObserved = true;
		}
	}

	void FEditFeedback::Observe(const TSharedPtr<FJsonObject>& Native)
	{
		for (auto& Sample : Samples)
		{
			Sample.Actual = ReadDraftValue(Native, Sample.Key);
			Sample.bObserved = Native.IsValid();
		}
	}

	void FEditFeedback::Append(FJsonObject& Row, bool bPreview) const
	{
		if (!Count) return;
		Row.SetNumberField(TEXT("edits"), Count);
		if (Graphs && !bPreview) Row.SetObjectField(TEXT("graphs"), Graphs);
		if (!PublishedKeys.IsEmpty() && !bPreview)
		{
			TArray<Feedback::FValue> Changes;
			for (const auto& Published : PublishedKeys)
			{
				auto Item=MakeShared<FJsonObject>();
				Item->SetStringField(TEXT("file"),Published.File);
				TArray<Feedback::FValue> Path;
				for (const auto& Part : Published.Collection) Path.Add(MakeShared<FJsonValueString>(Part));
				Item->SetArrayField(TEXT("key"),MoveTemp(Path));
				auto Names=MakeShared<FJsonObject>();
				for (const auto& Pair : Published.Changes) Names->SetStringField(Pair.Key,Pair.Value);
				Item->SetObjectField(TEXT("keys"),Names);
				Changes.Add(MakeShared<FJsonValueObject>(Item));
			}
			Row.SetArrayField(TEXT("key_changes"),MoveTemp(Changes));
		}
		TArray<Feedback::FValue> Items;
		for (const auto& Sample : Samples)
		{
			if (!Sample.bObserved) continue;
			auto Item = MakeShared<FJsonObject>();
			Item->SetStringField(TEXT("file"), bPreview ? TEXT("preview/") + Sample.File : Sample.File);
			TArray<Feedback::FValue> Path;
			for (const auto& Part : Sample.Key) Path.Add(MakeShared<FJsonValueString>(Part));
			Item->SetArrayField(TEXT("key"), MoveTemp(Path));
			if (Sample.Actual) Feedback::Describe(*Item, TEXT("value"), Sample.Actual);
			else Item->SetBoolField(TEXT("absent"), true);
			Items.Add(MakeShared<FJsonValueObject>(Item));
		}
		if (!Items.IsEmpty()) Row.SetArrayField(TEXT("observed"), MoveTemp(Items));
	}

	void DescribeInvalidField(FIssue& Issue, const TSharedPtr<FJsonValue>& Supplied,
		const TSharedPtr<FJsonValue>& Expected)
	{
		if (!Issue.ConstraintEvidence) Issue.ConstraintEvidence = MakeShared<FJsonObject>();
		Feedback::Describe(*Issue.ConstraintEvidence, TEXT("actual"), Supplied);
		Feedback::Describe(*Issue.ConstraintEvidence, TEXT("expected"), Expected);
	}

	void DescribeUnknownName(FIssue& Issue, const FJsonObject& Owner)
	{
		const FString& Given = Issue.Key.Last();
		DescribeInvalidField(Issue, MakeShared<FJsonValueString>(Given));
		TArray<FString> Names;
		for (const auto& Pair : Owner.Values)
		{
			const FString& Name = UaiJson::Name(Pair.Key);
			if (Name.Equals(Given, ESearchCase::IgnoreCase))
			{
				Names = {Name};
				break;
			}
			if (Names.Num() < 4 && (Name.Contains(Given) || Given.Contains(Name))) Names.Add(Name);
		}
		if (Names.IsEmpty() && Owner.Values.Num() <= 4) UaiJson::GetKeys(Owner.Values, Names);
		if (Names.IsEmpty()) return;
		Names.Sort();
		TArray<Feedback::FValue> Choices;
		for (const auto& Name : Names) Choices.Add(MakeShared<FJsonValueString>(Name));
		Issue.ConstraintEvidence->SetArrayField(TEXT("choices"), MoveTemp(Choices));
	}

	void LocateEditError(FIssue& Issue, const TArray<FDocumentEdit>& Edits)
	{
		if (!Issue.Root.IsEmpty() || Issue.bPreparationIncomplete) return;
		// Never assign a multi-edit failure to whichever edit happened to be first.
		const FDocumentEdit* Only = nullptr;
		FString File;
		bool bAmbiguous = false;
		for (const auto& Edit : Edits)
		{
			if (!Issue.File.IsEmpty() && Issue.File != Edit.File) continue;
			if (!Feedback::ContainsPath(Issue.Key, Edit.Key) && !Feedback::ContainsPath(Edit.Key, Issue.Key)) continue;
			if (!File.IsEmpty() && File != Edit.File) return;
			File = Edit.File;
			if (Only) bAmbiguous = true;
			Only = &Edit;
		}
		if (!Only) return;
		Issue.File = File;
		if (bAmbiguous) return;
		if (Issue.Key.IsEmpty() && (Issue.Code.StartsWith(TEXT("invalid_")) || Issue.Code.StartsWith(TEXT("unknown_")) ||
			Issue.Code.StartsWith(TEXT("expected_"))))
			Issue.Key = Only->Key;
		if (!Issue.Key.IsEmpty() && Issue.Key == Only->Key && !Issue.Desired)
			DescribeInvalidField(Issue, Only->Desired);
	}

	void AppendRemedy(const FIssue& Issue, FJsonObject& Row)
	{
		if (Row.HasField(TEXT("fix"))) return;
		const FString& Code = Issue.Code;
		const TCHAR* Fix = nullptr;
		if (Code == TEXT("immutable_field")) Fix = TEXT("Restore the declaration. Edit its value only.");
		else if (Code == TEXT("read_only_field")) Fix = TEXT("Remove the edit to this read-only value.");
		else if (Code == TEXT("unknown_field") || Code == TEXT("unknown_category") ||
			Code == TEXT("field_not_found") || Code == TEXT("location_not_found"))
			Fix = TEXT("Use the exact key from asset.find on the parent.");
		else if (Code == TEXT("value_conflict") || Code == TEXT("order_conflict"))
			Fix = TEXT("Compare opened, current and desired. Resolve this path before applying again.");
		else if (Code == TEXT("invalid_selection") || Code == TEXT("invalid_candidate"))
			Fix = TEXT("Request addable with template=true at this owner. Reuse its selection.");
		else if (Code == TEXT("hjson_object_separator_expected"))
			Fix = TEXT("Separate adjacent fields with a comma or a line break.");
		else if (Code == TEXT("invalid_field") || Code == TEXT("invalid_value") || Code == TEXT("invalid_type") ||
			Code.StartsWith(TEXT("expected_")))
			Fix = TEXT("Check want=rules at this field. Correct the value in the draft.");
		if (Fix) Row.SetStringField(TEXT("fix"), Fix);
	}
}
