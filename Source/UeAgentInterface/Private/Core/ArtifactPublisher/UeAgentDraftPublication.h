#pragma once

#include "UeAgentAssetEdit.h"

namespace UE::UAI::ArtifactPublisher
{
	bool InstallDraftFiles(const FString& Directory, TArray<AssetEdit::FFileChange>& Changes, AssetEdit::FIssue& Issue);
	bool RecoverDraftFiles(const FString& Directory, AssetEdit::FIssue& Issue);
}
