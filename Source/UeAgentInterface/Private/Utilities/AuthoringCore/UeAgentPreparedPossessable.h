#pragma once

#include "Misc/EngineVersionComparison.h"
#include "MovieScene.h"
#include "MovieSceneBinding.h"
#include "MovieScenePossessable.h"

namespace UeAgentTimeline
{
	inline bool AddPreparedPossessable(UMovieScene& Scene, const FMovieScenePossessable& Prepared,
		const FString& Name, UClass* BoundClass)
	{
		const FGuid Guid = Prepared.GetGuid();
#if UE_VERSION_OLDER_THAN(5, 9, 0)
		Scene.AddPossessable(Prepared, FMovieSceneBinding(Guid, Name));
		return Scene.FindPossessable(Guid) != nullptr;
#else
		// MovieScene owns binding creation. ReplacePossessable updates both sorted tables.
		const FGuid Generated = Scene.AddPossessable(Name, BoundClass);
		if (!Generated.IsValid()) return false;
		if (Generated == Guid || Scene.ReplacePossessable(Generated, Prepared)) return true;
		Scene.RemovePossessable(Generated);
		return false;
#endif
	}
}
