#pragma once
#include "UeAgentAssetEdit.h"

namespace UE::UAI::DomainAdapters::Sequence
{
	/** Use the existing MovieScene keyed contracts for both display and native import. */
	bool TransformDraft(const TSharedPtr<FJsonObject>& Native,const TSharedPtr<FJsonObject>& Edited,TSharedPtr<FJsonObject>& Result,AssetEdit::FIssue& Issue);
	bool FindTracks(const AssetEdit::FTarget& Target,const FJsonObject& Query,const TArray<FString>& Key,const FJsonObject* Document,
		TSharedPtr<FJsonObject>& Result,AssetEdit::FIssue& Issue);
	bool FindSectionOrKey(const TSharedPtr<FJsonObject>& Native,const FJsonObject& Query,const TArray<FString>& Key,
		TSharedPtr<FJsonObject>& Result,AssetEdit::FIssue& Issue);
}
