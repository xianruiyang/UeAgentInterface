#pragma once

#include "CoreMinimal.h"
class FJsonObject;
class FJsonValue;

namespace UE::UAI::DomainAdapters::ModelingGeometry::Solid
{
	// The caller owns a private recipe copy. Named array elements address authored IDs.
	bool ApplyRecipeEdits(const TSharedPtr<FJsonObject>& Recipe,
		const TArray<TSharedPtr<FJsonValue>>& Changes, FString& Error);
}
