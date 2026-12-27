#pragma once

#include "UeAgentAssetEdit.h"

namespace UE::UAI::AssetEdit
{
	/** The caller resolves a native candidate and owns the value schema and name comparison. */
	UEAGENTASSETAUTHORING_API FString AvailableKey(const FString& Base, const FString& Separator,
		TFunctionRef<bool(const FString&)> Taken);
	UEAGENTASSETAUTHORING_API void SetCandidateEntry(FJsonObject& Candidate,
		const TSharedPtr<FJsonObject>& Into, const FString& Key, const TSharedPtr<FJsonObject>& Declaration);
	/** Project a page of independent creation lookups. The callback owns the native menu lifetime. */
	UEAGENTASSETAUTHORING_API TSharedPtr<FJsonObject> ResolveCandidateNames(const FJsonObject& Request,
		TFunctionRef<TSharedPtr<FJsonObject>(const FJsonObject&)> Lookup);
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
