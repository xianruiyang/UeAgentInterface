#pragma once

#include "CoreMinimal.h"

namespace UE::UAI::SceneAnalysis
{
    struct FGeometry;

    struct FRegionOverlapFragment
    {
        int32 TriangleA = INDEX_NONE, TriangleB = INDEX_NONE;
        double AreaCm2 = 0, MinDistanceCm = 0, MaxDistanceCm = 0;
        bool bCoplanar = false;
        TArray<FVector3d> WorldPolygon;
    };

    struct FRegionOverlapStats
    {
        int64 VisitedA = 0, CandidateTriangles = 0, ClippedPairs = 0;
        int64 Coplanar = 0, Near = 0;
        bool bComplete = true, bCancelled = false;
    };

    // The worker owns lazy preparation. Full solid/planar analysis can subsequently
    // replace this tree; both paths use the same captured mesh and UE BVH.
    UEAGENTINTERFACE_API bool PrepareRegionIndex(FGeometry& Geometry, const TFunction<bool()>& Cancelled, FString& Error);

    // Each callback describes a positive-area convex fragment of one identified
    // triangle pair. A box is in world cm. Both sheets must lie inside it.
    UEAGENTINTERFACE_API FRegionOverlapStats QueryRegionPair(const FGeometry& A, const FMatrix44d& TransformA,
        const FGeometry& B, const FMatrix44d& TransformB, const FBox& WorldRegion,
        double NearCm, int64 CandidateBudget, bool bFirstConfirmed, const TFunction<bool()>& Cancelled,
        TFunctionRef<void(const FRegionOverlapFragment&)> OnFragment, bool bOppositeCullModes = false);
}
