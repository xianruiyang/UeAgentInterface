#pragma once

#include "AssetEditDraft.h"
#include "AssetEditChanges.h"

namespace UE::UAI::AssetEdit
{
	bool SameDocumentValue(const FJsonValue& A, const FJsonValue& B);
	inline bool SameDocumentValue(const TSharedPtr<FJsonValue>& A, const TSharedPtr<FJsonValue>& B)
	{
		return A == B || (A && B && SameDocumentValue(*A, *B));
	}
	bool RebaseFieldIdentities(FDraft& Draft,const FObservation& Current,const FJsonObject* Request,FIssue& Issue);
	bool LocalIntents(const FDraft& Draft, TSet<FName>& Fields, FIssue& Issue);
	bool ReadCurrent(const FDraft& Draft, const IRootProvider& Provider, const TSet<FName>* Fields, FObservation& Current, FIssue& Issue);
	bool CheckMembers(const FDraft& Draft, const FObservation& Current, const FNativeChanges& Events, FIssue& Issue);
	void RememberRemovedMembers(const FDraft& Draft, const FJsonObject& Intent);
	struct FMerge
	{
		TSharedPtr<FJsonObject> Authored;
		TSharedPtr<FJsonObject> Baseline;
		TSharedPtr<FJsonObject> Changes;
		TArray<FIssue> Issues;
	};
	FMerge MergeFields(const FDraft& Draft, const FJsonObject& Current, const FJsonObject* Request);
	TSharedPtr<FJsonValue> ReconcileDocumentValue(const FDraft& Draft, const FJsonObject* Request, const FDocumentEdit& Edit, TArray<FIssue>& Issues);
}
