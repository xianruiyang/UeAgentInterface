#include "AssetEditSearch.h"
#include "UeAgentAssetSearchText.h"
#include "UeAgentEditDiscovery.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"

namespace UE::UAI::AssetEdit
{
namespace
{
	using FObject=TSharedPtr<FJsonObject>;
	using FValue=TSharedPtr<FJsonValue>;
	using FItems=TArray<FValue>;
	FString String(const FJsonObject& Object,const TCHAR* Key)
	{
		FString Value; Object.TryGetStringField(Key,Value); return Value;
	}
	FString KeyText(const FValue& Part)
	{
		return Part->Type==EJson::Number ? FString::FromInt(static_cast<int32>(Part->AsNumber())) : Part->AsString();
	}
	FString Identity(const FJsonObject& At)
	{
		FString Id;
		auto Append=[&](const FString& Name){Id+=FString::FromInt(Name.Len())+TEXT(":")+Name;};
		FString Root=SearchRoot(String(At,TEXT("root"))),File=String(At,TEXT("file"));
	FPaths::NormalizeDirectoryName(Root);
	FPaths::NormalizeFilename(File);
	Append(Root); Append(File);
		const FItems* Path=nullptr;
		if (At.TryGetArrayField(TEXT("key"),Path))
			for (const FValue& Part : *Path) Append((Part->Type==EJson::Number ? TEXT("i") : TEXT("s"))+KeyText(Part));
		return Id;
	}
	FString Leaf(const FJsonObject& At)
	{
		const FItems* Path=nullptr;
		return At.TryGetArrayField(TEXT("key"),Path) && !Path->IsEmpty() ? KeyText(Path->Last())
			: FPackageName::GetShortName(FPackageName::ObjectPathToPackageName(String(At,TEXT("root"))));
	}
	TSharedRef<FJsonObject> RejectQuery(const TCHAR* Message)
	{
		auto Issue=MakeShared<FJsonObject>(); Issue->SetStringField(TEXT("code"),TEXT("invalid_query")); Issue->SetStringField(TEXT("message"),Message);
		auto Out=MakeShared<FJsonObject>(); Out->SetStringField(TEXT("status"),TEXT("rejected"));
		Out->SetArrayField(TEXT("issues"),{MakeShared<FJsonValueObject>(Issue)}); return Out;
	}
	struct FSearch
	{
		FDirectSearch Direct;
		FString Source;
		TMap<FString,FItems> Relations;
		TMap<FString,FValue> Unknown;
		TMap<FString,FObject> Ambiguous;
		TMap<FString,TMap<FString,FObject>> ShortTargets;

	void CollectUnexamined(const FJsonObject& Result,const FObject& Fallback)
	{
		const FItems* Missing=nullptr;
		if (!Result.TryGetArrayField(TEXT("unexamined"),Missing)) return;
		for (const auto& Value:*Missing)
		{
			if (!Value || Value->Type!=EJson::Object) continue;
			const auto Row=Value->AsObject();
			const FObject* At=nullptr;
			const auto& Location=Row->TryGetObjectField(TEXT("at"),At) ? *At : Fallback;
			Unknown.Add(Identity(*Location)+TEXT("|")+String(*Row,TEXT("reason")),Value);
		}
	}

		const FItems& Edges(const FObject& At)
		{
			const FString Id=Identity(*At);
			if (const auto* Cached=Relations.Find(Id)) return *Cached;
			FJsonObject Input;
			Input.SetStringField(TEXT("want"),TEXT("relations")); Input.SetObjectField(TEXT("at"),At);
			Input.SetBoolField(TEXT("_collect"),true);
			if (!Source.IsEmpty()) Input.SetStringField(TEXT("source"),Source);
			auto Result=Direct(Input);
			CollectUnexamined(*Result,At);
			if (Result->HasField(TEXT("pending")))
			{
				auto Missing=MakeShared<FJsonObject>();
				Missing->SetObjectField(TEXT("at"),At);
				Missing->SetStringField(TEXT("reason"),TEXT("relations_unavailable"));
				Unknown.Add(Id,MakeShared<FJsonValueObject>(Missing));
			}
			const FItems* Items=nullptr;
			if (!Result->TryGetArrayField(TEXT("items"),Items))
			{
				auto Missing=MakeShared<FJsonObject>(); Missing->SetObjectField(TEXT("at"),At);
				const FItems* Issues=nullptr;
				Missing->SetStringField(TEXT("reason"),Result->TryGetArrayField(TEXT("issues"),Issues) && !Issues->IsEmpty()
					? String(*(*Issues)[0]->AsObject(),TEXT("code")) : TEXT("relation_source_unavailable"));
				Unknown.Add(Id,MakeShared<FJsonValueObject>(Missing));
			}
			return Relations.Add(Id,Items ? *Items : FItems());
		}
		FItems Walk(const FObject& Start,const FJsonObject& Filter)
		{
			const FString Via=String(Filter,TEXT("via")),Pin=String(Filter,TEXT("pin"));
			const bool bReachable=String(Filter,TEXT("reach"))==TEXT("reachable");
			const auto To=Filter.TryGetField(TEXT("to"));
			TSet<FString> Seen{Identity(*Start)},Emitted;
			TArray<FObject> Pending{Start};
			FItems Found;
			for (int32 I=0; I<Pending.Num(); ++I)
			{
				const FItems Current=Edges(Pending[I]);
				for (const auto& Entry : Current)
				{
					const auto Edge=Entry->AsObject();
					const FObject* At=nullptr;
					if (!Edge || !Edge->TryGetObjectField(TEXT("at"),At) || String(*Edge,TEXT("via"))!=Via ||
						(I==0 && !Pin.IsEmpty() && String(*Edge,TEXT("pin"))!=Pin && String(*Edge,TEXT("_pin_label"))!=Pin)) continue;
					const FString Id=Identity(**At);
					const bool bMatch=!To || (To->Type==EJson::Object ? Id==Identity(*To->AsObject())
						: To->Type==EJson::String && (Leaf(**At)==To->AsString() || String(**At,TEXT("root"))==To->AsString()));
					if (bMatch && !Emitted.Contains(Id)) {Found.Add(Entry); Emitted.Add(Id);}
					if (bReachable && !Seen.Contains(Id)) {Pending.Add(*At); Seen.Add(Id);}
				}
			}
			if (To && To->Type==EJson::String)
			{
				auto& Matches=ShortTargets.FindOrAdd(Via+TEXT("|")+To->AsString());
				for (const auto& Item : Found)
				{
					const auto At=Item->AsObject()->GetObjectField(TEXT("at"));
					Matches.Add(Identity(*At),At);
				}
				if (Matches.Num()>1) for (const auto& Pair : Matches) Ambiguous.Add(Pair.Key,Pair.Value);
			}
			return Found;
		}
	};
}
void ShortenAddress(const FObject& At)
{
	FString Root;
	if (At && At->TryGetStringField(TEXT("root"),Root)) At->SetStringField(TEXT("root"),SearchRoot(Root));
}
void ShortenRow(const FObject& Row)
{
	if (!Row) return;
	for (const auto* Field:{TEXT("at"),TEXT("into")})
	{
		const FObject* At=nullptr;
		if (Row->TryGetObjectField(Field,At)) ShortenAddress(*At);
	}
}

bool MatchesSearchKind(const FJsonObject& Row, const FString& Kind)
{
	if (Kind.IsEmpty() || Kind.Equals(String(Row,TEXT("_kind")),ESearchCase::IgnoreCase)) return true;
	const FObject* Create=nullptr;
	// Only content-browser factories have these additional identities. A
	// document's member kind must not accidentally match a property label.
	return Row.TryGetObjectField(TEXT("create"),Create) &&
		(Kind.Equals(String(**Create,TEXT("type")),ESearchCase::IgnoreCase) ||
		 Kind.Equals(String(Row,TEXT("_source_label")),ESearchCase::IgnoreCase) ||
		 Kind.Equals(String(Row,TEXT("_class_path")),ESearchCase::IgnoreCase));
}

// A zero-length page is not a verdict on the asset. Use only evidence already
// collected by this query. Do not retry it, walk extra edges or loosen a filter.
static void DescribeEmpty(FJsonObject& Result, const FJsonObject& Request, const FItems& Raw,
	int32 Matched, int32 Page, bool bProviderPaged, const FString& Kind, const FString& Category)
{
	auto Miss=MakeShared<FJsonObject>();
	const FItems* Missing=nullptr;
	const FObject* At=nullptr;
	const bool bSelected=Request.TryGetObjectField(TEXT("at"),At) &&
		((*At)->HasField(TEXT("file")) || (*At)->HasField(TEXT("key")));
	if (Result.TryGetArrayField(TEXT("unexamined"),Missing) && !Missing->IsEmpty())
		Miss->SetStringField(TEXT("reason"),TEXT("unexamined"));
	else if (Result.HasField(TEXT("pending")))
		Miss->SetStringField(TEXT("reason"),TEXT("discovery_unavailable"));
	else if (Page>1 && (Matched>0 || bProviderPaged))
	{
		Miss->SetStringField(TEXT("reason"),TEXT("empty_page"));
		Miss->SetNumberField(TEXT("page"),Page);
		if (!bProviderPaged) Miss->SetNumberField(TEXT("last_page"),(Matched+31)/32);
	}
	else if (!Raw.IsEmpty())
	{
		TArray<FString> Kinds;
		bool bKindMatches=Kind.IsEmpty(), bCategoryMatches=Category.IsEmpty(), bHasCategory=false;
		for (const auto& V:Raw)
		{
			if (!V || V->Type!=EJson::Object) continue;
			const auto Row=V->AsObject();
			const auto Label=String(*Row,TEXT("_kind"));
			if (!Label.IsEmpty() && Kinds.Num()<6) Kinds.AddUnique(Label);
			if (!MatchesSearchKind(*Row,Kind)) continue;
			bKindMatches=true;
			const FString Group=String(*Row,TEXT("_category"));
			bHasCategory |= !Group.IsEmpty();
			if (Category.Equals(Group,ESearchCase::IgnoreCase)) bCategoryMatches=true;
		}
		Miss->SetStringField(TEXT("reason"),!bKindMatches ? (Kinds.IsEmpty() ? TEXT("kind_unavailable") : TEXT("kind_filtered"))
			: !bCategoryMatches ? (bHasCategory ? TEXT("category_filtered") : TEXT("category_unavailable")) : TEXT("relations_filtered"));
		if (!bKindMatches && !Kinds.IsEmpty())
		{
			FItems Seen;
			for (const auto& Name:Kinds) Seen.Add(MakeShared<FJsonValueString>(Name));
			Miss->SetArrayField(TEXT("seen_kinds"),MoveTemp(Seen));
		}
	}
	else if (bSelected)
	{
		Miss->SetStringField(TEXT("reason"),TEXT("no_match_in_scope"));
		const FString Root=String(**At,TEXT("root"));
		if (!Root.IsEmpty() && !String(**At,TEXT("file")).StartsWith(TEXT("preview/")) &&
			(String(Request,TEXT("want")).IsEmpty() || String(Request,TEXT("want"))==TEXT("existing")))
			Miss->SetStringField(TEXT("wider_at"),SearchRoot(Root));
	}
	else Miss->SetStringField(TEXT("reason"),TEXT("no_match"));
	Result.SetObjectField(TEXT("miss"),MoveTemp(Miss));
}

void SuggestCandidateNames(FJsonObject& Result, const TArray<FString>& Names)
{
	if (Names.IsEmpty() || Result.HasField(TEXT("pending")) || Result.HasField(TEXT("miss"))
		|| Result.HasField(TEXT("unexamined")) || Result.HasField(TEXT("next_page"))) return;
	const FItems* Hits=nullptr;
	if (!Result.TryGetArrayField(TEXT("items"),Hits) || !Hits->IsEmpty()) return;
	auto Miss=MakeShared<FJsonObject>();
	Miss->SetStringField(TEXT("reason"),TEXT("no_match_in_scope"));
	FItems Options;
	for (const auto& Name : Names) Options.Add(MakeShared<FJsonValueString>(Name));
	Miss->SetArrayField(TEXT("options"),MoveTemp(Options));
	Result.SetObjectField(TEXT("miss"),MoveTemp(Miss));
}

// A template's map key identifies the future instance. Only the public
// candidate label identifies the action, including when that key got a suffix.
static FString CandidateLabel(const FJsonObject& Item)
{
	FString Label=String(Item,TEXT("name"));
	const FObject* Entry=nullptr;
	if (!Label.IsEmpty() || !Item.TryGetObjectField(TEXT("entry"),Entry) || (*Entry)->Values.Num()!=1)
		return Label;
	for (const auto& Pair:(*Entry)->Values)
	{
		const FObject* Body=nullptr;
		if (!Pair.Value || !Pair.Value->TryGetObject(Body)) break;
		const FObject* Candidate=nullptr;
		if ((*Body)->TryGetObjectField(TEXT("candidate"),Candidate))
			return String(**Candidate,TEXT("name"));
		return String(**Body,TEXT("candidate_name"));
	}
	return {};
}

TSharedPtr<FJsonObject> ResolveCandidateNames(const FJsonObject& Request,
	TFunctionRef<TSharedPtr<FJsonObject>(const FJsonObject&)> Lookup)
{
	const auto& Names=Request.GetArrayField(TEXT("_candidate_names"));
	FJsonObject Single(Request);
	Single.RemoveField(TEXT("_candidate_names"));
	FItems Rows;
	for (const FValue& Spec:Names)
	{
		const FObject Choice=Spec->Type==EJson::Object ? Spec->AsObject() : FObject{};
		const FString Name=Choice ? String(*Choice,TEXT("name")) : Spec->AsString();
		Single.SetStringField(TEXT("text"),Name);
		Single.RemoveField(TEXT("select"));
		if (Choice && Choice->HasField(TEXT("select"))) Single.SetField(TEXT("select"),Choice->TryGetField(TEXT("select")));
		const FObject Response=Lookup(Single);
		const FItems* Hits=nullptr;
		// Context/source errors are still command errors. An unresolved name
		// belongs to its own row and must not hide other usable choices.
		if (!Response || !Response->TryGetArrayField(TEXT("items"),Hits)) return Response;
		FObject Row=MakeShared<FJsonObject>();
		// Only a complete result can establish that a name is unique. Retain
		// every exact homonym, never choose the first ranked fuzzy match.
		FItems Exact;
		const bool Complete = !Response->HasField(TEXT("next_page")) && !Response->HasField(TEXT("unexamined"))
			&& !Response->HasField(TEXT("pending"));
		if (Complete && Hits->Num()>1)
		{
			const FAssetSearchText Filter(Name);
			for (const auto& Hit : *Hits)
			{
				const auto Item=Hit->AsObject();
				const FString Label=CandidateLabel(*Item);
				if ((!Label.IsEmpty() && Filter.Equals(Label)) || Filter.Equals(String(*Item,TEXT("matched_name"))))
					Exact.Add(Hit);
			}
			if (!Exact.IsEmpty()) Hits = &Exact;
		}
		if (Hits->Num()==1 && !Response->HasField(TEXT("next_page")))
		{
			Row=MakeShared<FJsonObject>(*(*Hits)[0]->AsObject());
			Row->RemoveField(TEXT("_kind"));
			Row->RemoveField(TEXT("_category"));
			ShortenRow(Row);
		}
		else if (!Hits->IsEmpty())
		{
			FItems Options;
			for (const auto& Hit:*Hits)
			{
				if (Options.Num()>=6) break;
				const auto Item=Hit->AsObject();
				if (Item->HasField(TEXT("name")) && Item->HasField(TEXT("select")))
				{
					auto Option=MakeShared<FJsonObject>();
					Option->SetField(TEXT("name"),Item->TryGetField(TEXT("name")));
					Option->SetField(TEXT("select"),Item->TryGetField(TEXT("select")));
					Options.Add(MakeShared<FJsonValueObject>(Option));
				}
				else if (Item->HasField(TEXT("name")) && !Item->HasField(TEXT("entry"))) Options.Add(Item->TryGetField(TEXT("name")));
				else if (Item->HasField(TEXT("create"))) Options.Add(Item->TryGetField(TEXT("create")));
				else Options.Add(Hit);
			}
			Row->SetArrayField(TEXT("options"),MoveTemp(Options));
			if (Hits->Num()>6 || Response->HasField(TEXT("next_page"))) Row->SetBoolField(TEXT("more"),true);
		}
		else if (!Response->HasField(TEXT("miss")) && !Response->HasField(TEXT("pending")))
			DescribeEmpty(*Row,Single,*Hits,0,1,false,{},{});
		for (const auto* Field:{TEXT("miss"),TEXT("pending"),TEXT("unexamined"),TEXT("warnings")})
			if (const auto Value=Response->TryGetField(Field)) Row->SetField(Field,Value);
		Row->SetStringField(TEXT("query"),Name);
		Rows.Add(MakeShared<FJsonValueObject>(Row));
	}
	auto Out=MakeShared<FJsonObject>();
	Out->SetArrayField(TEXT("items"),MoveTemp(Rows));
	return Out;
}

TSharedRef<FJsonObject> Search(const FJsonObject& Request,FDirectSearch Direct)
{
	const FString Source=String(Request,TEXT("source")),Want=String(Request,TEXT("want"));
	if (!Want.IsEmpty() && Want!=TEXT("existing") && Want!=TEXT("addable") && Want!=TEXT("rules") && Want!=TEXT("relations"))
		return RejectQuery(TEXT("Select existing, addable, rules or relations."));
	if (!Source.IsEmpty() && Source!=TEXT("draft") && Source!=TEXT("ue")) return RejectQuery(TEXT("Choose ue or draft as the observation source."));
	double Page=1;
	if (Request.HasField(TEXT("page")) && (!Request.TryGetNumberField(TEXT("page"),Page) || Page<1 || Page>MAX_int32 || FMath::FloorToDouble(Page)!=Page))
		return RejectQuery(TEXT("Select a positive whole-number page."));
	const FObject* Where=nullptr;
	Request.TryGetObjectField(TEXT("where"),Where);
	if (Where && (*Where)->HasField(TEXT("names")))
	{
		const FItems* Names=nullptr;
		if (Want!=TEXT("addable") || (*Where)->Values.Num()!=1 || Request.HasField(TEXT("text")) ||
			Request.HasField(TEXT("select")) || !(*Where)->TryGetArrayField(TEXT("names"),Names) || Names->IsEmpty())
			return RejectQuery(TEXT("Use want=addable with where.names alone instead of text or select. Supply names or {name,select} choices."));
		for (const auto& Spec:*Names)
		{
			if (Spec->Type==EJson::String && !Spec->AsString().TrimStartAndEnd().IsEmpty()) continue;
			const FObject* Pick=nullptr;
			if (Spec->Type!=EJson::Object || Spec->AsObject()->Values.Num()!=2 ||
				String(*Spec->AsObject(),TEXT("name")).TrimStartAndEnd().IsEmpty() || !Spec->AsObject()->TryGetObjectField(TEXT("select"),Pick))
				return RejectQuery(TEXT("Each where.names item must be a nonempty name or {name,select}."));
			for (const auto& Pair:(*Pick)->Values)
				if (Pair.Value->Type!=EJson::String) return RejectQuery(TEXT("Use readable selection strings in select."));
		}
		const int64 First=(int64(Page)-1)*32;
		FItems Batch;
		for (int64 I=First;I<FMath::Min<int64>(Names->Num(),First+32);++I) Batch.Add((*Names)[int32(I)]);
		FJsonObject Input(Request);
		Input.RemoveField(TEXT("where"));
		Input.RemoveField(TEXT("page"));
		if (!Input.HasField(TEXT("template"))) Input.SetBoolField(TEXT("template"),true);
		Input.SetArrayField(TEXT("_candidate_names"),MoveTemp(Batch));
		auto Result=Direct(Input);
		if (First+32<Names->Num() && Result->HasField(TEXT("items"))) Result->SetNumberField(TEXT("next_page"),Page+1);
		return Result;
	}
	const FItems* Links=nullptr;
	FString Kind,Category,Binding;
	if (Where)
	{
		Kind=String(**Where,TEXT("kind")); Category=String(**Where,TEXT("category"));
		const bool Motion=Want==TEXT("rules") && Source==TEXT("ue") && String(Request,TEXT("text"))==TEXT("motion_analysis");
		const bool Response=Want==TEXT("rules") && String(Request,TEXT("text"))==TEXT("physical_response");
		if (Response && ((*Where)->HasField(TEXT("view")) || (*Where)->HasField(TEXT("range")) || (*Where)->HasField(TEXT("participant"))))
		{
			const FString View=String(**Where,TEXT("view"));
			const FObject* At=nullptr;
			const FItems* Key=nullptr;
			if ((View!=TEXT("summary") && View!=TEXT("drive") && View!=TEXT("contacts") && View!=TEXT("timing") && View!=TEXT("motion") && View!=TEXT("assistance")) ||
				!Request.TryGetObjectField(TEXT("at"),At) || String(**At,TEXT("file"))!=TEXT("animation.hjson") ||
				!(*At)->TryGetArrayField(TEXT("key"),Key) || Key->Num()<2 || (*Key)[0]->Type!=EJson::String ||
				(*Key)[0]->AsString()!=TEXT("bone_animation"))
				return RejectQuery(TEXT("Select a bone_animation binding for physical_response. Choose summary, drive, contacts, timing, motion or assistance."));
			if ((*Where)->HasField(TEXT("participant")) &&
				(View!=TEXT("contacts") || String(**Where,TEXT("participant")).TrimStartAndEnd().IsEmpty()))
				return RejectQuery(TEXT("Use a binding or a full shape name with the contacts view."));
			if ((*Where)->HasField(TEXT("range")))
			{
				const FItems* Span=nullptr;
				double L=0.,H=0.;
				if ((*Where)->HasField(TEXT("frame")) || View==TEXT("motion") || View==TEXT("summary") ||
					!(*Where)->TryGetArrayField(TEXT("range"),Span) || Span->Num()!=2 ||
					(*Span)[0]->Type!=EJson::Number || (*Span)[1]->Type!=EJson::Number ||
					!(*Span)[0]->TryGetNumber(L) || !(*Span)[1]->TryGetNumber(H) || !FMath::IsFinite(L) || !FMath::IsFinite(H) || L>H)
					return RejectQuery(TEXT("Use a display frame or ascending [start,end] with drive, contacts timing or assistance."));
			}
		}
		else if ((*Where)->HasField(TEXT("view")) || (*Where)->HasField(TEXT("range")))
		{
			const FObject* At=nullptr;
			const FItems* Key=nullptr;
			if (Want!=TEXT("rules") || String(Request,TEXT("text"))!=TEXT("motion_analysis") ||
				(String(**Where,TEXT("view"))!=TEXT("intent") && String(**Where,TEXT("view"))!=TEXT("reference")) ||
				!Request.TryGetObjectField(TEXT("at"),At) || String(**At,TEXT("file"))!=TEXT("animation.hjson") ||
				!(*At)->TryGetArrayField(TEXT("key"),Key) || Key->Num()<2 ||
				(*Key)[0]->Type!=EJson::String || (*Key)[0]->AsString()!=TEXT("bone_animation") ||
				(*Where)->HasField(TEXT("motion")) || ((*Where)->HasField(TEXT("range")) && (*Where)->HasField(TEXT("frame"))))
				return RejectQuery(TEXT("Select motion_analysis on a bone_animation binding. Use view intent or reference and either frame or range, without a motion report."));
		}
		for (const auto& Field : (*Where)->Values)
		{
			if (Motion && Field.Key==TEXT("motion") && Field.Value->Type==EJson::Object) continue;
			if (Field.Key==TEXT("view") || Field.Key==TEXT("range")) continue;
			if (Response && Field.Key==TEXT("participant")) continue;
			if (Field.Key!=TEXT("kind") && Field.Key!=TEXT("category") && Field.Key!=TEXT("links") && Field.Key!=TEXT("frame") && Field.Key!=TEXT("points") && Field.Key!=TEXT("binding")) return RejectQuery(TEXT("Use kind, category, links, a Sequence bone binding, or a Sequence frame with optional contact points in where."));
		}
		if ((*Where)->HasField(TEXT("binding")) && (Kind!=TEXT("bone") || !(*Where)->TryGetStringField(TEXT("binding"),Binding) || Binding.TrimStartAndEnd().IsEmpty()))
			return RejectQuery(TEXT("A binding filter requires kind bone and a nonempty Sequence binding name."));
		if ((*Where)->HasField(TEXT("points")))
		{
			const FObject* At=nullptr;
			const FItems* Key=nullptr;
			if (!(*Where)->HasTypedField<EJson::Object>(TEXT("points")) || !(*Where)->HasField(TEXT("frame")) ||
				!Request.TryGetObjectField(TEXT("at"),At) || !(*At)->TryGetArrayField(TEXT("key"),Key) ||
				Key->Num()!=2 || (*Key)[0]->Type!=EJson::String || (*Key)[0]->AsString()!=TEXT("contacts"))
				return RejectQuery(TEXT("Select a named Sequence contact, a frame and a points object to measure bone locations."));
		}
		if ((*Where)->HasField(TEXT("frame")))
		{
			const FObject* At=nullptr;
			if (Want!=TEXT("rules") || !Request.TryGetObjectField(TEXT("at"),At) || String(**At,TEXT("file"))!=TEXT("animation.hjson"))
				return RejectQuery(TEXT("Select a Sequence animation component, action or contact and request rules to sample a frame."));
		}
		if ((*Where)->HasField(TEXT("links")) && !(*Where)->TryGetArrayField(TEXT("links"),Links)) return RejectQuery(TEXT("Supply an array of relation conditions."));
		if (Links) for (const auto& Link : *Links)
		{
			if (Link->Type!=EJson::Object || String(*Link->AsObject(),TEXT("via")).IsEmpty()) return RejectQuery(TEXT("Every relation condition requires a direction in via."));
			const FString Reach=String(*Link->AsObject(),TEXT("reach"));
			if (!Reach.IsEmpty() && Reach!=TEXT("direct") && Reach!=TEXT("reachable")) return RejectQuery(TEXT("Choose direct or reachable for relation depth."));
		}
	}
	FJsonObject Input(Request); Input.RemoveField(TEXT("where"));
	Input.RemoveField(TEXT("_candidate_names"));
	Input.RemoveField(TEXT("_bone_binding"));
	if (!Binding.IsEmpty()) Input.SetStringField(TEXT("_bone_binding"),Binding);
	Input.RemoveField(TEXT("_sample_frame"));
	Input.RemoveField(TEXT("_sample_points"));
	Input.RemoveField(TEXT("_motion"));
	Input.RemoveField(TEXT("_intent_view"));
	Input.RemoveField(TEXT("_reference_view"));
	Input.RemoveField(TEXT("_intent_range"));
	Input.RemoveField(TEXT("_response_view"));
	Input.RemoveField(TEXT("_response_range"));
	Input.RemoveField(TEXT("_response_participant"));
	if (Where && String(Request,TEXT("text"))==TEXT("physical_response"))
	{
		for (const TCHAR* Name:{TEXT("view"),TEXT("range"),TEXT("participant")})
			if (const auto V=(*Where)->TryGetField(Name)) Input.SetField(FString(TEXT("_response_"))+Name,V);
	}
	else
	{
		if (Where && (*Where)->HasField(TEXT("view"))) Input.SetBoolField(
			String(**Where,TEXT("view"))==TEXT("reference")?TEXT("_reference_view"):TEXT("_intent_view"),true);
		if (Where && (*Where)->HasField(TEXT("range"))) Input.SetField(TEXT("_intent_range"),(*Where)->TryGetField(TEXT("range")));
	}
	if (Where && (*Where)->HasField(TEXT("motion"))) Input.SetField(TEXT("_motion"),(*Where)->TryGetField(TEXT("motion")));
	if (Where && (*Where)->HasField(TEXT("frame"))) Input.SetField(TEXT("_sample_frame"),(*Where)->TryGetField(TEXT("frame")));
	if (Where && (*Where)->HasField(TEXT("points"))) Input.SetField(TEXT("_sample_points"),(*Where)->TryGetField(TEXT("points")));
Input.RemoveField(TEXT("_kind_filter"));
Input.RemoveField(TEXT("_include_relations"));
if (!Kind.IsEmpty()) Input.SetStringField(TEXT("_kind_filter"),Kind);
if (Links && !Links->IsEmpty()) Input.SetBoolField(TEXT("_include_relations"),true);
	Input.RemoveField(TEXT("_index_page"));
	if (Where && !Kind.IsEmpty() && Category.IsEmpty() && (!Links || Links->IsEmpty()))
		Input.SetNumberField(TEXT("_index_page"),Page);
	if (Where) {Input.RemoveField(TEXT("page")); Input.SetBoolField(TEXT("_collect"),true);}
	auto Result=Direct(Input);
	const FItems* Raw=nullptr;
	if (!Result->TryGetArrayField(TEXT("items"),Raw)) return Result;
	FSearch State{Direct,Source};
	FItems Output;
	const bool bRelations=Want==TEXT("relations") && Links && !Links->IsEmpty();
	if (bRelations)
	{
		const FObject* At=nullptr;
		if (!Request.TryGetObjectField(TEXT("at"),At)) return RejectQuery(TEXT("Select the location whose relations you need."));
		State.Relations.Add(Identity(**At),*Raw);
		TSet<FString> Seen;
		for (const auto& Link : *Links)
			for (const auto& Entry : State.Walk(*At,*Link->AsObject()))
			{
				const auto Edge=Entry->AsObject();
				const FString Id=String(*Edge,TEXT("via"))+TEXT("|")+Identity(*Edge->GetObjectField(TEXT("at")))+TEXT("|")+String(*Edge,TEXT("pin"));
				if (!Seen.Contains(Id)) {Seen.Add(Id);Output.Add(Entry);}
			}
	}
	else for (const auto& Entry : *Raw)
	{
		const auto Row=Entry->AsObject();
		if (!Row || !MatchesSearchKind(*Row,Kind) ||
			(!Category.IsEmpty() && !Category.Equals(String(*Row,TEXT("_category")),ESearchCase::IgnoreCase))) continue;
		const FObject* At=nullptr;
		bool bMatches=true;
		const FItems* Known=nullptr;
		if (Row->TryGetArrayField(TEXT("_relations"),Known) && Row->TryGetObjectField(TEXT("at"),At))
		{
			State.Relations.Add(Identity(**At),*Known);
			State.CollectUnexamined(*Row,*At);
		}
		if (Links) for (const auto& Link : *Links)
			if (!Row->TryGetObjectField(TEXT("at"),At) || State.Walk(*At,*Link->AsObject()).IsEmpty()) {bMatches=false;break;}
		if (bMatches) Output.Add(Entry);
	}
	bool bPaged=false; Result->TryGetBoolField(TEXT("_paged"),bPaged); Result->RemoveField(TEXT("_paged"));
if (Want==TEXT("relations"))
{
	TSet<FString> Emitted;
	auto Key=[](const FValue& V)
	{
		const auto Row=V->AsObject();
		return String(*Row,TEXT("via"))+TEXT("|")+Identity(*Row->GetObjectField(TEXT("at")))+TEXT("|")+String(*Row,TEXT("pin"));
	};
	Output.RemoveAll([&](const FValue& V){const auto Id=Key(V); if (Emitted.Contains(Id)) return true; Emitted.Add(Id); return false;});
	Output.Sort([&](const FValue& A,const FValue& B){return Key(A)<Key(B);});
}
	bool bIndexPage=false;
	Result->TryGetBoolField(TEXT("_index_page"),bIndexPage);
	Result->RemoveField(TEXT("_index_page"));
	const int32 Matched=Output.Num();
	if (!bPaged || (Where && !bIndexPage))
	{
		const int64 First=(static_cast<int64>(Page)-1)*32;
		const bool bMore=First+32<Output.Num();
		FItems Visible;
		for (int64 I=First; I<FMath::Min<int64>(Output.Num(),First+32); ++I) Visible.Add(Output[static_cast<int32>(I)]);
		Output=MoveTemp(Visible);
		Result->RemoveField(TEXT("next_page"));
		if (bMore) Result->SetNumberField(TEXT("next_page"),Page+1);
	}
	for (auto& Entry : Output)
	{
		Entry->AsObject()->RemoveField(TEXT("_kind"));
		if (Entry->AsObject()->HasField(TEXT("create")))
		{
			Entry->AsObject()->RemoveField(TEXT("_class_path"));
			Entry->AsObject()->RemoveField(TEXT("_source_label"));
		}
		Entry->AsObject()->RemoveField(TEXT("_category"));
		Entry->AsObject()->RemoveField(TEXT("_pin_label"));
	Entry->AsObject()->RemoveField(TEXT("_relations"));
	Entry->AsObject()->RemoveField(TEXT("unexamined"));
	}
	if (!State.Ambiguous.IsEmpty())
	{
		auto Out=RejectQuery(TEXT("The relation name matches multiple objects. Choose a complete location."));
		FItems Choices;
		for (const auto& Pair : State.Ambiguous) {ShortenAddress(Pair.Value); Choices.Add(MakeShared<FJsonValueObject>(Pair.Value));}
		Out->SetArrayField(TEXT("choices"),MoveTemp(Choices)); return Out;
	}
	if (!State.Unknown.IsEmpty())
	{
		FItems Missing; State.Unknown.GenerateValueArray(Missing);
		const FItems* Original=nullptr;
		if (Result->TryGetArrayField(TEXT("unexamined"),Original)) Missing.Append(*Original);
		Result->SetArrayField(TEXT("unexamined"),Missing);
	}
	if (Output.IsEmpty())
	{
		if (!Result->HasField(TEXT("scope")))
		{
			if (const auto At=Request.TryGetField(TEXT("at")))
			{
				if (At->Type==EJson::Object) Result->SetObjectField(TEXT("scope"),MakeShared<FJsonObject>(*At->AsObject()));
				else if (At->Type==EJson::String) Result->SetStringField(TEXT("scope"),SearchRoot(At->AsString()));
			}
		}
		if (!Result->HasField(TEXT("miss")))
			DescribeEmpty(*Result,Request,*Raw,Matched,static_cast<int32>(Page),bPaged,Kind,Category);
	}
	for (const auto& Row:Output) ShortenRow(Row->AsObject());
	const FItems* Missing=nullptr;
	if (Result->TryGetArrayField(TEXT("unexamined"),Missing))
		for (const auto& Row:*Missing) ShortenRow(Row->AsObject());
	const FObject* Scope=nullptr;
	if (Result->TryGetObjectField(TEXT("scope"),Scope))
	{
		ShortenAddress(*Scope);
		const FObject* Entered=nullptr;
		if (!Output.IsEmpty() && !(*Scope)->HasField(TEXT("profile_id")) && Request.TryGetObjectField(TEXT("at"),Entered) &&
			String(**Scope,TEXT("folder"))==String(**Entered,TEXT("folder")) && Identity(**Scope)==Identity(**Entered))
			Result->RemoveField(TEXT("scope"));
	}
	Result->SetArrayField(TEXT("items"),Output);
	return Result;
}
}
