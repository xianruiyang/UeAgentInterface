#include "Core/ContentDiscovery/UeAgentDraftCandidateSelector.h"
#include "Core/HjsonWorkspace/DomainAuthoring/UeAgentDomainHjsonAuthoringKit.h"
#include "UeAgentEditDiscovery.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

namespace UE::UAI::ContentDiscovery
{
bool ResolveDraftName(const TArray<FNameSelectionEntry>& Catalog, const FString& Name,
	const TMap<FString,FString>& Select, int32& Index, Contract::FDiagnostic& Error,
	ENameComparison Comparison, const FString& AliasField)
{
	if (TryResolveNameSelection(Catalog, Name, Select, Index, Error, Comparison)) return true;
	if (AliasField.IsEmpty() || Error.Code != TEXT("candidate_name_not_found")) return false;

	TArray<FNameSelectionEntry> Aliases;
	TArray<int32> Indices;
	const auto MatchCase = Comparison == ENameComparison::IgnoreCase ? ESearchCase::IgnoreCase : ESearchCase::CaseSensitive;
	for (int32 I = 0; I < Catalog.Num(); ++I)
	{
		const auto& Entry = Catalog[I];
		const FString* Alias = Entry.Select.Find(AliasField);
		if (!Alias || !Alias->Equals(Name, MatchCase)) continue;
		Indices.Add(I);
		Aliases.Add({*Alias, Entry.Identity, Entry.Select});
	}
	if (Aliases.IsEmpty() || !TryResolveNameSelection(Aliases, Name, Select, Index, Error, Comparison)) return false;
	Index = Indices[Index];
	return true;
}

FDraftCandidateFilter ResolveDraftCandidateFilter(const FJsonObject& Request, const TArray<FNameSelectionEntry>& Catalog,
	ENameComparison Comparison, const FString& AliasField)
{
	FDraftCandidateFilter Result;
	const auto Selection = Request.TryGetField(TEXT("select"));
	if (!Selection) return Result;
	FString Name;
	Request.TryGetStringField(TEXT("text"), Name);
	auto Choice = MakeShared<FJsonObject>();
	Choice->SetStringField(TEXT("name"), Name);
	Choice->SetField(TEXT("select"), Selection);
	HjsonWorkspace::DomainAuthoring::FDomainHjsonCandidateSelector Parsed;
	HjsonWorkspace::FWorkspaceError Syntax;
	Contract::FDiagnostic Error;
	if (!HjsonWorkspace::DomainAuthoring::TryReadCandidateSelector(Choice, TEXT("candidate"), Parsed, Syntax))
		Error = Syntax.GetDiagnostic();
	else if (ResolveDraftName(Catalog, Parsed.Name, Parsed.Select, Result.Index, Error, Comparison, AliasField))
		return Result;

	// A stale or malformed selector is a miss for this name, not a reason to
	// drop the rest of a batch or fall back to an unqualified fuzzy match.
	auto Reason = MakeShared<FJsonObject>();
	Reason->SetStringField(TEXT("reason"), Error.Code);
	if (!Error.PublicMessage.IsEmpty()) Reason->SetStringField(TEXT("message"), Error.PublicMessage);
	if (Error.CandidateChoices) Reason->SetField(TEXT("choose"), Error.CandidateChoices);
	Result.Miss = MakeShared<FJsonObject>();
	Result.Miss->SetArrayField(TEXT("items"), TArray<TSharedPtr<FJsonValue>>{});
	Result.Miss->SetObjectField(TEXT("miss"), Reason);
	return Result;
}

bool SearchDraftMenu(const FJsonObject& Request, const TArray<FNameSelectionEntry>& Catalog,
	TSharedPtr<FJsonObject>& Out, TFunctionRef<bool(int32, const FAssetSearchText&)> Matches,
	TFunctionRef<bool(int32, TSharedPtr<FJsonObject>&)> Project,
	TFunctionRef<bool(int32)> Eligible, Contract::FDiagnostic& Error, ENameComparison Comparison,
	const FString& AliasField)
{
	// Keep native order on an empty query. Resolve the representative separately
	// for every query, without rebuilding the native menu or its identity groups.
	TArray<int32> Indices;
	for (int32 I=0; I<Catalog.Num(); ++I) if (Eligible(I)) Indices.Add(I);
	TArray<FNameSelectionGroup> Groups;
	if (!TryGroupNameSelectionEntries(Catalog, Indices, Groups, Error)) return false;
	const bool bBatch = Request.HasField(TEXT("_candidate_names"));
	auto Lookup = [&](const FJsonObject& Single) -> TSharedPtr<FJsonObject>
	{
		const auto Filter = ResolveDraftCandidateFilter(Single, Catalog, Comparison, AliasField);
		if (Filter.Miss) return Filter.Miss;
		FString Text;
		Single.TryGetStringField(TEXT("text"), Text);
		const FAssetSearchText Search(Text);
		TArray<TSharedPtr<FJsonValue>> Items;
		bool bTemplate = false;
		Single.TryGetBoolField(TEXT("template"),bTemplate);
		auto Append = [&](int32 Index, const FNameSelectionGroup* Group = nullptr)
		{
			// Source aliases can be native actions themselves. Prefer the matching
			// action in a readable list, but keep one stable write template.
			int32 TitleIndex = Index;
			FString Title = Catalog[Index].Name;
			if (Group && !Search.IsEmpty())
			{
				for (int32 I : Group->EntryIndices)
				{
					FString Label = Catalog[I].Name;
					for (const auto& Term : Catalog[I].SearchTerms)
						if (!Term.StartsWith(TEXT("/"))) Search.PreferTitle(Label,Term);
					if (Label != Title && Search.TitleRank(Label) > Search.TitleRank(Title))
					{
						Title = MoveTemp(Label);
						TitleIndex = I;
					}
				}
			}
			const int32 Chosen = bTemplate ? Index : TitleIndex;
			TSharedPtr<FJsonObject> Row;
			if (!Project(Chosen, Row)) return false;
			if (Row)
			{
				if (Title != Catalog[Chosen].Name) Row->SetStringField(TEXT("matched_name"),Title);
				Items.Add(MakeShared<FJsonValueObject>(MoveTemp(Row)));
			}
			return true;
		};
		if (Filter.Index != INDEX_NONE)
		{
			if (!Append(Filter.Index)) return nullptr;
		}
		else
		{
			if (bBatch && !Search.IsEmpty())
			{
				for (const auto& Group : Groups)
				{
					const bool Named=Group.EntryIndices.ContainsByPredicate([&](int32 I)
					{
						return Search.Equals(Catalog[I].Name) || Catalog[I].SearchTerms.ContainsByPredicate(
							[&](const FString& Term){return Search.Equals(Term);});
					});
					if (Named && !Append(Group.EntryIndices[0], &Group)) return nullptr;
				}
			}
			if (Items.IsEmpty())
			{
				for (const auto& Group : Groups)
				{
					if ((Search.IsEmpty() || Group.EntryIndices.ContainsByPredicate([&](int32 I)
						{ return Matches(I, Search); }))
						&& !Append(Group.EntryIndices[0], &Group)) return nullptr;
				}
			}
		}
		AssetEdit::DisambiguateCandidateTitles(Items);
		auto Result=MakeShared<FJsonObject>();
		const bool bSuggest=Items.IsEmpty() && !Text.IsEmpty() && !Single.HasField(TEXT("select"));
		Result->SetArrayField(TEXT("items"), MoveTemp(Items));
		if (bSuggest)
		{
			FAssetNameSuggestions Suggestions(Text);
			for (const auto& Group : Groups)
				for (const int32 I : Group.EntryIndices) Suggestions.Offer(Catalog[I].Name,Catalog[I].Identity);
			AssetEdit::SuggestCandidateNames(*Result,Suggestions.Names());
		}
		return Result;
	};
	Out = bBatch ? AssetEdit::ResolveCandidateNames(Request, Lookup) : Lookup(Request);
	return Out.IsValid();
}

bool DraftCandidateSelector(const TArray<FNameSelectionEntry>& Catalog, int32 Index, TSharedPtr<FJsonObject>& Out,
	Contract::FDiagnostic& Error, ENameComparison Comparison)
{
	const auto& Candidate = Catalog[Index];
	auto Accept = [&](const TMap<FString,FString>& Select)
	{
		int32 Found = INDEX_NONE;
		if (!TryResolveNameSelection(Catalog, Candidate.Name, Select, Found, Error, Comparison) || Found == INDEX_NONE
			|| Catalog[Found].Identity != Candidate.Identity) return false;
		Out = MakeShared<FJsonObject>();
		Out->SetStringField(TEXT("name"), Candidate.Name);
		auto Values = MakeShared<FJsonObject>();
		for (const auto& Part : Select) Values->SetStringField(Part.Key, Part.Value);
		if (!Values->Values.IsEmpty()) Out->SetObjectField(TEXT("select"), Values);
		return true;
	};
	if (Accept({})) return true;
	TArray<FString> Keys;
	Candidate.Select.GetKeys(Keys);
	Keys.Sort([&](const FString& A,const FString& B) {
		const int32 Left = A.Len()+Candidate.Select[A].Len(), Right = B.Len()+Candidate.Select[B].Len();
		return Left==Right ? A<B : Left<Right;
	});
	for (const auto& Key : Keys) if (Accept({{Key,Candidate.Select[Key]}})) return true;
	for (int32 I=0; I<Keys.Num(); ++I)
		for (int32 J=I+1; J<Keys.Num(); ++J)
			if (Accept({{Keys[I],Candidate.Select[Keys[I]]},{Keys[J],Candidate.Select[Keys[J]]}})) return true;
	return false;
}
}
