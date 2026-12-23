#pragma once

#include "Core/ContentDiscovery/UeAgentNameDiscoveryProjection.h"

namespace UE::UAI::ContentDiscovery
{
	/** Choose the shortest executable public selector for this native action. */
	UEAGENTINTERFACE_API bool DraftCandidateSelector(const TArray<FNameSelectionEntry>& Catalog, int32 Index,
		TSharedPtr<FJsonObject>& Out, Contract::FDiagnostic& Error);
}
