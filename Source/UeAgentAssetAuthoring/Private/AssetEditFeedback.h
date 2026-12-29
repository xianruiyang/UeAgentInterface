#pragma once

#include "UeAgentEditDiscovery.h"

namespace UE::UAI::AssetEdit
{
	struct FEditedDocument;
	// Preserve the selected paths while the provider replaces the patch with fresh observations.
	struct FChangeSample
	{
		FString File;
		TArray<FString> Key;
		TSharedPtr<FJsonValue> Actual;
		bool bObserved = false;
	};
	struct FEditFeedback
	{
		int32 Count = 0;
		TArray<FChangeSample> Samples;
		TSharedPtr<FJsonObject> Graphs;
		TArray<FPublishedKeys> PublishedKeys;
		void Select(const FString& File, const TArray<FString>& Key);
		void Observe(const TArray<FDocumentEdit>& Native, const TMap<FString,FEditedDocument>& Openings);
		void Observe(const TSharedPtr<FJsonObject>& Native);
		void Append(FJsonObject& Row, bool bPreview) const;
	};

	// Diagnostics come from the failing operation. These helpers only attach checked evidence.
	void DescribeUnknownName(FIssue& Issue, const FJsonObject& Owner);
	void LocateEditError(FIssue& Issue, const TArray<FDocumentEdit>& Edits);
	void AppendRemedy(const FIssue& Issue, FJsonObject& Row);
}
