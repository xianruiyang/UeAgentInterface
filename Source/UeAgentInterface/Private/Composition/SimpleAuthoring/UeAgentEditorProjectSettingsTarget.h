#pragma once

#include "CoreMinimal.h"

namespace UE::UAI::DomainAdapters::EditorProject { struct FSettingsPage; }

namespace UE::UAI::Composition::SimpleAuthoring
{
	/** Return the existing native authoring catalog's identity for this page.
	 * Pages outside that catalog retain their inspection-only view. */
	UEAGENTINTERFACE_API bool TryGetProjectSettingsAuthoringTargetRef(
		const DomainAdapters::EditorProject::FSettingsPage& Page, FString& OutRef);
}
