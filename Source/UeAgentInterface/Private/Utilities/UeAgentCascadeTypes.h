#pragma once

#include "Runtime/Launch/Resources/Version.h"

// The asset contract stays "subuv_animation"; UE moves the declaring
// package along with Cascade. Use the current class path for new bindings.
namespace UeAgentCascade
{
#if ENGINE_MAJOR_VERSION > 5 || (ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 9)
	inline constexpr auto SubUVAnimation = TEXT("/Script/CascadeRuntime.SubUVAnimation");
	inline constexpr auto ParticleSystemComponent = TEXT("/Script/CascadeRuntime.ParticleSystemComponent");
#else
	inline constexpr auto SubUVAnimation = TEXT("/Script/Engine.SubUVAnimation");
	inline constexpr auto ParticleSystemComponent = TEXT("/Script/Engine.ParticleSystemComponent");
#endif
}
