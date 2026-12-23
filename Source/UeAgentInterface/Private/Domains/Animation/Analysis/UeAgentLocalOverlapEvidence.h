#pragma once

#include "CoreMinimal.h"

namespace UE::UAI::AnimationSurface
{
    using FBoneScores = TMap<int32,double>;

    struct FLocalSegment
    {
        int32 Face[2];
        FVector3d End[2];
        uint8 ClippedEnds=0;
    };
    struct FLocalFaceMeasure
    {
        FVector3d KnownMoment=FVector3d::ZeroVector, ActiveMoment=FVector3d::ZeroVector;
        double Area=0, ActiveFraction=0, InactiveFraction=0;
        uint8 PositiveEdges=0;
        bool WholeActive=false, PartitionAllActive=false;
    };
    struct FLocalGeometry
    {
        TArray<FLocalSegment> Segments;
        TArray<FLocalFaceMeasure> Measures;
        TArray<FIntPoint> InteriorCuts;
        TSet<FIntPoint> FoldCuts;
        int64 ClassifiedPatches=0;
        TMap<int32,double> EmbeddedVolumeLower;
        double PairOverlapUpper=0;
    };
    enum class ELocalPriority : uint8 { PriorityReview, RegularReview, AboveLightUnresolved, Unresolved, Observe, Count };
    constexpr int32 LocalPriorityCount=int32(ELocalPriority::Count);
    constexpr double PrioritySurfacePercent=5., ObserveSurfacePercent=1.;
    constexpr double ObserveThinVolumePercent=0.1;
    struct FLocalSide
    {
        FBoneScores LineBones;
        double SupportArea=0, LowerArea=0, UpperArea=0, LowerPercent=0, UpperPercent=0;
        double ShellVolumeUpperPercent=-1.;
        double DirectArea=0, ExtendedArea=0, WithheldCompetingArea=0, WithheldUncertainArea=0;
    };
    struct FLocalFootprint
    {
        FLocalSide Side[2];
        ELocalPriority Priority=ELocalPriority::Unresolved;
        bool Measured=false, CompleteContour=false, ConsistentSides=true, ThinByVolume=false;
        int32 SegmentCount=0, WitnessFace[2]{INDEX_NONE,INDEX_NONE};
        int32 UnmatchedEnds=0, AmbiguousEnds=0, ExactSegments=0;
        double Length=0, WitnessLength=0;
        FVector3d Witness=FVector3d::ZeroVector;
    };
    struct FLocalPoseEvent
    {
        FLocalFootprint Footprint;
        TArray<FIntPoint> FacePairs;
    };
}
