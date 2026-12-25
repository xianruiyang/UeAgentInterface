#include "Composition/GraphCompound/UeAgentCompileReadback.h"

#include "Compatibility/UeAgentMaterialResource.h"
#include "Dom/JsonObject.h"
#include "Domains/Niagara/UeAgentNiagaraCompileValidation.h"
#include "Engine/Blueprint.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialInterface.h"
#include "MaterialShared.h"
#include "Misc/EngineVersionComparison.h"
#include "NiagaraEmitter.h"
#include "NiagaraScript.h"
#include "NiagaraSystem.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringAssetIdentity.h"
#if !UE_VERSION_OLDER_THAN(5, 9, 0)
#include "Domains/Rigging/UeAgentControlRigAssetAccess.h"
#include "RigVMEditorAsset.h"
#endif

namespace UeAgentCompileReadback
{
	namespace
	{
		const TCHAR* BlueprintStatus(const UBlueprint& Blueprint)
		{
			switch (Blueprint.Status)
			{
			case BS_UpToDate: return TEXT("up_to_date");
			case BS_UpToDateWithWarnings: return TEXT("up_to_date_with_warnings");
			case BS_Error: return TEXT("error");
			case BS_Dirty: return TEXT("dirty");
			case BS_BeingCreated: return TEXT("being_created");
			default: return TEXT("unknown");
			}
		}

#if !UE_VERSION_OLDER_THAN(5, 9, 0)
		const TCHAR* RigStatus(const IRigVMEditorAssetInterface& Rig)
		{
			switch (Rig.GetAssetStatus())
			{
			case RVMA_UpToDate: return TEXT("up_to_date");
			case RVMA_UpToDateWithWarnings: return TEXT("up_to_date_with_warnings");
			case RVMA_Error: return TEXT("error");
			case RVMA_Dirty: return TEXT("dirty");
			case RVMA_BeingCreated: return TEXT("being_created");
			default: return TEXT("unknown");
			}
		}
#endif

		const TCHAR* MaterialStatus(UMaterialInterface& Material)
		{
			// Match the active feature levels observed by the native settle hook.
			// Never request a shader compile or wait for an unfinished resource.
			bool bOwn = false, bInherited = false, bMissing = false, bPending = false, bError = false;
			UMaterialInterface::IterateOverActiveFeatureLevels([&](ERHIFeatureLevel::Type Level)
			{
				const FMaterialResource* Resource = UeAgentMaterialResource::Find(Material, Level);
				if (!Resource) { bMissing = true; return; }
				if (Resource->GetMaterialInterface() != &Material) { bInherited = true; return; }
				bOwn = true;
				const auto State = UeAgentMaterialResource::Observe(*Resource);
				bMissing |= State == UeAgentMaterialResource::ECompileState::Unavailable;
				bError |= State == UeAgentMaterialResource::ECompileState::Failed;
				bPending |= State == UeAgentMaterialResource::ECompileState::Pending;
			});
			if (bError) return TEXT("error");
			if (bPending) return TEXT("pending");
			if (bMissing) return TEXT("unavailable");
			if (!bOwn && bInherited) return TEXT("inherited");
			return bOwn && !bInherited ? TEXT("up_to_date") : TEXT("unknown");
		}
	}

	void Append(FJsonObject& Out, const FString& AssetPath)
	{
		// Native publication can replace the package and invalidate earlier pointers.
		const FString Path = UeAgentAuthoringAssetIdentity::ToObjectPath(AssetPath);
		UObject* Asset = Path.IsEmpty() ? nullptr : FindObject<UObject>(nullptr, *Path);
		if (!Asset && !Path.IsEmpty()) Asset = LoadObject<UObject>(nullptr, *Path);
		const TCHAR* Status = TEXT("unavailable");
		if (const auto* Blueprint = Cast<UBlueprint>(Asset)) Status = BlueprintStatus(*Blueprint);
#if !UE_VERSION_OLDER_THAN(5, 9, 0)
		else if (const auto* Rig = UeAgentRigAccess::Editor(Asset)) Status = RigStatus(*Rig);
#endif
		else if (auto* Material = Cast<UMaterialInterface>(Asset)) Status = MaterialStatus(*Material);
		else if (Asset && Asset->IsA<UMaterialFunctionInterface>()) Status = TEXT("not_applicable");
		else if (Asset && (Asset->IsA<UNiagaraSystem>() || Asset->IsA<UNiagaraEmitter>() || Asset->IsA<UNiagaraScript>()))
		{
			UeAgentNiagaraCompileValidation::AppendCompileReadback(Out, *Asset);
			return;
		}
		Out.SetStringField(TEXT("compile_status"), Status);
	}

	TFunction<TSharedPtr<FJsonObject>()> AfterBatch(FString AssetPath)
	{
		return [Path = MoveTemp(AssetPath)]()
		{
			auto Report = MakeShared<FJsonObject>();
			Append(*Report, Path);
			return Report;
		};
	}
}
