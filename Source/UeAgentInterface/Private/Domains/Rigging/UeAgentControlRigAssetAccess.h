#pragma once

#include "Compatibility/UeAgentControlRigBlueprint.h"
#include "Domains/Blueprint/Authoring/UeAgentBlueprintAssetLifecycle.h"
#include "Misc/EngineVersionComparison.h"
#if !UE_VERSION_OLDER_THAN(5, 9, 0)
#include "ControlRigEditorAsset.h"
#include "ControlRigRuntimeAsset.h"
#endif

// A package owns the runtime object. Editor data is always resolved through
// that object, never registered as a second content asset.
namespace UeAgentRigAccess
{
	inline FString Path(const UControlRigBlueprint& Rig)
	{
		return UeAgentBlueprintAssetLifecycle::GetAuthoringTargetPath(Rig);
	}
	inline auto& ShapeLibraries(UControlRigBlueprint& Rig) { return Rig.ShapeLibraries; }
	inline EControlRigType RigType(const UControlRigBlueprint& Rig) { return Rig.ControlRigType; }

#if !UE_VERSION_OLDER_THAN(5, 9, 0)
	inline UControlRigEditorAsset* Editor(UObject* Asset)
	{
		auto* Runtime = Cast<UControlRigRuntimeAsset>(Asset);
		return Runtime ? Cast<UControlRigEditorAsset>(Runtime->GetEditorOnlyData()) : nullptr;
	}
	inline FString Path(const UControlRigEditorAsset& Rig)
	{
		const auto* Runtime = Rig.GetRuntimeAsset();
		return Runtime ? Runtime->GetPathName() : Rig.GetPathName();
	}
	inline auto& ShapeLibraries(UControlRigEditorAsset& Rig) { return static_cast<IControlRigEditorAssetInterface&>(Rig).GetShapeLibraries(); }
	inline EControlRigType RigType(const UControlRigEditorAsset& Rig) { return static_cast<const IControlRigEditorAssetInterface&>(Rig).GetControlRigType(); }
#endif
	inline URigVMGraph* DefaultModel(UObject* Asset)
	{
		if (auto* BP = Cast<UControlRigBlueprint>(Asset)) return BP->GetDefaultModel();
#if !UE_VERSION_OLDER_THAN(5, 9, 0)
		if (auto* Rig = Editor(Asset)) return Rig->GetDefaultModel();
#endif
		return nullptr;
	}
}
