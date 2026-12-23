#pragma once

#include "CoreMinimal.h"

class FJsonObject;
class UStaticMesh;

namespace UE::UAI::DomainAdapters::ExternalImport::Factory
{
	TSharedPtr<FJsonObject> PreviewReimportSurfaces(UStaticMesh& Target, const FString& Source,
		const FString& Mode, int32 TriangleBudget);
}
