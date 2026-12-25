#pragma once

#include "Misc/EngineVersionComparison.h"
#include "MovieScene.h"
#include "MovieSceneBinding.h"
#include "MovieScenePossessable.h"
#include "MovieSceneSpawnable.h"

namespace UeAgentTimeline
{
// Keep the native name independent of display overrides. The track container
// no longer owns it in UE 5.7+. Saved authoring aliases remain keyed by GUID.
inline FString NativeBindingName(const UMovieScene& Scene, const FMovieSceneBinding& Binding)
{
#if UE_VERSION_OLDER_THAN(5, 7, 0)
	return Binding.GetName();
#else
	// Both GUID lookups are read-only but have no const overload in UE 5.9.
	UMovieScene& Lookup = const_cast<UMovieScene&>(Scene);
	const FGuid& Id = Binding.GetObjectGuid();
	if (const auto* Possessable = Lookup.FindPossessable(Id)) return Possessable->GetName();
	if (const auto* Spawnable = Lookup.FindSpawnable(Id)) return Spawnable->GetName();
	return FString();
#endif
}
}
