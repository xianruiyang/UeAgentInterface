#pragma once
#include "AssetEditDraft.h"
#include "AssetEditFeedback.h"

namespace UE::UAI::AssetEdit
{
	bool GatherDeclaredChildren(FDraft& Draft,const IRootProvider& Provider,const IDraftServices& Services,
		TMap<FString,FEditedDocument>& Documents,FIssue& Issue,const FString* Selection=nullptr);
	struct FDocumentPlan
	{
		TMap<FString,FEditedDocument> Documents;
		TArray<FDocumentEdit> Edits;
		TSet<FString> SelectedFiles;
		FEditFeedback Feedback;
	};
	bool PlanDocuments(FDraft& Draft, const IRootProvider& Provider, const IDraftServices& Services,
		const FJsonObject& Request, FDocumentPlan& Plan, TUniquePtr<IPreparedWrite>& Write, FIssue& Issue);
	bool UpdateDocuments(FDraft& Draft, const IRootProvider& Provider, const IDraftServices& Services,
		FDocumentPlan& Plan, TArray<FIssue>& Conflicts, FIssue& Issue, bool bAfterCommit = false);
	TSharedRef<FJsonObject> DocumentIntent(const FDocumentPlan& Plan);
	bool SyncDocuments(FDraft& Draft, const IRootProvider& Provider, const IDraftServices& Services, TArray<FIssue>& Conflicts, FIssue& Issue, bool bPublish,
		const TSet<FString>& SelectedFiles = {});
}
