// Copyright Epic Games, Inc. All Rights Reserved.

#include "Modules/ModuleManager.h"
#include "AssetEditChanges.h"

class FUeAgentAssetAuthoringModule final : public IModuleInterface
{
	void StartupModule() override { UE::UAI::AssetEdit::ObserveAssetEvents(); }
	void ShutdownModule() override { UE::UAI::AssetEdit::ReleaseAssetEvents(); }
};
IMPLEMENT_MODULE(FUeAgentAssetAuthoringModule, UeAgentAssetAuthoring)
