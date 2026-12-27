#pragma once
#include "AssetEditDraft.h"
#include "AssetEditFeedback.h"

namespace UE::UAI::AssetEdit
{
	// Synchronous post-save feedback may read many rules from the same document.
	// Share only an actual native observation of this provider and exact target.
	// A nested transaction gets its own scope. No values survive this call.
	class FScopedNativeRules
	{
		static thread_local FScopedNativeRules* Active;
		const IRootProvider& Provider;
		const FTarget& Target;
		TGuardValue<FScopedNativeRules*> Guard;
	public:
		TMap<FString,TSharedPtr<FJsonObject>> Documents;
		FScopedNativeRules(const IRootProvider& InProvider, const FTarget& InTarget)
			: Provider(InProvider), Target(InTarget), Guard(Active,this) {}
		static FScopedNativeRules* Find(const IRootProvider& Owner, const FTarget& Asset)
		{
			return Active && &Active->Provider==&Owner && &Active->Target==&Asset ? Active : nullptr;
		}
	};

	bool GatherDeclaredChildren(FDraft& Draft,const IRootProvider& Provider,const IDraftServices& Services,
		TMap<FString,FEditedDocument>& Documents,FIssue& Issue,const FString* Selection=nullptr);
	struct FDocumentPlan
	{
		TMap<FString,FEditedDocument> Documents;
		TArray<FDocumentEdit> Edits;
		TSet<FString> SelectedFiles;
		int32 PendingRevision = 0;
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
