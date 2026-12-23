#include "DomainAdapters/CaptureMediaLongJob/UeAgentViewportTemporalObservation.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "DynamicRHI.h"
#include "Engine/Scene.h"
#include "HAL/CriticalSection.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "Misc/ScopeLock.h"
#include "PostProcess/PostProcessMaterialInputs.h"
#include "RHIStrings.h"
#include "Scalability.h"
#include "SceneManagement.h"
#include "SceneView.h"
#include "SceneViewExtension.h"
#include "SceneViewExtensionContext.h"
#include "ScreenPass.h"
#include "StereoRendering.h"
#include "UnrealClient.h"

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
    namespace
    {
        constexpr const TCHAR* ShadowConsoleNames[] = {
            TEXT("r.Shadow.Virtual.Enable"),
            TEXT("r.Shadow.Virtual.SMRT.AdaptiveRayCount"),
            TEXT("r.Shadow.Virtual.SMRT.RayCountLocal"),
            TEXT("r.Shadow.Virtual.SMRT.SamplesPerRayLocal"),
            TEXT("r.Shadow.Virtual.OnePassProjection"),
            TEXT("r.Shadow.Virtual.OnePassProjection.MaxLightsPerPixel")};
        static_assert(UE_ARRAY_COUNT(ShadowConsoleNames) == FViewportTemporalView::ShadowConsoleCount);

        constexpr const TCHAR* LightingConsoleNames[] = {
            TEXT("r.Lumen.DiffuseIndirect.Allow"),
            TEXT("r.EyeAdaptationQuality"),
            TEXT("r.EyeAdaptation.MethodOverride"),
            TEXT("r.DefaultFeature.AutoExposure.ExtendDefaultLuminanceRange")};
        static_assert(UE_ARRAY_COUNT(LightingConsoleNames) == FViewportLightingView::ConsoleCount);

        class FTemporalDrawBinding final : public ISceneViewFamilyExtentionData
        {
        public:
            inline static constexpr TCHAR GSubclassIdentifier[] = TEXT("UAI.ViewportTemporalDrawBinding");
            const void* Owner = nullptr;
            uint64 Serial = 0;
            FViewportLightingView Lighting;
            virtual const TCHAR* GetSubclassIdentifier() const override { return GSubclassIdentifier; }
        };

        TArray<TSharedPtr<FJsonValue>> RectValues(const FIntRect& Rect)
        {
            return {MakeShared<FJsonValueNumber>(Rect.Min.X), MakeShared<FJsonValueNumber>(Rect.Min.Y),
                MakeShared<FJsonValueNumber>(Rect.Width()), MakeShared<FJsonValueNumber>(Rect.Height())};
        }

        class FTemporalViewExtension final : public FSceneViewExtensionBase
        {
        public:
            FTemporalViewExtension(const FAutoRegister& AutoRegister, FViewport* InViewport, FSceneInterface* InScene, bool bInObserveInternalRect)
                : FSceneViewExtensionBase(AutoRegister), Viewport(InViewport), Scene(InScene), bObserveInternalRect(bInObserveInternalRect)
            {
                // Resolve stable Engine registrations on GT; the hook only reads
                // their render-thread data, never ini/defaults or GT values.
                ShadowConsolePreparationSeconds = FPlatformTime::Seconds();
                for (int32 I = 0; I < FViewportTemporalView::ShadowConsoleCount; ++I)
                {
                    auto* Control = IConsoleManager::Get().FindConsoleVariable(ShadowConsoleNames[I]);
                    ShadowConsoleData[I] = nullptr;
                    if (Control)
                    {
                        ShadowConsolePreparationFlags[I] = Control->GetFlags();
                        if (Control->TestFlags(ECVF_RenderThreadSafe))
                            ShadowConsoleData[I] = Control->AsVariableInt();
                    }
                }
                LightingConsolePreparationSeconds = FPlatformTime::Seconds();
                for (int32 I = 0; I < FViewportLightingView::ConsoleCount; ++I)
                {
                    auto* Control = IConsoleManager::Get().FindConsoleVariable(LightingConsoleNames[I]);
                    LightingConsoleData[I] = nullptr;
                    if (Control)
                    {
                        LightingConsolePreparationFlags[I] = Control->GetFlags();
                        if (Control->TestFlags(ECVF_RenderThreadSafe))
                            LightingConsoleData[I] = Control->AsVariableInt();
                    }
                }
            }

            void Arm(uint64 Frame)
            {
                FScopeLock Lock(&Mutex);
                ++Token;
                bArmed = true;
                Observation = {};
                Observation.EngineFrame = Frame;
            }

            FViewportTemporalView Complete()
            {
                // The original ReadPixels has synchronized rendering for this Draw.
                FScopeLock Lock(&Mutex);
                bArmed = false;
                return Observation;
            }

            virtual bool IsActiveThisFrame_Internal(const FSceneViewExtensionContext& Context) const override
            {
                FScopeLock Lock(&Mutex);
                // UE's viewport context constructor intentionally leaves Scene null.
                // The actual family below must still match both target and scene.
                // EditorViewportClient sets bStereoEnabled=true for all editor
                // contexts. Reject actual stereo views below, not this capability flag.
                return bArmed && Context.Viewport == Viewport && (!Context.Scene || Context.Scene == Scene);
            }

            virtual void SetupViewFamily(FSceneViewFamily& Family) override
            {
                FScopeLock Lock(&Mutex);
                if (!bArmed || Family.RenderTarget != Viewport || Family.Scene != Scene) return;
                // Renderer copies FSceneViewFamily and redirects FViewInfo::Family.
                // Its public extension data is copied with it; the GT stack address
                // is therefore not a valid request binding on the render thread.
                auto* Binding = Family.GetOrCreateExtentionData<FTemporalDrawBinding>();
                Binding->Owner = this;
                Binding->Serial = Token;
                auto& Lighting = Binding->Lighting;
                Lighting = {};
                Lighting.bGameThreadObserved = true;
                Lighting.GameThreadSeconds = FPlatformTime::Seconds();
                Lighting.GameThreadFrame = GFrameCounter;
                Lighting.ReportedGlobalIlluminationQuality = Scalability::GetQualityLevels().GlobalIlluminationQuality;
                // GetQualityLevels deliberately returns the saved quality while
                // temporary editor overrides are active. Record the live sg value
                // separately on GT; never read this non-RT-safe CVar on RT.
                if (auto* Control = IConsoleManager::Get().FindConsoleVariable(TEXT("sg.GlobalIlluminationQuality")))
                {
                    Lighting.GlobalIlluminationQualityFlags = Control->GetFlags();
                    if (auto* Data = Control->AsVariableInt())
                        Lighting.GlobalIlluminationQuality = Data->GetValueOnGameThread();
                }
                if (GDynamicRHI) Lighting.RHIName = GDynamicRHI->GetName();
                ++Observation.MatchingFamilies;
            }

            virtual void PreRenderView_RenderThread(FRDGBuilder&, FSceneView& View) override
            {
                FScopeLock Lock(&Mutex);
                if (!Matches(View)) return;
                ++Observation.MatchingViews;
                Observation.FamilyFrame = View.Family->FrameNumber;
                Observation.FamilyFrameCounter = View.Family->FrameCounter;
                Observation.FamilyRealTimeSeconds = View.Family->Time.GetRealTimeSeconds();
                Observation.DeltaRealTimeSeconds = View.Family->Time.GetDeltaRealTimeSeconds();
                Observation.ViewKey = View.GetViewKey();
                Observation.OutputRect = View.UnscaledViewRect;
                Observation.ViewMatrix = View.ViewMatrices.GetViewMatrix();
                Observation.ProjectionNoJitter = View.ViewMatrices.GetProjectionNoAAMatrix();
                Observation.Jitter = View.ViewMatrices.GetTemporalAAJitter();
                Observation.AntiAliasingMethod = static_cast<int32>(View.AntiAliasingMethod);
                Observation.ScreenPercentageMethod = static_cast<int32>(View.PrimaryScreenPercentageMethod);
                Observation.bCameraCut = View.bCameraCut;
                Observation.bStereoView = IStereoRendering::IsStereoEyeView(View);
                Observation.bExternalTemporalUpscaler = View.Family->GetTemporalUpscalerInterface() != nullptr;
                Observation.ShadowConsoleRenderThreadSeconds = FPlatformTime::Seconds();
                Observation.ShadowConsolePreparationSeconds = ShadowConsolePreparationSeconds;
                Observation.ShadowConsolePreparationFlags = ShadowConsolePreparationFlags;
                Observation.bShadowConsoleObserved = true;
                Observation.bDynamicShadows = View.Family->EngineShowFlags.DynamicShadows;
                Observation.bVisualizeVirtualShadowMap = View.Family->EngineShowFlags.VisualizeVirtualShadowMap;
                for (int32 I = 0; I < FViewportTemporalView::ShadowConsoleCount; ++I)
                    Observation.ShadowConsoleValues[I] = ShadowConsoleData[I]
                        ? TOptional<int32>(ShadowConsoleData[I]->GetValueOnRenderThread()) : TOptional<int32>();
                const auto* Binding = View.Family->GetExtentionData<FTemporalDrawBinding>();
                auto& Lighting = Observation.Lighting;
                Lighting = Binding->Lighting;
                Lighting.bObserved = true;
                Lighting.RenderThreadSeconds = FPlatformTime::Seconds();
                Lighting.ConsolePreparationSeconds = LightingConsolePreparationSeconds;
                Lighting.ConsolePreparationFlags = LightingConsolePreparationFlags;
                for (int32 I = 0; I < FViewportLightingView::ConsoleCount; ++I)
                    Lighting.ConsoleValues[I] = LightingConsoleData[I]
                        ? TOptional<int32>(LightingConsoleData[I]->GetValueOnRenderThread()) : TOptional<int32>();
                Lighting.FeatureLevel = static_cast<int32>(View.GetFeatureLevel());
                Lighting.FeatureLevelName = LexToString(View.GetFeatureLevel());
                Lighting.ShaderPlatform = static_cast<int32>(View.GetShaderPlatform());
                Lighting.ShaderPlatformName = LexToString(View.GetShaderPlatform(), false);
                Lighting.bHasViewState = View.State != nullptr;
                Lighting.bReflectionCapture = View.bIsReflectionCapture;
                Lighting.bPlanarReflection = View.bIsPlanarReflection;
                const auto& Flags = View.Family->EngineShowFlags;
                Lighting.bLighting = Flags.Lighting;
                Lighting.bDirectLighting = Flags.DirectLighting;
                Lighting.bDiffuse = Flags.Diffuse;
                Lighting.bGlobalIllumination = Flags.GlobalIllumination;
                Lighting.bLumenGlobalIllumination = Flags.LumenGlobalIllumination;
                Lighting.bPathTracing = Flags.PathTracing;
                Lighting.bRayTracingDebug = Flags.RayTracingDebug;
                Lighting.bPostProcessing = Flags.PostProcessing;
                Lighting.bEyeAdaptation = Flags.EyeAdaptation;
                Lighting.bLocalExposure = Flags.LocalExposure;
                Lighting.bVisualizeLocalExposure = Flags.VisualizeLocalExposure;
                Lighting.bFixedExposure = View.Family->ExposureSettings.bFixed;
                Lighting.FixedEV100 = View.Family->ExposureSettings.FixedEV100;
                const auto& PP = View.FinalPostProcessSettings;
                Lighting.GIMethod = static_cast<int32>(PP.DynamicGlobalIlluminationMethod);
                Lighting.bGISelectedLumen = PP.DynamicGlobalIlluminationMethod == EDynamicGlobalIlluminationMethod::Lumen;
                Lighting.AutoExposureMethod = static_cast<int32>(PP.AutoExposureMethod);
                Lighting.AutoExposureMin = PP.AutoExposureMinBrightness;
                Lighting.AutoExposureMax = PP.AutoExposureMaxBrightness;
                Lighting.AutoExposureBias = PP.AutoExposureBias;
                Lighting.LocalExposureMethod = static_cast<int32>(PP.LocalExposureMethod);
                Lighting.LocalHighlightContrast = PP.LocalExposureHighlightContrastScale;
                Lighting.LocalShadowContrast = PP.LocalExposureShadowContrastScale;
                Lighting.LocalDetailStrength = PP.LocalExposureDetailStrength;
                Lighting.bLocalHighlightCurve = PP.LocalExposureHighlightContrastCurve != nullptr;
                Lighting.bLocalShadowCurve = PP.LocalExposureShadowContrastCurve != nullptr;
            }

            virtual void SubscribeToPostProcessingPass(EPostProcessingPass Pass, const FSceneView& View,
                FPostProcessingPassDelegateArray& Callbacks, bool) override
            {
                FScopeLock Lock(&Mutex);
                if (bObserveInternalRect && Pass == EPostProcessingPass::AfterDOF && Matches(View))
                    Callbacks.Add(FPostProcessingPassDelegate::CreateRaw(this, &FTemporalViewExtension::ObserveInternalRect));
            }

        private:
            bool Matches(const FSceneView& View) const
            {
                const auto* Binding = View.Family->GetExtentionData<FTemporalDrawBinding>();
                return bArmed && Binding && Binding->Owner == this && Binding->Serial == Token
                    && View.Family->RenderTarget == Viewport && View.Family->Scene == Scene;
            }

            FScreenPassTexture ObserveInternalRect(FRDGBuilder& GraphBuilder, const FSceneView& View,
                const FPostProcessMaterialInputs& Inputs)
            {
                {
                    FScopeLock Lock(&Mutex);
                    if (Matches(View))
                    {
                        ++Observation.InternalRectObservations;
                        Observation.InternalRect = Inputs.GetInput(EPostProcessMaterialInput::SceneColor).ViewRect;
                        // Public passthrough can copy for an override target/array slice.
                        // Record the possible disturbance rather than promising a free hook.
                        Observation.bObserverCopyPossible = true;
                    }
                }
                return Inputs.ReturnUntouchedSceneColorForPostProcessing(GraphBuilder);
            }

            FViewport* const Viewport;
            FSceneInterface* const Scene;
            const bool bObserveInternalRect;
            mutable FCriticalSection Mutex;
            bool bArmed = false;
            uint64 Token = 0;
            FViewportTemporalView Observation;
            TStaticArray<TConsoleVariableData<int32>*, FViewportTemporalView::ShadowConsoleCount> ShadowConsoleData;
            TStaticArray<TOptional<uint32>, FViewportTemporalView::ShadowConsoleCount> ShadowConsolePreparationFlags;
            double ShadowConsolePreparationSeconds = 0;
            TStaticArray<TConsoleVariableData<int32>*, FViewportLightingView::ConsoleCount> LightingConsoleData;
            TStaticArray<TOptional<uint32>, FViewportLightingView::ConsoleCount> LightingConsolePreparationFlags;
            double LightingConsolePreparationSeconds = 0;
        };
    }

    TSharedPtr<FJsonObject> FViewportLightingView::ToJson(bool bRenderViewBound) const
    {
        auto Json = MakeShared<FJsonObject>();
        Json->SetBoolField(TEXT("observed"), bObserved);
        Json->SetBoolField(TEXT("bound_to_primary_render_view"), bRenderViewBound);
        if (!bObserved) return Json;
        Json->SetStringField(TEXT("source"), TEXT("actual FSceneView at PreRenderView_RenderThread; GT conditions carried by the same family draw binding"));
        Json->SetNumberField(TEXT("render_thread_monotonic_seconds"), RenderThreadSeconds);
        auto GT = MakeShared<FJsonObject>();
        GT->SetBoolField(TEXT("observed"), bGameThreadObserved);
        if (bGameThreadObserved)
        {
            GT->SetStringField(TEXT("source"), TEXT("SetupViewFamily on game thread; raw sg is distinct from Scalability::GetQualityLevels saved state during temporary overrides"));
            GT->SetNumberField(TEXT("engine_frame_number"), static_cast<double>(GameThreadFrame));
            GT->SetNumberField(TEXT("observed_at_monotonic_seconds"), GameThreadSeconds);
            if (GlobalIlluminationQuality.IsSet()) GT->SetNumberField(TEXT("sg.GlobalIlluminationQuality"), GlobalIlluminationQuality.GetValue());
            else GT->SetField(TEXT("sg.GlobalIlluminationQuality"), MakeShared<FJsonValueNull>());
            if (GlobalIlluminationQualityFlags.IsSet()) GT->SetNumberField(TEXT("sg.GlobalIlluminationQuality_flags"), GlobalIlluminationQualityFlags.GetValue());
            GT->SetNumberField(TEXT("scalability_reported_global_illumination_quality"), ReportedGlobalIlluminationQuality);
            if (!RHIName.IsEmpty()) GT->SetStringField(TEXT("rhi_name"), RHIName);
        }
        Json->SetObjectField(TEXT("game_thread_conditions"), GT);
        Json->SetNumberField(TEXT("feature_level"), FeatureLevel);
        Json->SetStringField(TEXT("feature_level_name"), FeatureLevelName);
        Json->SetNumberField(TEXT("shader_platform"), ShaderPlatform);
        Json->SetStringField(TEXT("shader_platform_name"), ShaderPlatformName);
        Json->SetBoolField(TEXT("has_view_state"), bHasViewState);
        Json->SetBoolField(TEXT("is_reflection_capture"), bReflectionCapture);
        Json->SetBoolField(TEXT("is_planar_reflection"), bPlanarReflection);
        Json->SetNumberField(TEXT("final_post_process_gi_method"), GIMethod);
        Json->SetBoolField(TEXT("final_post_process_gi_selects_lumen"), bGISelectedLumen);
        auto Flags = MakeShared<FJsonObject>();
        Flags->SetBoolField(TEXT("Lighting"), bLighting);
        Flags->SetBoolField(TEXT("DirectLighting"), bDirectLighting);
        Flags->SetBoolField(TEXT("Diffuse"), bDiffuse);
        Flags->SetBoolField(TEXT("GlobalIllumination"), bGlobalIllumination);
        Flags->SetBoolField(TEXT("LumenGlobalIllumination"), bLumenGlobalIllumination);
        Flags->SetBoolField(TEXT("PathTracing"), bPathTracing);
        Flags->SetBoolField(TEXT("RayTracingDebug"), bRayTracingDebug);
        Flags->SetBoolField(TEXT("PostProcessing"), bPostProcessing);
        Flags->SetBoolField(TEXT("EyeAdaptation"), bEyeAdaptation);
        Flags->SetBoolField(TEXT("LocalExposure"), bLocalExposure);
        Flags->SetBoolField(TEXT("VisualizeLocalExposure"), bVisualizeLocalExposure);
        Json->SetObjectField(TEXT("view_family_show_flags"), Flags);
        auto Values = MakeShared<FJsonObject>();
        auto PreparationFlags = MakeShared<FJsonObject>();
        for (int32 I = 0; I < ConsoleCount; ++I)
        {
            if (ConsoleValues[I].IsSet()) Values->SetNumberField(LightingConsoleNames[I], ConsoleValues[I].GetValue());
            else Values->SetField(LightingConsoleNames[I], MakeShared<FJsonValueNull>());
            if (ConsolePreparationFlags[I].IsSet()) PreparationFlags->SetNumberField(LightingConsoleNames[I], ConsolePreparationFlags[I].GetValue());
        }
        Json->SetObjectField(TEXT("render_thread_console_values"), Values);
        Json->SetObjectField(TEXT("console_flags_at_game_thread_preparation_only"), PreparationFlags);
        Json->SetNumberField(TEXT("console_preparation_monotonic_seconds"), ConsolePreparationSeconds);
        auto Exposure = MakeShared<FJsonObject>();
        Exposure->SetBoolField(TEXT("view_family_fixed_exposure"), bFixedExposure);
        if (bFixedExposure) Exposure->SetNumberField(TEXT("view_family_fixed_ev100"), FixedEV100);
        Exposure->SetNumberField(TEXT("final_post_process_auto_exposure_method"), AutoExposureMethod);
        Exposure->SetNumberField(TEXT("final_post_process_min_brightness"), AutoExposureMin);
        Exposure->SetNumberField(TEXT("final_post_process_max_brightness"), AutoExposureMax);
        Exposure->SetNumberField(TEXT("final_post_process_exposure_bias"), AutoExposureBias);
        Exposure->SetNumberField(TEXT("final_post_process_local_exposure_method"), LocalExposureMethod);
        Exposure->SetNumberField(TEXT("local_highlight_contrast"), LocalHighlightContrast);
        Exposure->SetNumberField(TEXT("local_shadow_contrast"), LocalShadowContrast);
        Exposure->SetNumberField(TEXT("local_detail_strength"), LocalDetailStrength);
        Exposure->SetBoolField(TEXT("has_local_highlight_curve"), bLocalHighlightCurve);
        Exposure->SetBoolField(TEXT("has_local_shadow_curve"), bLocalShadowCurve);
        Json->SetObjectField(TEXT("exposure_conditions"), Exposure);
        Json->SetStringField(TEXT("not_observed"), TEXT("renderer-private Lumen platform/tracing-data and final-pass decisions; per-pixel GI; effective exposure method after renderer overrides, current histogram/exposure output and evaluated local-exposure curves; unavailable console reads are null, not disabled"));
        return Json;
    }

    bool FViewportTemporalView::IsRenderViewBound() const
    {
        return MatchingFamilies == 1 && MatchingViews == 1
            && FamilyFrameCounter == EngineFrame && !bStereoView && OutputRect.Area() > 0;
    }

    bool FViewportTemporalView::IsBound() const
    {
        return IsRenderViewBound() && InternalRectObservations == 1 && InternalRect.Area() > 0;
    }

    bool FViewportTemporalView::IsComparableTo(const FViewportTemporalView& Before) const
    {
        return IsBound() && Before.IsBound() && EngineFrame > Before.EngineFrame && FamilyFrame != Before.FamilyFrame
            && ViewKey == Before.ViewKey && OutputRect == Before.OutputRect && InternalRect == Before.InternalRect
            && ViewMatrix.Equals(Before.ViewMatrix, 1.e-7) && ProjectionNoJitter.Equals(Before.ProjectionNoJitter, 1.e-7)
            && AntiAliasingMethod == Before.AntiAliasingMethod && ScreenPercentageMethod == Before.ScreenPercentageMethod
            && bExternalTemporalUpscaler == Before.bExternalTemporalUpscaler && !bCameraCut;
    }

    TSharedPtr<FJsonObject> FViewportTemporalView::ToJson() const
    {
        auto Json = MakeShared<FJsonObject>();
        Json->SetNumberField(TEXT("engine_frame_number"), static_cast<double>(EngineFrame));
        Json->SetNumberField(TEXT("family_frame_counter"), static_cast<double>(FamilyFrameCounter));
        Json->SetNumberField(TEXT("family_frame_number"), FamilyFrame);
        Json->SetNumberField(TEXT("family_real_time_seconds"), FamilyRealTimeSeconds);
        Json->SetNumberField(TEXT("family_delta_real_time_seconds"), DeltaRealTimeSeconds);
        Json->SetNumberField(TEXT("matching_families"), MatchingFamilies);
        Json->SetNumberField(TEXT("matching_views"), MatchingViews);
        Json->SetNumberField(TEXT("internal_rect_observations"), InternalRectObservations);
        Json->SetBoolField(TEXT("readback_bound"), IsBound());
        Json->SetBoolField(TEXT("render_view_bound"), IsRenderViewBound());
        Json->SetNumberField(TEXT("view_key"), ViewKey);
        Json->SetArrayField(TEXT("output_rect_xywh"), RectValues(OutputRect));
        Json->SetArrayField(TEXT("internal_rect_xywh"), RectValues(InternalRect));
        Json->SetNumberField(TEXT("anti_aliasing_method"), AntiAliasingMethod);
        Json->SetNumberField(TEXT("primary_screen_percentage_method"), ScreenPercentageMethod);
        Json->SetBoolField(TEXT("external_temporal_upscaler"), bExternalTemporalUpscaler);
        Json->SetArrayField(TEXT("temporal_jitter"), {MakeShared<FJsonValueNumber>(Jitter.X), MakeShared<FJsonValueNumber>(Jitter.Y)});
        TArray<TSharedPtr<FJsonValue>> ViewValues, ProjectionValues;
        for (int32 Row = 0; Row != 4; ++Row)
            for (int32 Column = 0; Column != 4; ++Column)
            {
                ViewValues.Add(MakeShared<FJsonValueNumber>(ViewMatrix.M[Row][Column]));
                ProjectionValues.Add(MakeShared<FJsonValueNumber>(ProjectionNoJitter.M[Row][Column]));
            }
        Json->SetArrayField(TEXT("view_matrix"), ViewValues);
        Json->SetArrayField(TEXT("projection_no_jitter"), ProjectionValues);
        Json->SetBoolField(TEXT("camera_cut"), bCameraCut);
        Json->SetBoolField(TEXT("stereo_view"), bStereoView);
        Json->SetBoolField(TEXT("observer_passthrough_copy_possible"), bObserverCopyPossible);
        Json->SetField(TEXT("view_state_history_index"), MakeShared<FJsonValueNull>());
        Json->SetStringField(TEXT("history_index_unavailable_reason"), TEXT("not_exposed_by_public_view_state_interface"));
        auto Shadow = MakeShared<FJsonObject>();
        Shadow->SetBoolField(TEXT("observed"), bShadowConsoleObserved);
        Shadow->SetBoolField(TEXT("bound_to_primary_render_view"), IsRenderViewBound());
        Shadow->SetStringField(TEXT("source"), TEXT("IConsoleManager integer render-thread shadow data at PreRenderView_RenderThread"));
        Shadow->SetStringField(TEXT("thread"), TEXT("render_thread"));
        if (bShadowConsoleObserved)
        {
            Shadow->SetNumberField(TEXT("observed_at_monotonic_seconds"), ShadowConsoleRenderThreadSeconds);
            Shadow->SetNumberField(TEXT("flags_prepared_at_game_thread_monotonic_seconds"), ShadowConsolePreparationSeconds);
            auto Values = MakeShared<FJsonObject>();
            auto Flags = MakeShared<FJsonObject>();
            for (int32 I = 0; I < ShadowConsoleCount; ++I)
            {
                if (ShadowConsoleValues[I].IsSet()) Values->SetNumberField(ShadowConsoleNames[I], ShadowConsoleValues[I].GetValue());
                else Values->SetField(ShadowConsoleNames[I], MakeShared<FJsonValueNull>());
                if (ShadowConsolePreparationFlags[I].IsSet()) Flags->SetNumberField(ShadowConsoleNames[I], ShadowConsolePreparationFlags[I].GetValue());
                else Flags->SetField(ShadowConsoleNames[I], MakeShared<FJsonValueNull>());
            }
            Shadow->SetObjectField(TEXT("global_console_values"), Values);
            Shadow->SetObjectField(TEXT("flags_at_game_thread_preparation_only"), Flags);
            Shadow->SetBoolField(TEXT("view_family_dynamic_shadows"), bDynamicShadows);
            Shadow->SetBoolField(TEXT("view_family_visualize_virtual_shadow_map"), bVisualizeVirtualShadowMap);
        }
        Shadow->SetStringField(TEXT("not_observed"), TEXT("renderer-frozen VSM array enabled/allocation, actual OnePass pass use, per-pixel light list and hard-lookup overflow"));
        Json->SetObjectField(TEXT("shadow_runtime"), Shadow);
        Json->SetObjectField(TEXT("lighting_runtime"), Lighting.ToJson(IsRenderViewBound()));
        return Json;
    }

    class FViewportTemporalObservation::FImpl
    {
    public:
        TSharedPtr<FTemporalViewExtension, ESPMode::ThreadSafe> Extension;
    };

    FViewportTemporalObservation::FViewportTemporalObservation(FViewport& Viewport, FSceneInterface* Scene, bool bObserveInternalRect) : Impl(MakeUnique<FImpl>())
    {
        Impl->Extension = FSceneViewExtensions::NewExtension<FTemporalViewExtension>(&Viewport, Scene, bObserveInternalRect);
    }
    FViewportTemporalObservation::~FViewportTemporalObservation() = default;
    void FViewportTemporalObservation::Arm(uint64 EngineFrame) { Impl->Extension->Arm(EngineFrame); }
    FViewportTemporalView FViewportTemporalObservation::CompleteReadback() { return Impl->Extension->Complete(); }
}
