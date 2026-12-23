#pragma once

#include "CoreMinimal.h"

class UWorld;
namespace UE::UAI::HjsonWorkspace { class FWorkspaceError; }
namespace UE::UAI::DomainAdapters::WorldSpatial
{
	/** The current editor world is restored before the callback's observations are published. */
	bool ReadEditorWorld(const FString& Package, const FString& Object,
		TFunctionRef<bool(UWorld&)> Read, HjsonWorkspace::FWorkspaceError& Error, bool bReportTiming);
}
