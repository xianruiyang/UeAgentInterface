#pragma once

#include "Core/ContentDiscovery/UeAgentNameDiscoveryProjection.h"
#include "UeAgentAssetSearchText.h"

namespace UE::UAI::ContentDiscovery
{
	/** A public name takes precedence over any optional catalog alias. */
	UEAGENTINTERFACE_API bool ResolveDraftName(const TArray<FNameSelectionEntry>& Catalog, const FString& Name,
		const TMap<FString,FString>& Select, int32& Index, Contract::FDiagnostic& Error,
		ENameComparison Comparison, const FString& AliasField = {});

	/** Only an explicit selector requests exact native resolution. Ordinary searches remain fuzzy. */
	struct FDraftCandidateFilter
	{
		int32 Index = INDEX_NONE;
		TSharedPtr<FJsonObject> Miss;
	};
	UEAGENTINTERFACE_API FDraftCandidateFilter ResolveDraftCandidateFilter(const FJsonObject& Request,
		const TArray<FNameSelectionEntry>& Catalog, ENameComparison Comparison = ENameComparison::CaseSensitive,
		const FString& AliasField = {});

	/** Query one complete native menu, including mixed batches of names and exact selectors.
	 * Project leaves the row null for ineligible candidates. A false result is a provider error. */
	UEAGENTINTERFACE_API bool SearchDraftMenu(const FJsonObject& Request,
		const TArray<FNameSelectionEntry>& Catalog, TSharedPtr<FJsonObject>& Out,
		TFunctionRef<bool(int32, const FAssetSearchText&)> Matches,
		TFunctionRef<bool(int32, TSharedPtr<FJsonObject>&)> Project,
		TFunctionRef<bool(int32)> Eligible, Contract::FDiagnostic& Error,
		ENameComparison Comparison = ENameComparison::CaseSensitive, const FString& AliasField = {});

	/** Choose the shortest executable public selector for this native action. */
	UEAGENTINTERFACE_API bool DraftCandidateSelector(const TArray<FNameSelectionEntry>& Catalog, int32 Index,
		TSharedPtr<FJsonObject>& Out, Contract::FDiagnostic& Error, ENameComparison Comparison = ENameComparison::CaseSensitive);
}
