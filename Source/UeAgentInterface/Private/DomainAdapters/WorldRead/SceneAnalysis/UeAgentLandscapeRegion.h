#pragma once
#include "CoreMinimal.h"

class ULandscapeComponent;
namespace UE::UAI::SceneAnalysis
{
    struct FGeometry;
    bool CaptureLandscapeRegion(ULandscapeComponent& Component, const FMatrix44d& Placement, const FBox& Bounds, const TArray<FBox>& Regions, FGeometry& Out,
        TFunctionRef<bool(int64,int64)> Reserve, FString& Error);
    FString LandscapeRegionRevision(const ULandscapeComponent& Component);
}
