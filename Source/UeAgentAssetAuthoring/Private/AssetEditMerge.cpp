#include "AssetEditMerge.h"
#include "Misc/Paths.h"

namespace UE::UAI::AssetEdit
{
	bool SameDocumentValue(const FJsonValue& A, const FJsonValue& B)
	{
		if (&A == &B) return true;
		// The merge must see a type edit (e.g. a quoted numeric string) before
		// native validation. UE's variant comparison can coerce unlike kinds.
		if (A.Type != B.Type) return false;
		if (A.Type == EJson::Object)
		{
			const auto& Left = A.AsObject();
			const auto& Right = B.AsObject();
			if (Left == Right) return true;
			if (!Left || !Right || Left->Values.Num() != Right->Values.Num()) return false;
			for (const auto& Member : Left->Values)
			{
				const auto* Other = Right->Values.Find(Member.Key);
				if (!Other || !SameDocumentValue(Member.Value, *Other)) return false;
			}
			return true;
		}
		if (A.Type == EJson::Array)
		{
			const auto& Left = A.AsArray();
			const auto& Right = B.AsArray();
			if (Left.Num() != Right.Num()) return false;
			for (int32 I = 0; I < Left.Num(); ++I)
				if (!SameDocumentValue(Left[I], Right[I])) return false;
			return true;
		}
		if (A.Type == EJson::Number)
		{
			double X, Y;
			if (!A.TryGetNumber(X) || !B.TryGetNumber(Y))
				return A.PreferStringRepresentation() && B.PreferStringRepresentation() && A.AsString() == B.AsString();
			if (X != Y) return false;
			// Neighbouring int64 tokens can map to the very same double.
			if (FMath::Abs(X) < 9007199254740992.0 || (!A.PreferStringRepresentation() && !B.PreferStringRepresentation())) return true;
			const auto Literal = [](const FJsonValue& Value, double Number)
			{
				return Value.PreferStringRepresentation() ? Value.AsString() : FString::Printf(TEXT("%.0f"), Number);
			};
			return Literal(A, X) == Literal(B, Y);
		}
		return FJsonValue::CompareEqual(A, B);
	}

	namespace
	{
		using FValue = TSharedPtr<FJsonValue>;

		FValue Get(const FJsonObject* O, const FString& Key) { return O ? O->TryGetField(Key) : nullptr; }
		const FJsonObject* Object(const FValue& V) { return V && V->Type == EJson::Object ? V->AsObject().Get() : nullptr; }

		FString MemberKey(const FValue& Value)
		{
			const auto* Item = Object(Value);
			const TSharedPtr<FJsonObject>* Owned = nullptr;
			FString Key;
			if (Item && Item->TryGetObjectField(TEXT("owned_object"),Owned)) (*Owned)->TryGetStringField(TEXT("instance"),Key);
			return Key;
		}

		FValue Member(const TArray<FValue>& Items, const FString& Key)
		{
			const auto* Found = Items.FindByPredicate([&](const FValue& Item){ return MemberKey(Item) == Key; });
			return Found ? *Found : nullptr;
		}

		const TArray<FValue>* ArrayValue(const FValue& Row)
		{
			const auto* O = Object(Row);
			const TArray<FValue>* Values = nullptr;
			return O && O->TryGetArrayField(TEXT("value"),Values) ? Values : nullptr;
		}

		TSharedPtr<FJsonObject> CopyGroups(const FJsonObject& Object)
		{
			auto Copy = MakeShared<FJsonObject>(Object);
			for (const auto& G : Object.Values)
				if (G.Value->Type == EJson::Object) Copy->SetObjectField(G.Key, MakeShared<FJsonObject>(*G.Value->AsObject()));
			return Copy;
		}

		void Put(FJsonObject& Document, const FString& Group, const FString& Name, const FValue& Value)
		{
			const TSharedPtr<FJsonObject>* Existing = nullptr;
			if (!Document.TryGetObjectField(Group, Existing))
			{
				if (!Value) return;
				Document.SetObjectField(Group, MakeShared<FJsonObject>());
				Document.TryGetObjectField(Group, Existing);
			}
			if (Value) (*Existing)->SetField(Name, Value);
			else (*Existing)->RemoveField(Name);
			if ((*Existing)->Values.IsEmpty()) Document.RemoveField(Group);
		}

		bool Resolved(const FJsonObject* Request, const FDraft& Draft, const TArray<FString>& Key, const FValue& Current)
		{
			const TArray<FValue>* Entries = nullptr;
			if (!Request || !Request->TryGetArrayField(TEXT("resolve"), Entries)) return false;
			for (const auto& Entry : *Entries)
			{
				const auto* Choice = Object(Entry);
				const TSharedPtr<FJsonObject>* At = nullptr;
				FString Dir, File;
				const TArray<FValue>* Parts = nullptr;
				if (Choice && Choice->TryGetObjectField(TEXT("at"),At) && (*At)->TryGetStringField(TEXT("root"),Dir) &&
					FPaths::IsSamePath(Dir,Draft.Directory) && (*At)->TryGetStringField(TEXT("file"),File) && File == Draft.MergeFile &&
					(*At)->TryGetArrayField(TEXT("key"),Parts) && Parts->Num() == Key.Num() && SameDocumentValue(Choice->TryGetField(TEXT("current")),Current))
				{
					bool bMatches = true;
					for (int32 I=0; I<Key.Num(); ++I)
					{
						const auto& P = (*Parts)[I];
						bMatches &= P->Type == EJson::String ? P->AsString() == Key[I] :
							P->Type == EJson::Number && P->AsNumber() >= 0 && P->AsNumber() <= MAX_int32 &&
							int32(P->AsNumber()) == P->AsNumber() && FString::FromInt(int32(P->AsNumber())) == Key[I];
					}
					if (bMatches) return true;
				}
			}
			return false;
		}

		FValue Reconcile(const FDraft& Draft, const FJsonObject* Request, const FValue& Opened, const FValue& Current,
			const FValue& Desired, TArray<FString>& Key, TArray<FIssue>& Issues)
		{
			if (!Desired || SameDocumentValue(Desired, Opened) || SameDocumentValue(Desired,Current)) return Current;
			if (Resolved(Request,Draft,Key,Current)) return Desired;
			if (Opened && Current && Opened->Type == EJson::Array && Current->Type == EJson::Array && Desired->Type == EJson::Array &&
				!Opened->AsArray().IsEmpty() && !Desired->AsArray().IsEmpty() && !MemberKey(Opened->AsArray()[0]).IsEmpty())
			{
				const auto& Before = Opened->AsArray();
				const auto& Now = Current->AsArray();
				TArray<FValue> Merged = Now;
				TArray<FString> OldOrder, DesiredOrder, NativeOrder;
				for (const auto& Entry : Before) OldOrder.Add(MemberKey(Entry));
				for (const auto& Entry : Now) if (OldOrder.Contains(MemberKey(Entry))) NativeOrder.Add(MemberKey(Entry));
				for (int32 Index = 0; Index < Desired->AsArray().Num(); ++Index)
				{
					const auto& Entry = Desired->AsArray()[Index];
					const auto* E = Object(Entry);
					bool bDelete = false;
					if (E) E->TryGetBoolField(TEXT("$delete"),bDelete);
					FString Id = MemberKey(Entry);
					if (bDelete && Id.IsEmpty() && Before.IsValidIndex(Index)) Id = MemberKey(Before[Index]);
					if (Id.IsEmpty()) { Merged.Add(Entry); continue; }
					const auto Old = Member(Before,Id), Native = Member(Now,Id);
					if (!Old) { Merged.Add(Entry); continue; } // The native validator handles unbound instance names.
					const int32 At = Merged.IndexOfByPredicate([&](const FValue& I){ return MemberKey(I) == Id; });
					Key.Add(FString::FromInt(Index));
					if (bDelete && (!Native || SameDocumentValue(Old,Native))) { if (At != INDEX_NONE) Merged.RemoveAt(At); }
					else
					{
						const int32 Previous = Issues.Num();
						auto New = Reconcile(Draft,Request,Old,Native,Entry,Key,Issues);
						for (int32 J=Previous; J<Issues.Num(); ++J) Issues[J].ArrayKeyParts.Add(Key.Num()-1);
						if (New && At != INDEX_NONE) Merged[At] = New;
						if (Native) DesiredOrder.Add(Id);
					}
					Key.Pop(EAllowShrinking::No);
				}
				auto Filter = [](const TArray<FString>& Order, const TArray<FString>& Included)
				{ return Order.FilterByPredicate([&](const FString& K){ return Included.Contains(K); }); };
				const auto Original = Filter(OldOrder,DesiredOrder);
				const auto CurrentOrder = Filter(NativeOrder,DesiredOrder);
				if (DesiredOrder != Original && (CurrentOrder == Original || CurrentOrder == DesiredOrder))
				{
					int32 Next = 0;
					const auto ValuesByKey = Merged;
					for (auto& V : Merged) if (DesiredOrder.Contains(MemberKey(V))) V = Member(ValuesByKey,DesiredOrder[Next++]);
				}
				else if (DesiredOrder != Original && CurrentOrder != DesiredOrder)
				{
					FIssue Order{TEXT("order_conflict"),TEXT("The order of the same members changed on both sides."),Key};
					Order.Opened=Opened; Order.Current=Current; Order.Desired=Desired; Issues.Add(MoveTemp(Order));
				}
				return MakeShared<FJsonValueArray>(MoveTemp(Merged));
			}
			const auto* A = Object(Opened);
			const auto* B = Object(Current);
			const auto* C = Object(Desired);
			if (A && B && C && !C->HasField(TEXT("$delete")) && !C->HasField(TEXT("$inherit")))
			{
				auto Merged = MakeShared<FJsonObject>(*B);
				for (const auto& P : C->Values)
				{
					Key.Add(P.Key);
					auto Value = Reconcile(Draft,Request,Get(A,P.Key),Get(B,P.Key),P.Value,Key,Issues);
					if (Value) Merged->SetField(P.Key,Value); else Merged->RemoveField(P.Key);
					Key.Pop(EAllowShrinking::No);
				}
				return MakeShared<FJsonValueObject>(Merged);
			}
			if (SameDocumentValue(Current,Opened)) return Desired;
			FIssue Conflict{TEXT("value_conflict"), TEXT("The same field changed in the draft and in Unreal."), Key};
			Conflict.Opened = Opened ? Opened : MakeShared<FJsonValueNull>();
			Conflict.Current = Current ? Current : MakeShared<FJsonValueNull>();
			Conflict.Desired = Desired;
			Issues.Add(MoveTemp(Conflict));
			return Desired;
		}
	}

	TSharedPtr<FJsonValue> ReconcileDocumentValue(const FDraft& Draft, const FJsonObject* Request, const FDocumentEdit& Edit, TArray<FIssue>& Issues)
	{
		auto Key = Edit.Key;
		const int32 From = Issues.Num();
		auto Value = Reconcile(Draft,Request,Edit.Opened,Edit.Current,Edit.Desired,Key,Issues);
		for (int32 I=From; I<Issues.Num(); ++I) Issues[I].File = Edit.File;
		return Value;
	}

	bool LocalIntents(const FDraft& Draft, TSet<FName>& Fields, FIssue& Issue)
	{
		for (const auto& G : Draft.Authored->Values)
		{
			const auto* Rows = Object(G.Value);
			const auto* OpenedGroup = Object(Draft.Baseline->TryGetField(G.Key));
			if (!Rows || !OpenedGroup)
			{ Issue = {TEXT("unknown_category"),TEXT("Choose a category from the selected asset."),{G.Key}}; return false; }
			for (const auto& Field : Rows->Values)
			{
				const auto Saved = Get(OpenedGroup,Field.Key);
				if (!Saved || !Object(Field.Value))
				{ Issue = {TEXT("unknown_field"),TEXT("Choose a native field in the selected category."),{G.Key,Field.Key}}; return false; }
				if (!SameDocumentValue(Saved,Field.Value)) Fields.Add(FName(*Field.Key));
			}
		}
		return true;
	}

	bool ReadCurrent(const FDraft& Draft, const IRootProvider& Provider, const TSet<FName>* Fields, FObservation& Current, FIssue& Issue)
	{
		if (!Fields) return Provider.Observe(Draft.Target, Current, Issue);
		Current.Properties = CopyGroups(*Draft.Baseline);
		Current.NativeBindings = Draft.Target.Bindings ? MakeShared<FJsonObject>(*Draft.Target.Bindings) : MakeShared<FJsonObject>();
		if (Fields->IsEmpty()) return true;
		FObservation Selected;
		if (!Provider.ObserveFields(Draft.Target,*Fields,Selected,Issue)) return false;
		for (FName Name : *Fields) Current.NativeBindings->RemoveField(Name.ToString());
		if (Selected.NativeBindings) for (const auto& P : Selected.NativeBindings->Values) Current.NativeBindings->SetField(P.Key,P.Value);
		for (const auto& Group : Draft.Baseline->Values) if (const auto* Rows = Object(Group.Value))
			for (const auto& P : Rows->Values) if (Fields->Contains(FName(*P.Key))) Put(*Current.Properties,Group.Key,P.Key,nullptr);
		for (const auto& Group : Selected.Properties->Values) if (const auto* Rows = Object(Group.Value))
			for (const auto& P : Rows->Values) Put(*Current.Properties,Group.Key,P.Key,P.Value);
		return true;
	}

	bool CheckMembers(const FDraft& Draft, const FObservation& Current, const FNativeChanges& Events, FIssue& Issue)
	{
		if (!Draft.Authored || !Draft.Target.Bindings) return true;
		for (const auto& G : Draft.Authored->Values) if (const auto* Rows = Object(G.Value)) for (const auto& P : Rows->Values)
		{
			const auto* Old = ArrayValue(Get(Object(Get(Draft.Baseline.Get(),G.Key)),P.Key));
			const auto* Desired = ArrayValue(P.Value);
			const auto* OriginalBindings = Object(Get(Draft.Target.Bindings.Get(),P.Key));
			const auto* CurrentBindings = Object(Get(Current.NativeBindings.Get(),P.Key));
			if (!Old || !Desired || !OriginalBindings) continue;
			const auto* Retired = Events.RetiredMembers.Find(FName(*P.Key));
			for (int32 I=0; I<Desired->Num(); ++I)
			{
				const auto& E = (*Desired)[I];
				const FString Id = MemberKey(E);
				const auto Original = Id.IsEmpty() ? nullptr : Member(*Old,Id);
				if (!Original || SameDocumentValue(Original,E)) continue;
				const auto* OldBind = Object(Get(OriginalBindings,Id));
				const auto* NewBind = Object(Get(CurrentBindings,Id));
				if ((Events.bMemberLifetimeUnknown || Events.bColdAdoption) && OldBind &&
					(Draft.NativeMemberProof.IsEmpty() || Draft.NativeMemberProof != NativeMemberProof(Draft.Target.Package)))
				{
					Issue = {TEXT("member_identity_unconfirmed"),TEXT("Unreal reloaded this object outside the draft. Re-select the current native member before editing it."),
						{G.Key,P.Key,TEXT("value"),FString::FromInt(I)}};
					Issue.ArrayKeyParts.Add(3);
					return false;
				}
				if ((Retired && Retired->Contains(Id)) || (OldBind && (!NewBind || !SameDocumentValue(Get(OldBind,TEXT("path")),Get(NewBind,TEXT("path"))) ||
					!SameDocumentValue(Get(OldBind,TEXT("class")),Get(NewBind,TEXT("class"))))))
				{
					Issue = {TEXT("member_replaced"),TEXT("The originally bound native member was removed or replaced. Select the current member before editing it."),
						{G.Key,P.Key,TEXT("value"),FString::FromInt(I)}};
					Issue.ArrayKeyParts.Add(3);
					return false;
				}
			}
		}
		return true;
	}

	void RememberRemovedMembers(const FDraft& Draft, const FJsonObject& Intent)
	{
		if (!Draft.Target.Bindings) return;
		for (const auto& G : Intent.Values) for (const auto& P : G.Value->AsObject()->Values)
		{
			const auto* Bindings = Object(Get(Draft.Target.Bindings.Get(),P.Key));
			const auto* Items = ArrayValue(P.Value);
			if (!Bindings || !Items) continue;
			for (const auto& Old : Bindings->Values) if (!Member(*Items,Old.Key)) MarkMemberRemoved(Draft.Target.Package,FName(*P.Key),Old.Key);
		}
	}

	FMerge MergeFields(const FDraft& Draft, const FJsonObject& Current, const FJsonObject* Request)
	{
		FMerge Result{CopyGroups(*Draft.Authored), CopyGroups(Current), MakeShared<FJsonObject>()};
		TSet<FString> Groups;
		for (const auto& G : Current.Values) Groups.Add(G.Key);
		for (const auto& G : Draft.Baseline->Values) Groups.Add(G.Key);
		for (const auto& Group : Groups)
		{
			const auto* A = Object(Draft.Baseline->TryGetField(Group));
			const auto* B = Object(Current.TryGetField(Group));
			const auto* C = Object(Draft.Authored->TryGetField(Group));
			const auto* Applied = Object(Get(Draft.SavedIntent.Get(), Group));
			TSet<FString> Names;
			if (A) for (const auto& P : A->Values) Names.Add(P.Key);
			if (B) for (const auto& P : B->Values) Names.Add(P.Key);
			for (const FString& Name : Names)
			{
				auto Opened = Get(A,Name), Native = Get(B,Name), Desired = Get(C,Name), Saved = Get(Applied,Name);
				TArray<FString> Key{Group,Name};
				const int32 Before = Result.Issues.Num();
				// Once UE has saved a request the factory may have assigned names or normalized input.
				const auto Merged = Saved && SameDocumentValue(Saved,Desired) ? Native : Reconcile(Draft,Request,Opened,Native,Desired,Key,Result.Issues);
				if (Before != Result.Issues.Num()) Put(*Result.Baseline,Group,Name,Opened);
				if (Desired || !SameDocumentValue(Opened,Native)) Put(*Result.Authored,Group,Name,Merged);
				if (!SameDocumentValue(Merged,Native)) Put(*Result.Changes,Group,Name,Merged);
			}
		}
		return Result;
	}
}
