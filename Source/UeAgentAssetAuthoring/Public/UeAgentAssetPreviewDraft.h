#pragma once
#include "UeAgentDocumentProvider.h"

namespace UE::UAI::AssetEdit
{
	/** A second editable scope in the same model-facing directory, with its own observations. */
	UEAGENTASSETAUTHORING_API void SetPreviewDraftProvider(TSharedPtr<IDocumentProvider> Provider);
}
