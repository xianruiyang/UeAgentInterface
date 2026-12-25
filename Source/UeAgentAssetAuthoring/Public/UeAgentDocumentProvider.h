#pragma once

#include "UeAgentAssetEdit.h"

namespace UE::UAI::AssetEdit
{
	/** Search declared parameters without scanning binding uses or literal values. */
	UEAGENTASSETAUTHORING_API void AppendParameterMatches(const FJsonObject& Document,
		const FString& Root, const FString& File, const FString& Text, TArray<TSharedPtr<FJsonValue>>& Items);

	/** A domain supplies native documents and the names of the owners affected by an edit. */
	class UEAGENTASSETAUTHORING_API IDocumentProvider : public IRootProvider
	{
	public:
		bool SupportsDocumentSelection() const final { return true; }
		bool ObserveShards(const FTarget& Target,IShardWriter& Writer,FIssue& Issue) const final;
		bool ObserveEdits(const FTarget& Target,TArray<FDocumentEdit>& Edits,FIssue& Issue) const final;
		bool ObserveAffected(const FTarget& Target,TArray<FDocumentEdit>& Edits,FIssue& Issue) const final;
		bool ChangesSince(const FTarget& Target,const FString& Directory,const TSet<FString>& DiskChanges,
			TArray<FDocumentEdit>& Edits,FIssue& Issue) const override;
		bool Observe(const FTarget&,FObservation&,FIssue&) const final;
		bool Prepare(const FTarget&,const TSharedRef<FJsonObject>&,TUniquePtr<IPreparedWrite>&,FIssue&) const final;
	bool Query(const FTarget&,const FJsonObject&,const TArray<FString>&,const FJsonObject*,TSharedPtr<FJsonObject>&,FIssue&) const override;
protected:
		/** A null selection is the first full open. A non-null selection requests only named documents. */
		virtual bool CaptureDocuments(const FTarget&,const TSet<FString>* Selection,IShardWriter&,FIssue&) const = 0;
	};
}
