#pragma once

#include "UeAgentAssetEdit.h"

namespace UE::UAI::AssetEdit
{
	/** The caller resolves a native candidate and owns the value schema and name comparison. */
	UEAGENTASSETAUTHORING_API FString AvailableKey(const FString& Base, const FString& Separator,
		TFunctionRef<bool(const FString&)> Taken);
	UEAGENTASSETAUTHORING_API void SetCandidateEntry(FJsonObject& Candidate,
		const TSharedPtr<FJsonObject>& Into, const FString& Key, const TSharedPtr<FJsonObject>& Declaration);
	/** List editable field names or the prototype values of one requested group. */
	UEAGENTASSETAUTHORING_API void ProjectPropertyDirectory(const FJsonObject& Fields, const FJsonObject& Request,
		const TCHAR* Collection, const FString* Group, FJsonObject& Out);
	UEAGENTASSETAUTHORING_API bool TryDescribePropertyDirectory(const TSharedPtr<FJsonObject>& Doc,
		const TArray<FString>& Key, const FJsonObject& Request, FJsonObject& Out);

	/** For providers exposing optional nodes.<key>.x/y; only opt in to a pair if its writer accepts it. */
	UEAGENTASSETAUTHORING_API bool TryDescribeNodeLayout(const TSharedPtr<FJsonObject>& Doc,
		const TArray<FString>& Key, FJsonObject& Out, bool bAcceptsPair);
	/** Project a page of independent creation lookups. The callback owns the native menu lifetime. */
	UEAGENTASSETAUTHORING_API TSharedPtr<FJsonObject> ResolveCandidateNames(const FJsonObject& Request,
		TFunctionRef<TSharedPtr<FJsonObject>(const FJsonObject&)> Lookup);
	/** Preserve the empty result. These are same-scope search terms, not resolved choices. */
	UEAGENTASSETAUTHORING_API void SuggestCandidateNames(FJsonObject& Result, const TArray<FString>& Names);
	UEAGENTASSETAUTHORING_API void DisambiguateCandidateTitles(TConstArrayView<TSharedPtr<FJsonValue>> Items);
	/** Only for native candidate declarations. Copy on write, never rewrite user properties or the saved draft. */
	UEAGENTASSETAUTHORING_API bool NormalizeCandidateChoice(TSharedPtr<FJsonObject>& Declaration, FIssue& Issue);

	/** For providers with their own compact file index. Preserve qualified addresses and stable order. */
	UEAGENTASSETAUTHORING_API void AppendNamedMatches(const FJsonObject& Members, const FString& Root,
		const FDocumentCollection& Collection, const FString& Text, TArray<TSharedPtr<FJsonValue>>& Out,
		TConstArrayView<FString> Reserved = {});

	/** Attach scalar facts only. Large values retain their type without copying their contents. */
	UEAGENTASSETAUTHORING_API void DescribeInvalidField(FIssue& Issue, const TSharedPtr<FJsonValue>& Supplied,
		const TSharedPtr<FJsonValue>& Expected = nullptr);
}
