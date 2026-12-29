#pragma once

#include "Containers/Map.h"
#include "Containers/UnrealString.h"
#include "Containers/StringView.h"
#include <initializer_list>

namespace UE::UAI
{
/**
 * Search input only. Do not use a display spelling to identify an object,
 * resolve a selector, index a document, or change a path in an edit.
 * Pass names, localized/source titles and native search data as separate fields.
 */
class UEAGENTASSETAUTHORING_API FAssetSearchText
{
public:
	explicit FAssetSearchText(const FString& Text);
	static FString NameKey(FStringView Name);

	bool IsEmpty() const { return Joined.IsEmpty(); }
	bool Equals(FStringView Name) const;
	bool Matches(FStringView Field) const;
	bool MatchesAny(std::initializer_list<FStringView> Fields) const;
	bool MatchesAny(TConstArrayView<FString> Fields) const;
	void PreferFullNames(TArray<FString>& Names) const;

	/** Only compare UE-provided names of the SAME object/action. Ties keep menu order. */
	int64 TitleRank(FStringView Title) const;
	void PreferTitle(FString& Current, const FString& Other) const;

	/** Collapse true aliases before counting, paging, or grouping homonyms.
	 * Call after eligibility filtering. Never use the spelling as identity. */
	template<class IdentityOf, class TitleOf, class Include>
	TArray<int32> Representatives(int32 Count, IdentityOf Identity, TitleOf Title, Include Eligible) const
	{
		TMap<FString,int32> Slots;
		TArray<int32> Result;
		for (int32 I = 0; I < Count; ++I)
		{
			if (!Eligible(I)) continue;
			const FString& Key = Identity(I);
			if (const int32* Slot = Key.IsEmpty() ? nullptr : Slots.Find(Key))
			{
				int32& Best = Result[*Slot];
				if (!IsEmpty() && TitleRank(Title(I)) > TitleRank(Title(Best))) Best = I;
			}
			else
			{
				if (!Key.IsEmpty()) Slots.Add(Key, Result.Num());
				Result.Add(I);
			}
		}
		return Result;
	}

private:
	bool ContainsTerm(FStringView Field, FStringView Term) const;
	template<typename FieldsType> bool MatchesFields(const FieldsType& Fields) const;

	FString Joined, Literal;
	TArray<FString> Words;
};

/** Rank names from the selected native menu only after a miss. These are
 * search suggestions, never selectors, implicit aliases or writable entries. */
class UEAGENTASSETAUTHORING_API FAssetNameSuggestions
{
public:
	explicit FAssetNameSuggestions(const FString& Query);
	/** Allows large catalogs to avoid materializing actions with no useful overlap. */
	int32 ScoreKey(const FString& Key) const;
	void Offer(const FString& PublicName, int32 Score, const FString& Identity = {});
	void Offer(const FString& PublicName, const FString& Identity = {});
	TArray<FString> Names() const;
private:
	struct FHit { int32 Score; FString Name, Identity; };
	FString Whole;
	TArray<FString> Terms;
	TArray<FHit> Best;
};
}
