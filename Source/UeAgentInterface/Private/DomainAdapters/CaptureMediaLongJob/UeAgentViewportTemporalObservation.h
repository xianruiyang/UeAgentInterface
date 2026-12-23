#pragma once

#include "CoreMinimal.h"
#include "Containers/StaticArray.h"

class FViewport;
class FSceneInterface;
class FJsonObject;

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
    /** Read-only conditions, not the renderer's private pass-selection result. */
    struct FViewportLightingView
    {
        static constexpr int32 ConsoleCount = 4;
        bool bObserved = false, bGameThreadObserved = false;
        double GameThreadSeconds = 0, RenderThreadSeconds = 0, ConsolePreparationSeconds = 0;
        uint64 GameThreadFrame = 0;
        TOptional<int32> GlobalIlluminationQuality;
        TOptional<uint32> GlobalIlluminationQualityFlags;
        int32 ReportedGlobalIlluminationQuality = 0;
        FString RHIName, FeatureLevelName, ShaderPlatformName;
        int32 FeatureLevel = 0, ShaderPlatform = 0, GIMethod = 0;
        bool bGISelectedLumen = false, bHasViewState = false;
        bool bReflectionCapture = false, bPlanarReflection = false;
        bool bLighting = false, bDirectLighting = false, bDiffuse = false;
        bool bGlobalIllumination = false, bLumenGlobalIllumination = false;
        bool bPathTracing = false, bRayTracingDebug = false;
        bool bPostProcessing = false, bEyeAdaptation = false, bLocalExposure = false;
        bool bVisualizeLocalExposure = false, bFixedExposure = false;
        float FixedEV100 = 0, AutoExposureMin = 0, AutoExposureMax = 0, AutoExposureBias = 0;
        int32 AutoExposureMethod = 0, LocalExposureMethod = 0;
        float LocalHighlightContrast = 0, LocalShadowContrast = 0, LocalDetailStrength = 0;
        bool bLocalHighlightCurve = false, bLocalShadowCurve = false;
        TStaticArray<TOptional<int32>, ConsoleCount> ConsoleValues;
        TStaticArray<TOptional<uint32>, ConsoleCount> ConsolePreparationFlags;
        TSharedPtr<FJsonObject> ToJson(bool bRenderViewBound) const;
    };

    /** POD copied from the actual view used by one Draw/readback; never a CVar guess. */
    struct FViewportTemporalView
    {
        uint64 EngineFrame = 0, FamilyFrameCounter = 0;
        uint32 FamilyFrame = 0, ViewKey = 0;
        int32 MatchingFamilies = 0, MatchingViews = 0, InternalRectObservations = 0;
        FIntRect OutputRect = FIntRect(0, 0, 0, 0), InternalRect = FIntRect(0, 0, 0, 0);
        FMatrix ViewMatrix = FMatrix::Identity, ProjectionNoJitter = FMatrix::Identity;
        FVector2D Jitter = FVector2D::ZeroVector;
        int32 AntiAliasingMethod = 0, ScreenPercentageMethod = 0;
        double FamilyRealTimeSeconds = 0, DeltaRealTimeSeconds = 0;
        bool bCameraCut = false, bExternalTemporalUpscaler = false, bStereoView = false;
        bool bObserverCopyPossible = false;
        // Evidence only: retain the existing flicker comparability contract.
        static constexpr int32 ShadowConsoleCount = 6;
        TStaticArray<TOptional<int32>, ShadowConsoleCount> ShadowConsoleValues;
        TStaticArray<TOptional<uint32>, ShadowConsoleCount> ShadowConsolePreparationFlags;
        double ShadowConsolePreparationSeconds = 0;
        double ShadowConsoleRenderThreadSeconds = 0;
        bool bShadowConsoleObserved = false, bDynamicShadows = false, bVisualizeVirtualShadowMap = false;
        FViewportLightingView Lighting;
        bool IsRenderViewBound() const;
        bool IsBound() const;
        bool IsComparableTo(const FViewportTemporalView& Before) const;
        TSharedPtr<FJsonObject> ToJson() const;
    };

    /** One operation owns the registered extension; only an armed Draw is observed. */
    class FViewportTemporalObservation final
    {
    public:
        FViewportTemporalObservation(FViewport& Viewport, FSceneInterface* Scene, bool bObserveInternalRect = true);
        ~FViewportTemporalObservation();
        void Arm(uint64 EngineFrame);
        FViewportTemporalView CompleteReadback();
    private:
        class FImpl;
        TUniquePtr<FImpl> Impl;
    };
}
