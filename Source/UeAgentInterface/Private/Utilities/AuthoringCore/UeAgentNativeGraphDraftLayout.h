#pragma once
#include "UeAgentDocumentProvider.h"

namespace UE::UAI::AssetEdit::NativeGraph
{
	bool Project(const TSharedPtr<FJsonObject>& Native,TSharedPtr<FJsonObject>& Draft,FIssue& Issue);
	bool ProjectPins(const TSharedRef<FJsonObject>& Graph,const TSharedPtr<FJsonObject>& Interfaces,FIssue& Issue);
	/** Strip author-only markers from an already merged named graph before resolving its edges. */
	TSet<FString> PruneDeletedNodes(FJsonObject& Nodes);
	bool ResolvePins(const TSharedRef<FJsonObject>& Graph,const TArray<FDocumentEdit>& Edits,FIssue& Issue);
	bool Resolve(const TSharedPtr<FJsonObject>& Native,const TSharedRef<FJsonObject>& Edited,
		const TArray<FDocumentEdit>& Edits,TSharedPtr<FJsonObject>& Desired,FIssue& Issue);
}
