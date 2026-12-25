#pragma once

#include "AssetEditDraft.h"

namespace UE::UAI::AssetEdit
{
	// A dynamic graph provider can supply its currently declared node documents
	// after searching the shallow name index. Reuse any documents already read.
	bool FindCollections(const FDraft& Draft, const IRootProvider& Provider, const IDraftServices& Services,
		const FJsonObject& Request, const FString& Root, const FString& File, const TArray<FString>& Key,
		TSharedPtr<FJsonObject>& Out, FIssue& Issue, TConstArrayView<FString> NodeFiles = {},
		const FJsonObject* Loaded = nullptr);

	// Route an unambiguous creation request to the provider's actual collection query.
	const FDocumentCollection* CreationScope(const TArray<FDocumentCollection>& Collections,
		const FJsonObject& Request, const FString& File, const TArray<FString>& Key);
	void DescribeCreationOwners(const TArray<FDocumentCollection>& Collections, const FJsonObject& Request,
		const FString& Root, const FString& File, const TArray<FString>& Key, FJsonObject& Result);
}
