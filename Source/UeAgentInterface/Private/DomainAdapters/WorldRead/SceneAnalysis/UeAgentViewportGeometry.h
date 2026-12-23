#pragma once

#include "CoreMinimal.h"

class FJsonObject;
class UWorld;

namespace UE::UAI::SceneAnalysis
{
    struct FGeometry;

    /** Immutable, operation-owned readback. No UObject is accessed by the mathematics worker. */
    struct FViewportGeometryShape
    {
        FString Id, Actor, Label, Mesh, Representation;
        FMatrix44d Matrix = FMatrix44d::Identity;
        FBox Bounds = FBox(ForceInit);
        TSharedPtr<FGeometry, ESPMode::ThreadSafe> Geometry;
        TArray<FString> Limitations;
        int32 Instance = INDEX_NONE;
        bool bReliableRenderSurface = false;
    };

    struct FViewportGeometrySnapshot
    {
        FVector3d Eye = FVector3d::ZeroVector;
        FString WorldPath;
        TArray<FViewportGeometryShape> Shapes;
        TArray<TPair<FString,FBox>> UncapturedBounds;
        TArray<FString> Limitations;
        int32 InventoryCount = 0, InScopeCount = 0, CapturedCount = 0;
        int64 Triangles = 0, EstimatedBytes = 0;
        double CaptureSeconds = 0;
        bool bScopeComplete = true;
    };

    struct FViewportGeometryResult
    {
        TSharedPtr<FJsonObject> Details;
        int32 ConfirmedRegions = 0, SuspectedRegions = 0, AnalyzedShapes = 0;
        bool bComplete = false;
        double ComputeSeconds = 0;
    };

    /** Loaded inventory is filtered by the actual view and 50m eye neighborhood before triangle readback. */
    FViewportGeometrySnapshot CaptureViewportGeometry(UWorld& World, const FVector3d& Eye,
        const FMatrix44d& ViewProjection, bool bGameView);

    FViewportGeometryResult AnalyzeViewportGeometry(FViewportGeometrySnapshot Snapshot,
        const TFunction<bool()>& IsCancelled);
}
