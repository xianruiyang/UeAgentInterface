#include "UeAgentAssetSearchText.h"

#include "Misc/StringBuilder.h"
#include "UObject/NameTypes.h"

namespace UE::UAI
{
FString FAssetSearchText::NameKey(FStringView Name)
{
	FString Key;
	Key.Reserve(Name.Len());
	for (TCHAR Ch : Name)
		if (!FChar::IsWhitespace(Ch)) Key.AppendChar(FChar::ToLower(Ch));
	return Key;
}

FAssetSearchText::FAssetSearchText(const FString& Text)
	: Joined(NameKey(Text)), Literal(Text.TrimStartAndEnd())
{
	if (!Joined.IsEmpty() && Joined.Len() != Text.Len())
	{
		Text.ParseIntoArrayWS(Words);
		if (Words.Num() < 2) Words.Reset();
	}
}

bool FAssetSearchText::Equals(FStringView Name) const
{
	if (Name.Len() < Joined.Len()) return false;
	if (Name.Len() == Joined.Len()) return Name.Equals(Joined, ESearchCase::IgnoreCase);
	int32 Index = 0;
	for (TCHAR Ch : Name)
	{
		if (FChar::IsWhitespace(Ch)) continue;
		if (Index == Joined.Len() || FChar::ToLower(Ch) != Joined[Index]) return false;
		++Index;
	}
	return Index == Joined.Len();
}

bool FAssetSearchText::ContainsTerm(FStringView Field, FStringView Term) const
{
	if (Field.Len() < Term.Len()) return false;
	if (Field.Contains(Term, ESearchCase::IgnoreCase)) return true;
	// Native action search text uses newlines to separate title, category
	// and keyword lists. A token must never span those boundaries.
	int32 Start = 0;
	while (Start < Field.Len())
	{
		const TCHAR Ch = Field[Start];
		if (FChar::IsWhitespace(Ch) && Ch != TEXT('\r') && Ch != TEXT('\n')) break;
		++Start;
	}
	if (Start == Field.Len()) return false;
	TStringBuilder<256> Compact;
	Compact.Append(Field.Left(Start));
	for (TCHAR Ch : Field.RightChop(Start))
	{
		if (Ch == TEXT('\r') || Ch == TEXT('\n')) Compact.AppendChar(Ch);
		else if (!FChar::IsWhitespace(Ch)) Compact.AppendChar(Ch);
	}
	return Compact.ToView().Contains(Term, ESearchCase::IgnoreCase);
}

template<typename FieldsType>
bool FAssetSearchText::MatchesFields(const FieldsType& Fields) const
{
	if (Joined.IsEmpty()) return true;
	const auto Contains = [&](FStringView Term)
	{
		for (FStringView Field : Fields)
			if (ContainsTerm(Field, Term)) return true;
		return false;
	};
	if (Contains(Joined)) return true;
	// The graph action menu treats a spaced query as a conjunction of terms.
	// Prefer the complete spelling before falling back to that wider search.
	if (Words.IsEmpty()) return false;
	for (const FString& Word : Words)
		if (!Contains(Word)) return false;
	return true;
}

bool FAssetSearchText::Matches(FStringView Field) const
{
	return MatchesAny({Field});
}

bool FAssetSearchText::MatchesAny(std::initializer_list<FStringView> Fields) const
{
	return MatchesFields(Fields);
}

bool FAssetSearchText::MatchesAny(TConstArrayView<FString> Fields) const
{
	return MatchesFields(Fields);
}

int64 FAssetSearchText::TitleRank(FStringView Title) const
{
	if (IsEmpty() || Title.IsEmpty()) return 0;
	if (Title.Equals(Literal, ESearchCase::CaseSensitive)) return int64(6) << 32;
	if (Title.Equals(Literal, ESearchCase::IgnoreCase)) return int64(5) << 32;
	if (Equals(Title)) return int64(4) << 32;
	const FString Key = NameKey(Title);
	const int32 Start = Key.Find(Joined, ESearchCase::CaseSensitive);
	const int32 Tier = Start == 0 ? 3 : Start > 0 ? 2 : Matches(Title) ? 1 : 0;
	return Tier > 0 ? (int64(Tier) << 32) - Key.Len() : 0;
}

void FAssetSearchText::PreferTitle(FString& Current, const FString& Other) const
{
	if (!Other.IsEmpty() && (Current.IsEmpty() || (!IsEmpty() && Other != Current
		&& TitleRank(Other) > TitleRank(Current)))) Current = Other;
}

void FAssetSearchText::PreferFullNames(TArray<FString>& Names) const
{
	if (Names.Num() < 2 || IsEmpty()) return;
	auto Full = Names.FilterByPredicate([this](const FString& Name) { return Equals(Name); });
	// Whitespace/case collisions remain separate native choices.
	if (!Full.IsEmpty()) Names = MoveTemp(Full);
}

FAssetNameSuggestions::FAssetNameSuggestions(const FString& Query)
	: Whole(FAssetSearchText::NameKey(Query))
{
	if (Whole.IsEmpty()) return;
	FName::NameToDisplayString(Query, false).ToLower().ParseIntoArrayWS(Terms);
}

int32 FAssetNameSuggestions::ScoreKey(const FString& Key) const
{
	if (Terms.IsEmpty() || Key.IsEmpty()) return 0;
	int32 Count = 0, Partial = 0;
	for (const FString& Word : Terms)
	{
		if (Key.Contains(Word, ESearchCase::CaseSensitive)) ++Count;
		// A shared stem helps order suggestions. It never counts as an
		// actual word hit and cannot authorize a different creation action.
		else if (Word.Len() > 4 && Key.Contains(Word.Left(FMath::Max(4, (Word.Len()*2+2)/3)), ESearchCase::CaseSensitive)) ++Partial;
	}
	if (Count == 0 || Count*3 < Terms.Num()*2) return 0;
	const int32 Score = Count*1000 + Partial*300
		+ (Key.Contains(Whole, ESearchCase::CaseSensitive) ? 250 : 0) - FMath::Abs(Key.Len()-Whole.Len());
	return Best.Num() >= 4 && Score < Best.Last().Score ? 0 : Score;
}

void FAssetNameSuggestions::Offer(const FString& PublicName, int32 Score, const FString& Identity)
{
	if (Score <= 0 || PublicName.IsEmpty()) return;
	const auto Same = [&](const FHit& Hit)
	{
		return Hit.Name == PublicName || (!Identity.IsEmpty() && Hit.Identity == Identity);
	};
	if (Best.ContainsByPredicate([&](const FHit& Hit){ return Same(Hit) && Hit.Score >= Score; })) return;
	Best.RemoveAll(Same);
	Best.Add({Score, PublicName, Identity});
	Best.Sort([](const FHit& A,const FHit& B){ return A.Score != B.Score ? A.Score > B.Score : A.Name < B.Name; });
	if (Best.Num() > 4) Best.Pop(EAllowShrinking::No);
}

void FAssetNameSuggestions::Offer(const FString& PublicName, const FString& Identity)
{
	Offer(PublicName, ScoreKey(FAssetSearchText::NameKey(PublicName)), Identity);
}

TArray<FString> FAssetNameSuggestions::Names() const
{
	TArray<FString> Result;
	for (const auto& Hit : Best) Result.Add(Hit.Name);
	return Result;
}
}
