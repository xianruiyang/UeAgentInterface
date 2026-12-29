#include "AssetEditCollections.h"
#include "UeAgentAssetSearchText.h"
#include "AssetEditSearch.h"
#include "AssetEditMerge.h"
#include "UeAgentDocumentProvider.h"
#include "UeAgentEditDiscovery.h"
#include "UeAgentJsonFields.h"
#include "Containers/StringConv.h"
#include "Misc/PackageName.h"
#include "Serialization/CompactBinary.h"
#include "UObject/Class.h"
#include "UObject/UObjectGlobals.h"

namespace UE::UAI::AssetEdit
{
namespace Discovery
{
	using FObject = TSharedPtr<FJsonObject>;
	using FValue = TSharedPtr<FJsonValue>;
	using FItems = TArray<FValue>;

	// A clean, byte-verified draft already has a binary object tree. Walk its fields directly.
	// Only edited HJSON and native captures need a JSON tree. Neither representation owns an index copy.
	struct FNode
	{
		FValue Value;
		FCbFieldView Field;

		bool IsMap() const { return Value ? Value->Type==EJson::Object : Field.IsObject(); }
		bool IsArray() const { return Value ? Value->Type==EJson::Array : Field.IsArray(); }
		bool Exists() const { return Value || Field.HasValue(); }
		FNode Child(const FString& Name) const
		{
			if (!IsMap()) return {};
			if (Value) return {Value->AsObject()->TryGetField(Name), {}};
			const auto Escaped = Name.IsEmpty() || Name.StartsWith(TEXT("!")) ? TEXT("!")+Name : Name;
			const FTCHARToUTF8 Key(*Escaped);
			auto Copy=Field;
			return {{}, Copy.AsObjectView()[FUtf8StringView(reinterpret_cast<const UTF8CHAR*>(Key.Get()), Key.Length())]};
		}
		FString Label(const FString& Name) const
		{
			if (Name.IsEmpty()) return {};
			auto Item=Child(Name);
			return Item.StringValue();
		}
		FString StringValue() const
		{
			if (Value) return Value->Type==EJson::String ? Value->AsString() : FString();
			auto Copy=Field;
			return Copy.IsString() ? FString(Copy.AsString()) : FString();
		}
		bool Deleted() const
		{
			// Deletion markers are author edits. The binary baseline stores the observed product.
			return IsDraftRemoval(Value);
		}
		void Each(TFunctionRef<void(const FString&, FNode)> Visit) const
		{
			if (Value)
			{
				if (IsMap())
					for (const auto& Pair:Value->AsObject()->Values) Visit(UaiJson::Name(Pair.Key),{Pair.Value,{}});
				else if (IsArray())
				{
					int32 Index=0;
					for (const auto& Item:Value->AsArray()) Visit(FString::FromInt(Index++),{Item,{}});
				}
				return;
			}
			auto Copy=Field;
			if (IsMap())
				for (auto Item:Copy.AsObjectView())
				{
					FString Name(Item.GetName());
					if (Name.StartsWith(TEXT("!"))) Name.RightChopInline(1);
					Visit(Name,{{},Item});
				}
			else if (IsArray())
			{
				int32 Index=0;
				for (auto Item:Copy.AsArrayView()) Visit(FString::FromInt(Index++),{{},Item});
			}
		}
	};

	// A short hint for duplicate pin hits. Keep graph-specific node keys and
	// link direction intact. Never infer a connection from a node's name.
	struct FPinHit
	{
		FObject Row;
		FNode Inputs;

		FString SourceOf(const FString& Input) const
		{
			const auto Pin=Inputs.Child(Input);
			if (Pin.Deleted()) return {};
			const auto Links=Pin.Child(TEXT("from"));
			if (Links.IsMap()) return Links.Label(TEXT("node"));
			if (!Links.IsArray()) return {};
			int32 Count=0;
			FString Source;
			Links.Each([&](const FString&, FNode Link)
			{
				if (++Count==1) Source=Link.Label(TEXT("node"));
			});
			return Count==1 ? Source : FString();
		}
	};

	void DescribeDistinctSources(const TArray<FPinHit>& Hits)
	{
		if (Hits.Num()<2) return;
		FString BestInput;
		int32 BestCount=1;
		// Prefer the common input that distinguishes the most source nodes.
		// Break ties by key so JSON and compact baselines produce the same hint.
		Hits[0].Inputs.Each([&](const FString& Name,FNode)
		{
			TSet<FString> Sources;
			for (const FPinHit& Hit : Hits)
			{
				FString Source=Hit.SourceOf(Name);
				if (Source.IsEmpty()) return;
				Sources.Add(MoveTemp(Source));
			}
			if (Sources.Num()>BestCount || (Sources.Num()==BestCount && !BestInput.IsEmpty() && Name<BestInput))
			{
				BestCount=Sources.Num();
				BestInput=Name;
			}
		});
		if (BestInput.IsEmpty()) return;
		for (const FPinHit& Hit : Hits)
		{
			auto Via=MakeShared<FJsonObject>();
			Via->SetStringField(BestInput,Hit.SourceOf(BestInput));
			Hit.Row->SetObjectField(TEXT("via"),Via);
		}
	}

	struct FMatches
	{
		const FString& Root;
		const FAssetSearchText Text;
		const TArray<FString>& Selected;
		FItems& Rows;
		FObject Opened;
		TArray<FString> Path;
		TArray<bool> IsIndex;
		bool bFoundScope=false;
		int64 First = 0;
		int64 Count = 0;
		bool bPaged = false;
		TMap<FString,TArray<FPinHit>> PinsInFile;
		TMap<FString,TArray<FString>> ClassNames;

		bool MatchesSource(const FDocumentCollection& Spec, const FNode& Item, FString& SourceName)
		{
			const bool bNode=Spec.Kind==TEXT("node");
			const bool bTyped=bNode || Spec.Kind==TEXT("component") || Spec.Kind==TEXT("widget");
			if (bTyped || Spec.bAddable)
			{
				const FNode Candidate=Item.Child(TEXT("candidate"));
				const FString Label=Candidate.IsMap() ? Candidate.Label(TEXT("name")) : Candidate.StringValue();
				if (!Label.IsEmpty() && Text.Matches(Label)) { SourceName=Label; return true; }
			}
			if (bNode)
			{
				for (const TCHAR* Field : {TEXT("function"),TEXT("variable"),TEXT("type"),TEXT("node_type"),
					TEXT("$menu_title"),TEXT("$source_title"),TEXT("$native_name")})
				{
					const FString Value=Item.Label(Field);
					if (!Value.IsEmpty() && Text.Matches(Value)) Text.PreferTitle(SourceName,Value);
				}
				if (!SourceName.IsEmpty()) return true;
			}
			if (!bTyped && Spec.SourceAssetField.IsEmpty()) return false;
			const FString Source=Spec.SourceAssetField.IsEmpty() ? Item.Label(TEXT("class")) : Item.Label(Spec.SourceAssetField);
			if (Source.IsEmpty()) return false;
			const bool bObject=Source.StartsWith(TEXT("/"));
			if (!bObject && !bTyped) return false;
			SourceName=!bObject ? Source : Source.Contains(TEXT(".")) ?
				FPackageName::ObjectPathToObjectName(Source) : FPackageName::GetShortName(Source);
			const bool bSourceHit=Text.Matches(SourceName) || Text.Equals(Source);
			if (Text.Equals(SourceName) || Text.Equals(Source)) return true;

			// A source spelling may differ from a custom node title or a factory label.
			// Resolve metadata once per type for this query, never across reinstancing.
			if (!bTyped || !Source.StartsWith(TEXT("/Script/")) || !Source.Contains(TEXT("."))) return bSourceHit;
			auto* Names=ClassNames.Find(Source);
			if (!Names)
			{
				Names=&ClassNames.Add(Source);
				if (UClass* Type=FindObject<UClass>(nullptr,*Source))
				{
					const FText Display=Type->GetDisplayNameText();
					Names->Add(Display.ToString());
					if (const FString* Original=FTextInspector::GetSourceString(Display)) Names->AddUnique(*Original);
					if (Spec.AppendClassNames) Spec.AppendClassNames(*Type,*Names);
				}
			}
			if (!bSourceHit && !Text.MatchesAny(*Names)) return false;
			if (!Names->IsEmpty())
			{
				const FString ClassName = SourceName;
				SourceName = (*Names)[0];
				for (const auto& Title : *Names) Text.PreferTitle(SourceName,Title);
				Text.PreferTitle(SourceName,ClassName);
			}
			return true;
		}

		void FinishFile()
		{
			// The FCbFieldViews are borrowed only until this file is released.
			for (const auto& Pair : PinsInFile) DescribeDistinctSources(Pair.Value);
			PinsInFile.Reset();
		}

		void Emit(const FDocumentCollection& Spec, const FString& Name, const FNode& Item, bool bArray,
			const FNode* Owner=nullptr)
		{
			const bool bPinArray=bArray && Spec.Kind==TEXT("pin");
			const bool bKeyMatches=Text.IsEmpty() || (!bPinArray && Text.Matches(Name));
			auto ReadName=[&](){ return bPinArray ? Item.StringValue() : Item.Label(Spec.NameField); };
			FString Label,SourceName;
			if (!bKeyMatches)
			{
				Label=ReadName();
				if (!Text.Matches(Label) && !MatchesSource(Spec,Item,SourceName)) return;
			}
			++Count;
			if (bPaged && (Count <= First || Count > First + 32)) return;
			if (bKeyMatches)
			{
				Label=ReadName();
				if (!Text.IsEmpty() && Spec.Kind==TEXT("node"))
				{
					FString Alias;
					if (MatchesSource(Spec,Item,Alias) && Text.TitleRank(Alias)>Text.TitleRank(Name))
						SourceName=MoveTemp(Alias);
				}
			}
			Path.Add(Name);
			IsIndex.Add(bArray);
			auto At=MakeShared<FJsonObject>();
			At->SetStringField(TEXT("root"),Root);
			At->SetStringField(TEXT("file"),Spec.File);
			FItems Parts;
			Parts.Reserve(Path.Num());
			for (int32 I=0; I<Path.Num(); ++I)
			{
				if (IsIndex[I]) Parts.Add(MakeShared<FJsonValueNumber>(FCString::Atoi(*Path[I])));
				else Parts.Add(MakeShared<FJsonValueString>(Path[I]));
			}
			At->SetArrayField(TEXT("key"), MoveTemp(Parts));
			auto Row=MakeShared<FJsonObject>();
			Row->SetObjectField(TEXT("at"),At);
			Row->SetStringField(TEXT("_kind"),Spec.Kind);
			if (Spec.Kind==TEXT("field") && !Spec.Path.IsEmpty() && Spec.Path.Last()==TEXT("*"))
				Row->SetStringField(TEXT("_category"),Path[Path.Num()-2]);
			else if (!Spec.CategoryField.IsEmpty())
			{
				const FString Group=Item.Label(Spec.CategoryField);
				if (!Group.IsEmpty()) Row->SetStringField(TEXT("_category"),Group);
			}
			if (!Label.IsEmpty() && Label!=Name) Row->SetStringField(TEXT("name"),Label);
			if (!SourceName.IsEmpty()) Row->SetStringField(TEXT("source_name"),SourceName);
			if (Owner && !Text.IsEmpty() && Spec.Kind==TEXT("pin") && !Item.Deleted())
			{
				const FString& Pin=bPinArray ? Label : Name;
				if (!Pin.IsEmpty()) PinsInFile.FindOrAdd(Pin).Add(FPinHit{Row,Owner->Child(TEXT("inputs"))});
			}
			if (Item.Deleted()) Row->SetStringField(TEXT("edit"),TEXT("deleted"));
			else if (Opened && Item.Value)
			{
				const auto Before=ReadDraftValue(Opened,Path);
				if (!Before || !SameDocumentValue(Before,Item.Value))
					Row->SetStringField(TEXT("edit"),Before ? TEXT("changed") : TEXT("added"));
			}
			Rows.Add(MakeShared<FJsonValueObject>(Row));
			IsIndex.Pop(EAllowShrinking::No);
			Path.Pop(EAllowShrinking::No);
		}

		void Walk(const FNode& Node, const FDocumentCollection& Spec, const FNode* Parent=nullptr)
		{
			const int32 Depth=Path.Num();
			if (Depth==Selected.Num() && Depth<Spec.Path.Num()) bFoundScope=true;
			if (Depth==Spec.Path.Num())
			{
				if (!Node.IsMap() && !Node.IsArray()) return;
				bFoundScope=true;
				Node.Each([&](const FString& Name, FNode Item){Emit(Spec,Name,Item,Node.IsArray(),Parent);});
				return;
			}
			const auto& Step=Spec.Path[Depth];
			auto Descend=[&](const FString& Name,FNode Child)
			{
				if (!Child.Exists() || Child.Deleted() || (Depth<Selected.Num() && Selected[Depth]!=Name)) return;
				Path.Add(Name);
				IsIndex.Add(Node.IsArray());
				Walk(Child,Spec,&Node);
				IsIndex.Pop(EAllowShrinking::No);
				Path.Pop(EAllowShrinking::No);
			};
			if (Step==TEXT("*")) Node.Each(Descend);
			else Descend(Step,Node.Child(Step));
		}
	};

	bool InScope(const FDocumentCollection& Spec,const TArray<FString>& Selected)
	{
		if (Selected.Num()>Spec.Path.Num()) return false;
		for (int32 I=0;I<Selected.Num();++I)
			if (Spec.Path[I]!=TEXT("*") && Spec.Path[I]!=Selected[I]) return false;
		return true;
	}
}

FString AvailableKey(const FString& Base, const FString& Separator, TFunctionRef<bool(const FString&)> Taken)
{
	FString Candidate=Base;
	for (int32 Suffix=2; Taken(Candidate); ++Suffix) Candidate=Base+Separator+FString::FromInt(Suffix);
	return Candidate;
}

void ProjectPropertyDirectory(const FJsonObject& Fields, const FJsonObject& Request,
	const TCHAR* Collection, const FString* Group, FJsonObject& Out)
{
	using FJson = TSharedPtr<FJsonObject>;
	// Discovery lists names only. Explicit group/field queries opt in to the values.
	auto Rule = MakeShared<FJsonObject>();
	Rule->SetStringField(TEXT("write"), FString::Printf(TEXT("Keep the member selector. Set %s.<group>.<field>.value. Query the group or field for values."), Collection));
	FString Text;
	Request.TryGetStringField(TEXT("text"), Text);
	const UE::UAI::FAssetSearchText SearchText(Text);
	auto Selected = MakeShared<FJsonObject>();
	for (const auto& Category : Fields.Values)
	{
		const FString& Name = UaiJson::Name(Category.Key);
		if (Group && Name != *Group) continue;
		const FJson* Entries = nullptr;
		if (!Category.Value->TryGetObject(Entries)) continue;
		auto Values = MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> Names;
		for (const auto& Pair : (*Entries)->Values)
		{
			const FJson* Row = nullptr;
			const FString& Field = UaiJson::Name(Pair.Key);
			if (!Pair.Value->TryGetObject(Row) || !(*Row)->HasField(TEXT("value"))) continue;
			bool bEditable = true;
			(*Row)->TryGetBoolField(TEXT("editable"), bEditable);
			if (!bEditable || !SearchText.MatchesAny({Name,Field})) continue;
			if (Group)
			{
				auto Entry = MakeShared<FJsonObject>();
				Entry->SetField(TEXT("value"), (*Row)->TryGetField(TEXT("value")));
				Values->SetObjectField(Field, Entry);
			}
			else Names.Add(MakeShared<FJsonValueString>(Field));
		}
		if (!Names.IsEmpty()) Selected->SetArrayField(Name, MoveTemp(Names));
		if (!Values->Values.IsEmpty()) Selected->SetObjectField(Name, Values);
	}
	Rule->SetObjectField(Group ? Collection : TEXT("fields"), Selected);
	Out.SetObjectField(TEXT("rule"), Rule);
}

bool TryDescribePropertyDirectory(const TSharedPtr<FJsonObject>& Doc,
	const TArray<FString>& Key, const FJsonObject& Request, FJsonObject& Out)
{
	// An instance can itself be named "properties". Check only the last
	// two path components and verify the reflected record shape.
	for (int32 Depth = FMath::Max(0, Key.Num()-2); Depth < Key.Num(); ++Depth)
	{
		if (Key[Depth] != TEXT("properties")) continue;
		auto Path = Key;
		Path.SetNum(Depth + 1);
		const auto Value = ReadDraftValue(Doc, Path);
		const TSharedPtr<FJsonObject>* Fields = nullptr;
		if (!Value || !Value->TryGetObject(Fields)) continue;
		const FString* Group = Key.Num() == Depth + 2 ? &Key.Last() : nullptr;
		if (Group && !(*Fields)->HasTypedField<EJson::Object>(*Group)) continue;
		const auto IsCategory = [](const auto& Category)
		{
			const TSharedPtr<FJsonObject>* Entries = nullptr;
			if (!Category.Value->TryGetObject(Entries)) return false;
			for (const auto& Pair : (*Entries)->Values)
				if (Pair.Value->Type != EJson::Object || !Pair.Value->AsObject()->HasField(TEXT("value"))) return false;
			return true;
		};
		bool bValid = true;
		for (const auto& Category : (*Fields)->Values)
			if (!IsCategory(Category)) { bValid = false; break; }
		if (!bValid) continue;
		ProjectPropertyDirectory(**Fields, Request, TEXT("properties"), Group, Out);
		return true;
	}
	return false;
}

bool TryDescribeNodeLayout(const TSharedPtr<FJsonObject>& Doc, const TArray<FString>& Key,
	FJsonObject& Out, bool bAcceptsPair)
{
	if (Key.Num()!=3 || Key[0]!=TEXT("nodes")) return false;
	const bool bPair=bAcceptsPair && Key[2]==TEXT("position");
	if (!bPair && Key[2]!=TEXT("x") && Key[2]!=TEXT("y")) return false;
	const auto Row=ReadDraftValue(Doc,{Key[0],Key[1]});
	if (!Row || Row->Type!=EJson::Object || !Row->AsObject()) return false;
	const auto Node=Row->AsObject();
	if (Node->HasField(TEXT("$delete"))) return false;
	auto Rule=MakeShared<FJsonObject>();
	Rule->SetBoolField(TEXT("editable"),true);
	Rule->SetBoolField(TEXT("optional"),true);
	Rule->SetStringField(TEXT("type"),bPair ? TEXT("array") : TEXT("int32"));
	Rule->SetStringField(TEXT("write"),bPair ? TEXT("Use position: [x,y] instead of x and y, or omit layout.") :
		TEXT("Optional editor coordinate. Set x and y directly on the node, or omit layout."));
	const TArray<TSharedPtr<FJsonValue>>* Pair=nullptr;
	if (bAcceptsPair && Node->TryGetArrayField(TEXT("position"),Pair) && Pair->Num()==2)
		Rule->SetField(TEXT("value"),bPair ? Node->TryGetField(TEXT("position")) : (*Pair)[Key[2]==TEXT("x") ? 0 : 1]);
	else if (bPair)
	{
		auto X=Node->TryGetField(TEXT("x")), Y=Node->TryGetField(TEXT("y"));
		if (X && Y) Rule->SetArrayField(TEXT("value"),TArray<TSharedPtr<FJsonValue>>{X,Y});
	}
	else if (auto Value=Node->TryGetField(Key[2])) Rule->SetField(TEXT("value"),Value);
	Out.SetObjectField(TEXT("rule"),Rule);
	return true;
}

// An alias shared by different actions cannot identify one preset or class.
// Fall back to each action's own title (or full path) in that case.
void DisambiguateCandidateTitles(TConstArrayView<TSharedPtr<FJsonValue>> Items)
{
	if (Items.Num()<2) return;
	TMap<FString,int32> TitleCounts;
	for (const auto& Item : Items)
	{
		FString Title;
		if (Item->AsObject()->TryGetStringField(TEXT("matched_name"),Title)) ++TitleCounts.FindOrAdd(Title);
	}
	for (const auto& Item : Items)
	{
		FString Title;
		if (Item->AsObject()->TryGetStringField(TEXT("matched_name"),Title) && TitleCounts.FindRef(Title)>1)
			Item->AsObject()->RemoveField(TEXT("matched_name"));
	}
}

void SetCandidateEntry(FJsonObject& Candidate, const TSharedPtr<FJsonObject>& Into,
	const FString& Key, const TSharedPtr<FJsonObject>& Declaration)
{
	auto Entry=MakeShared<FJsonObject>();
	Entry->SetObjectField(Key, Declaration);
	Candidate.SetObjectField(TEXT("entry"), Entry);
	if (Into) Candidate.SetObjectField(TEXT("into"), Into);
}

bool NormalizeCandidateChoice(TSharedPtr<FJsonObject>& Declaration, FIssue& Issue)
{
	const TSharedPtr<FJsonObject>* Candidate = nullptr;
	if (!Declaration->TryGetObjectField(TEXT("candidate"), Candidate)) return true;
	const auto Inner = (*Candidate)->TryGetField(TEXT("choose"));
	const auto Outer = Declaration->TryGetField(TEXT("choose"));
	if (!Inner && !Outer) return true;

	// A selected alternative has the same shape as select. Never pick a value
	// from an unselected menu, combine different alternatives or mutate a hit.
	const auto Chosen = Inner ? Inner : Outer;
	const auto Selected = (*Candidate)->TryGetField(TEXT("select"));
	if ((Inner && Outer && !FJsonValue::CompareEqual(*Inner, *Outer)) ||
		(Selected && !FJsonValue::CompareEqual(*Chosen, *Selected)))
	{
		Issue.Code = TEXT("candidate_selector_invalid");
		Issue.Message = TEXT("Conflicting choices. Keep one candidate.select.");
		return false;
	}
	const TSharedPtr<FJsonObject>* Fields = nullptr;
	bool bSingleChoice = Chosen->TryGetObject(Fields) && !(*Fields)->Values.IsEmpty() && (*Fields)->Values.Num() <= 2;
	if (bSingleChoice)
	{
		for (const auto& Field : (*Fields)->Values)
			if (Field.Value->Type != EJson::String || Field.Value->AsString().TrimStartAndEnd().IsEmpty())
			{
				bSingleChoice = false;
				break;
			}
	}
	if (!bSingleChoice)
	{
		Issue.Code = TEXT("candidate_selector_invalid");
		Issue.Message = TEXT("Put one choice in candidate.select as a map of one or two string fields.");
		return false;
	}
	auto Canonical = MakeShared<FJsonObject>(**Candidate);
	Canonical->RemoveField(TEXT("choose"));
	Canonical->SetField(TEXT("select"), Chosen);
	Declaration = MakeShared<FJsonObject>(*Declaration);
	Declaration->RemoveField(TEXT("choose"));
	Declaration->SetObjectField(TEXT("candidate"), Canonical);
	return true;
}

void AppendNamedMatches(const FJsonObject& Members, const FString& Root, const FDocumentCollection& Collection,
	const FString& Text, TArray<TSharedPtr<FJsonValue>>& Out, TConstArrayView<FString> Reserved)
{
	Discovery::FMatches Matches{Root, FAssetSearchText(Text), Collection.Path, Out};
	Matches.Path=Collection.Path;
	Matches.IsIndex.Init(false,Collection.Path.Num());
	TArray<FString> Names;
	UaiJson::GetKeys(Members.Values,Names);
	Names.Sort();
	for (const auto& Id:Names)
		if (!Reserved.Contains(Id)) Matches.Emit(Collection,Id,{Members.TryGetField(Id),{}},false);
}

const FDocumentCollection* CreationScope(const TArray<FDocumentCollection>& Collections,
	const FJsonObject& Request,const FString& File,const TArray<FString>& Key)
{
	FString Kind;
	Request.TryGetStringField(TEXT("_kind_filter"),Kind);
	const FDocumentCollection* Selected=nullptr;
	for (const auto& Spec:Collections)
	{
		if (!Spec.bAddable || (!Kind.IsEmpty() && !Spec.Kind.Equals(Kind,ESearchCase::IgnoreCase)) ||
			(!File.IsEmpty() && Spec.File!=File) || !Discovery::InScope(Spec,Key)) continue;
		// Never decide between a root track and an object track, or between graph owners.
		// A typed query on an already selected owner can append a literal suffix.
		if (Key.Num()!=Spec.Path.Num() && !Key.IsEmpty() && Kind.IsEmpty()) continue;
		for (int32 I=Key.Num(); I<Spec.Path.Num(); ++I)
			if (Spec.Path[I]==TEXT("*")) return nullptr;
		if (Selected) return nullptr;
		Selected=&Spec;
	}
	return Selected;
}

void DescribeCreationOwners(const TArray<FDocumentCollection>& Collections, const FJsonObject& Request,
	const FString& Root, const FString& File, const TArray<FString>& Key, FJsonObject& Result)
{
	const Discovery::FItems* Items=nullptr;
	if (!Result.HasField(TEXT("pending")) || !Result.TryGetArrayField(TEXT("items"),Items) || !Items->IsEmpty()) return;
	FString Kind;
	Request.TryGetStringField(TEXT("_kind_filter"),Kind);
	Discovery::FItems Choices;
	for (const auto& Spec:Collections)
	{
		if (!Spec.bAddable || (!Kind.IsEmpty() && !Spec.Kind.Equals(Kind,ESearchCase::IgnoreCase)) ||
			(!File.IsEmpty() && Spec.File!=File) || !Discovery::InScope(Spec,Key)) continue;
		auto At=MakeShared<FJsonObject>();
		At->SetStringField(TEXT("root"),SearchRoot(Root));
		At->SetStringField(TEXT("file"),Spec.File);
		Discovery::FItems Path;
		const Discovery::FObject* Selected=nullptr;
		const Discovery::FItems* Parts=nullptr;
		if (Request.TryGetObjectField(TEXT("at"),Selected) && (*Selected)->TryGetArrayField(TEXT("key"),Parts)) Path=*Parts;
		for (int32 I=Key.Num(); I<Spec.Path.Num() && Spec.Path[I]!=TEXT("*"); ++I)
			Path.Add(MakeShared<FJsonValueString>(Spec.Path[I]));
		const bool bChoose=Path.Num()<Spec.Path.Num();
		At->SetArrayField(TEXT("key"),MoveTemp(Path));
		auto Choice=MakeShared<FJsonObject>();
		Choice->SetStringField(TEXT("kind"),Spec.Kind);
		Choice->SetObjectField(bChoose ? TEXT("find_owner_at") : TEXT("at"),At);
		Choices.Add(MakeShared<FJsonValueObject>(Choice));
	}
	if (Choices.IsEmpty()) return;
	auto Miss=MakeShared<FJsonObject>();
	Miss->SetStringField(TEXT("reason"),TEXT("select_owner"));
	Miss->SetArrayField(TEXT("choices"),MoveTemp(Choices));
	Result.RemoveField(TEXT("pending"));
	Result.SetObjectField(TEXT("miss"),Miss);
}

bool FindCollections(const FDraft& Draft,const IRootProvider& Provider,const IDraftServices& Services,
	const FJsonObject& Request,const FString& Root,const FString& File,const TArray<FString>& Key,
	TSharedPtr<FJsonObject>& Out,FIssue& Issue,TConstArrayView<FString> NodeFiles,const FJsonObject* Loaded)
{
	using namespace Discovery;
	FString Text,Kind,Source;
	Request.TryGetStringField(TEXT("text"),Text);
	Request.TryGetStringField(TEXT("_kind_filter"),Kind);
	Request.TryGetStringField(TEXT("source"),Source);
	if ((Text.IsEmpty() && Kind.IsEmpty() && Key.IsEmpty()) ||
		(Request.HasField(TEXT("_include_relations")) && (Kind.IsEmpty() || Provider.CollectsRelations(Request,Key))) ||
		(NodeFiles.IsEmpty() && File.IsEmpty() && !Provider.PreferredSearchFile(Request).IsEmpty())) return true;

	const bool bPinQuery=Kind.Equals(TEXT("pin"),ESearchCase::IgnoreCase);
	const bool bTryPins=Kind.IsEmpty() && !Text.IsEmpty() && !Request.HasField(TEXT("_include_relations"));
	auto Collections=NodeFiles.IsEmpty() ? Provider.Collections() : TArray<FDocumentCollection>{};
	if (NodeFiles.IsEmpty() && Kind.Equals(TEXT("field"),ESearchCase::IgnoreCase) &&
		!Provider.AppendFieldCollections(Draft.Target, Collections, Issue)) return false;
	for (const FString& Name:NodeFiles) Collections.Add({Name,{TEXT("nodes")},TEXT("node")});
	if (Collections.IsEmpty()) return true;
	// Pin names live on the declared node collections, including nested graphs.
	// Match only the channel keys (or names of ordered outputs), never pin values.
	if (bPinQuery || bTryPins)
	{
		const int32 BaseCount=Collections.Num();
		for (int32 I=0;I<BaseCount;++I)
		{
			if (Collections[I].Kind!=TEXT("node")) continue;
			for (const TCHAR* Channel:{TEXT("inputs"),TEXT("outputs")})
			{
				FDocumentCollection Pins{Collections[I].File,Collections[I].Path,TEXT("pin")};
				Pins.Path.Append({TEXT("*"),Channel});
				Collections.Add(MoveTemp(Pins));
			}
		}
	}
	const FString Entry=Provider.ShardedEntry();
	const bool bLogicalRoot=File.IsEmpty() || (Key.IsEmpty() && File==Entry && !Kind.IsEmpty());
	TArray<FString> Files;
	TArray<const FDocumentCollection*> Selected;
	for (const auto& Spec:Collections)
	{
		if ((!bLogicalRoot && Spec.File!=File) || !InScope(Spec,Key) ||
			(!Kind.IsEmpty() && !Kind.Equals(Spec.Kind,ESearchCase::IgnoreCase))) continue;
		if (!Key.IsEmpty() && Key.Num()!=Spec.Path.Num() && Kind.IsEmpty() &&
			(Spec.Kind!=TEXT("pin") || Key.Num()>Spec.Path.Num()-2)) continue;
		Selected.Add(&Spec);
		Files.AddUnique(Spec.File);
	}
	if (Selected.IsEmpty()) return true;

	// Unqualified member searches also keep the existing document's own field names searchable.
	const bool bFields=Key.IsEmpty() && (Kind.IsEmpty() || Kind.Equals(TEXT("field"),ESearchCase::IgnoreCase));
	const FString Top=File.IsEmpty() ? Entry : File;
	if (bFields) Files.AddUnique(Top);
	const bool bLocal=Source!=TEXT("ue") && !Draft.Directory.IsEmpty();
	TArray<FDocumentEdit> Native;
	if (!bLocal)
	{
		for (const auto& Name:Files) Native.Add({Name,{}});
		if (!Provider.ObserveEdits(Draft.Target,Native,Issue)) return false;
	}

	FItems Items;
	const FAssetSearchText Filter(Text);
	FMatches Match{Root,Filter,Key,Items};
	FItems Fallback;
	FMatches Pins{Root,Filter,Key,Fallback};
	int32 Page=1;
	const bool bIndexPage=Request.TryGetNumberField(TEXT("_index_page"),Page);
	Match.bPaged=bIndexPage || !Request.HasField(TEXT("_collect"));
	if (!bIndexPage) Request.TryGetNumberField(TEXT("page"),Page);
	Match.First=(static_cast<int64>(Page)-1)*32;
	Pins.First=Match.First;
	Pins.bPaged=Match.bPaged;
	for (int32 I=0; I<Files.Num(); ++I)
	{
		const auto& Name=Files[I];
		TArray<uint8> Compact;
		FObject Local;
		FNode Doc;
		Match.Opened.Reset();
		if (bLocal)
		{
			FString Checked;
			const FObject* Known=nullptr;
			if (Loaded && Loaded->TryGetObjectField(Name,Known)) Local=*Known;
			else if (!SelectDocument(Draft,Provider.ShardedEntry(),Name,Checked,Issue) ||
				!ReadDocument(Draft,Name,Services,Local,Issue,&Match.Opened,&Compact))
			{
				Issue.File=Name;
				return false;
			}
			if (Local) Doc.Value=MakeShared<FJsonValueObject>(Local);
			else if (!Compact.IsEmpty()) Doc.Field=FCbObjectView(Compact.GetData())[UTF8TEXT("values")];
		}
		else Doc.Value=Native[I].Current;
		if (!Doc.IsMap())
		{
			Issue={TEXT("document_unavailable"),TEXT("The selected source did not supply the declared document.")};
			Issue.File=Name;
			return false;
		}
		if (bFields && Name==Top) Match.Walk(Doc,{Name,{},TEXT("field"),false,{}});
		for (const auto* Spec:Selected)
		{
			if (Spec->File!=Name) continue;
			if (bTryPins && Spec->Kind==TEXT("pin"))
			{
				if (Match.Count) continue;
				Pins.Opened=Match.Opened;
				Pins.Walk(Doc,*Spec);
			}
			else Match.Walk(Doc,*Spec);
		}
		Match.FinishFile();
		Pins.FinishFile();
	}
	if (bTryPins && !Match.Count && Pins.bFoundScope)
	{
		Items=MoveTemp(Fallback);
		Match.Count=Pins.Count;
		Match.bFoundScope=true;
	}
	if (!Key.IsEmpty() && !Match.bFoundScope)
	{
		Issue={TEXT("location_not_found"),TEXT("The selected collection is absent from this document."),Key};
		Issue.File=File;
		return false;
	}
	Out=MakeShared<FJsonObject>();
	if (Match.bPaged)
	{
		Out->SetBoolField(TEXT("_paged"),true);
		if (bIndexPage) Out->SetBoolField(TEXT("_index_page"),true);
		if (Match.Count>Match.First+32) Out->SetNumberField(TEXT("next_page"),Page+1);
		if (Page>1 && Items.IsEmpty() && Match.Count)
		{
			auto Miss=MakeShared<FJsonObject>();
			Miss->SetStringField(TEXT("reason"),TEXT("empty_page"));
			Miss->SetNumberField(TEXT("page"),Page);
			Miss->SetNumberField(TEXT("last_page"),(Match.Count+31)/32);
			Out->SetObjectField(TEXT("miss"),Miss);
		}
	}
	Out->SetArrayField(TEXT("items"),MoveTemp(Items));
	return true;
}
}
