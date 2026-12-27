#pragma once

#include "CoreMinimal.h"

class FLevelEditorViewportClient;

namespace UE::UAI::EditorViewport
{
	// Catalog hints and the active capture subject must use the same selection.
	FLevelEditorViewportClient* GetPreferredLevelViewportClient(FString* OutSelectionReason = nullptr);
}
