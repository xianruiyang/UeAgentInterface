#pragma once

#include "CoreMinimal.h"
#include "TriangleTypes.h"

namespace UE::UAI::AnimationSurface
{
    struct FVolumeFacePartition
    {
        double ResolvedFraction=0;
        int32 Regions=0, UnclassifiedRegions=0;
    };

    // Clip on the source triangle's barycentric lattice. Classification runs
    // only on disjoint inner polygons; the uncovered area stays unresolved.
    bool PartitionVolumeFace(const Geometry::FTriangle3d& Face, const TArray<Geometry::FTriangle3d>& Cutters,
        int32 LatticeBits, TFunctionRef<bool(const FVector3d&,double,const FVector3d&,uint8)> Classify,
        FVolumeFacePartition& Out);
}
