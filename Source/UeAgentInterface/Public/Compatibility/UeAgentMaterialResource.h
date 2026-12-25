#pragma once

#include "Materials/MaterialInterface.h"
#include "MaterialShared.h"
#include "Misc/EngineVersionComparison.h"
#if !UE_VERSION_OLDER_THAN(5, 7, 0)
#include "RHIGlobals.h"
#endif

namespace UeAgentMaterialResource
{
	enum class ECompileState : uint8 { Ready, Pending, Failed, Unavailable };

	// Observe the material's own game-thread resource without queuing shader
	// jobs or waiting for other materials. Shared by apply and diagnostics.
	inline ECompileState Observe(const FMaterialResource& Resource)
	{
		if (!Resource.IsCompilationFinished()) return ECompileState::Pending;
		if (!Resource.GetCompileErrors().IsEmpty()) return ECompileState::Failed;
		const FMaterialShaderMap* Map = Resource.GetGameThreadShaderMap();
		if (!Map) return ECompileState::Unavailable;
		if (Map->CompiledSuccessfully()) return ECompileState::Ready;
		if (Map->IsCompilationFinalized()) return ECompileState::Failed;
#if !UE_VERSION_OLDER_THAN(5, 9, 0)
		// With material-map DDC disabled, UE may publish a complete rendering
		// clone without setting the global map's two finalization flags. Require
		// the material's own complete shader set on a non-compiling map.
		if (Map->GetCompilingId() == 0 &&
			Resource.IsGameThreadShaderMapComplete() && Map->IsValidForRendering())
			return ECompileState::Ready;
#endif
		return ECompileState::Pending;
	}

	inline const TCHAR* CompileStatus(ECompileState State)
	{
		switch (State)
		{
		case ECompileState::Ready: return TEXT("up_to_date");
		case ECompileState::Pending: return TEXT("pending");
		case ECompileState::Failed: return TEXT("error");
		default: return TEXT("unavailable");
		}
	}

	// UE 5.9 retains the feature-level overload as a final null-returning stub.
	// Diagnostics also visit levels not mapped to a platform on this device.
	inline FMaterialResource* Find(UMaterialInterface& Material, ERHIFeatureLevel::Type Level,
		EMaterialQualityLevel::Type Quality = EMaterialQualityLevel::Num)
	{
#if UE_VERSION_OLDER_THAN(5, 7, 0)
		return Material.GetMaterialResource(Level, Quality);
#else
		const EShaderPlatform Platform = GetFeatureLevelShaderPlatform(Level);
		return Platform == SP_NumPlatforms ? nullptr : Material.GetMaterialResource(Platform, Quality);
#endif
	}
}
