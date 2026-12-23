#include "DomainAdapters/CaptureMediaLongJob/UeAgentLevelViewportImageCapture.h"

#include "Core/EditorViewport/UeAgentViewportRealtimeState.h"
#include "Core/EditorViewport/UeAgentViewportRenderSize.h"
#include "Core/EditorViewport/UeAgentViewportViewMode.h"
#include "Core/StateSemantic/UeAgentCanonicalValueJson.h"
#include "CoreGlobals.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureImageArtifactService.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureImageProcessing.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureMediaDiagnostics.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureTemporalAnalysis.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentViewportCapture.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentViewportTemporalObservation.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentViewportShadowOverride.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentViewportDepthProbe.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentWorldViewportCaptureMechanics.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Engine/World.h"
#include "HAL/PlatformTime.h"
#include "LevelEditorViewport.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "Slate/SceneViewport.h"
#include "Utilities/UeAgentEditorCPUThrottleScope.h"

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
    using namespace CaptureDiagnostics;

    class FLevelViewportImageCapture::FImpl final
    {
    public:
        FUeAgentRequestContext Context;
        FLevelEditorViewportClient* Client = nullptr;
        TWeakObjectPtr<UWorld> InitialWorld;
        TSharedPtr<FSceneViewport> Viewport;
        EditorViewport::FScopedRenderSize Extent;
        EditorViewport::FScopedViewportActivity ViewportActivity;
        TUniquePtr<EditorRuntime::FScopedCPUThrottleExemption> CPUThrottleExemption;
        TUniquePtr<FPreparedViewportImage> Prepared;
        TUniquePtr<FViewportTemporalObservation> Observation;
        TUniquePtr<FScopedViewportOnePassOverride> ShadowOverride;
        TUniquePtr<FViewportDepthProbe> DepthProbe;
        FCaptureTemporalAnalysis Analysis;
        TArray<FColor> LastPixels;
        FIntPoint LastSize = FIntPoint::ZeroValue;
        TSharedPtr<FJsonObject> LastInfo;
        TSharedPtr<FJsonObject> FirstInfo;
        TSharedPtr<FJsonObject> SamplingError;
        TArray<TSharedPtr<FJsonValue>> FrameRecords;
        FViewportTemporalView PreviousView;
        FViewportTemporalView LastPrimaryView;
        TArray<FString> ProducedAuxiliaryPaths;
        FVector InitialLocation;
        FRotator InitialRotation;
        float InitialFOV = 0;
        FString ProbeUnavailable;
        uint64 LastEngineFrame = GFrameCounter;
        int32 InitializationDraws = 0, WarmupTicks = 0, DrawsPerformed = 0;
        double OperationStarted = FPlatformTime::Seconds(), SamplingStarted = 0, LastSampleTime = 0;
        double ReadbackSeconds = 0, PublicationSeconds = 0;
        bool bCold = false, bExtentChanged = false, bTemporal = true, bMeasureFlicker = true, bProbeRequested = false, bLegacyWarmupDone = false;
        bool bCaptureAttempted = false, bCancelled = false, bKeepOutputs = false;

        ~FImpl()
        {
            Restore();
            if (!bKeepOutputs)
                for (const auto& Path : ProducedAuxiliaryPaths) DiscardProducedCaptureFile(Path);
        }

        void Restore()
        {
            if (DepthProbe) DepthProbe->Cancel();
            if (Prepared) Prepared->Restore();
            Observation.Reset();
            if (ShadowOverride) ShadowOverride->Restore();
            ViewportActivity.Restore();
            Extent.Restore();
            CPUThrottleExemption.Reset();
        }

        bool ReadPrimary(int32 WarmupDraws, UE::UAI::Contract::FDiagnostic& OutError)
        {
            bCaptureAttempted = true;
            const double Start = FPlatformTime::Seconds();
            const bool bRead = Prepared->ReadFrame(WarmupDraws, LastPixels, LastSize, LastInfo, OutError, Observation.Get());
            if (Observation) LastPrimaryView = Observation->CompleteReadback();
            ReadbackSeconds += FPlatformTime::Seconds() - Start;
            DrawsPerformed += WarmupDraws + 1;
            return bRead;
        }

        bool DisplayComparable() const
        {
            if (!FirstInfo) return true;
            for (const TCHAR* Field : {TEXT("view_mode_name"), TEXT("display_state"), TEXT("display_gamma"), TEXT("scene_hdr_enabled")})
                if (!StateSemantic::CanonicalJson::AreJsonValuesEquivalent(FirstInfo->TryGetField(Field), LastInfo->TryGetField(Field))) return false;
            return true;
        }

        bool FinishOrProbe(TSharedPtr<FJsonObject>& OutData, bool& bOutComplete, UE::UAI::Contract::FDiagnostic& OutError)
        {
            if (bProbeRequested && !DepthProbe && !LastPixels.IsEmpty())
            {
                if (!Client->GetViewLocation().Equals(InitialLocation, 1e-6) || !Client->GetViewRotation().Equals(InitialRotation, 1e-6)
                    || !FMath::IsNearlyEqual(Client->ViewFOV, InitialFOV, 1e-6f))
                {
                    ProbeUnavailable = TEXT("user_camera_changed_before_probe_not_moved");
                    return Finalize(OutData, bOutComplete, OutError);
                }
                DepthProbe = MakeUnique<FViewportDepthProbe>(*Client, PreviousView, LastPixels, LastSize, Analysis.HasComparableWindow());
                return true;
            }
            return Finalize(OutData, bOutComplete, OutError);
        }

        bool Finalize(TSharedPtr<FJsonObject>& OutData, bool& bOutComplete, UE::UAI::Contract::FDiagnostic& OutError)
        {
            if (LastPixels.IsEmpty() && !ReadPrimary(0, OutError)) return false;
            TSharedPtr<FJsonObject> Details;
            TArray<FColor> Heatmap;
            TSharedPtr<FJsonValue> Flicker = bMeasureFlicker ? Analysis.Finish(Details, Heatmap)
                : TSharedPtr<FJsonValue>(MakeShared<FJsonValueString>(TEXT("未测")));
            if (!Details) Details = MakeShared<FJsonObject>(); // Machine-only per-primary render observation.
            LastInfo = MakeShared<FJsonObject>(*LastInfo);
            LastInfo->SetNumberField(TEXT("warmup_frames_requested"), Prepared->GetWarmupDraws());
            LastInfo->SetNumberField(TEXT("draws_performed"), DrawsPerformed);
            const double PublishStart = FPlatformTime::Seconds();
            if (!Prepared->PublishFrame(LastPixels, LastSize, LastInfo, OutData, OutError)) return false;
            PublicationSeconds += FPlatformTime::Seconds() - PublishStart;
            OutData->SetField(TEXT("flicker"), Flicker);
            if (DepthProbe) OutData->SetObjectField(TEXT("depth_probe"), DepthProbe->CompactResult());
            else if (bProbeRequested)
            {
                auto Unmeasured = MakeShared<FJsonObject>(); Unmeasured->SetStringField(TEXT("status"), TEXT("未测"));
                OutData->SetObjectField(TEXT("depth_probe"), Unmeasured);
                Details->SetStringField(TEXT("depth_probe_unavailable"), ProbeUnavailable.IsEmpty() ? TEXT("viewport_context_changed") : ProbeUnavailable);
            }
            Restore();
            auto Initialization = Extent.Describe();
            Initialization->SetNumberField(TEXT("engine_frames_observed"), bExtentChanged ? InitializationDraws + 1 : 0);
            Initialization->SetNumberField(TEXT("initialization_draws"), InitializationDraws);
            LastInfo->SetObjectField(TEXT("viewport_initialization"), Initialization);
            if (Details)
            {
                Details->SetArrayField(TEXT("frames"), FrameRecords);
                if (FrameRecords.IsEmpty()) Details->SetField(TEXT("primary_frame_index"), MakeShared<FJsonValueNull>());
                else if (!DepthProbe) Details->SetNumberField(TEXT("primary_frame_index"), FrameRecords.Num() - 1);
                if (DepthProbe)
                {
                    Details->SetObjectField(TEXT("depth_probe"), DepthProbe->Details());
                    bool Returned = false; DepthProbe->Details()->TryGetBoolField(TEXT("primary_return_A"), Returned);
                    Details->SetStringField(TEXT("primary_frame_source"), Returned ? TEXT("depth_probe.frames") : TEXT("frames"));
                    if (Returned) Details->SetField(TEXT("primary_frame_index"), MakeShared<FJsonValueNull>());
                    else if (!FrameRecords.IsEmpty()) Details->SetNumberField(TEXT("primary_frame_index"), FrameRecords.Num() - 1);
                }
                if (SamplingError) Details->SetObjectField(TEXT("sampling_error"), SamplingError);
                Details->SetNumberField(TEXT("requested_samples"), bMeasureFlicker ? 8 : 0);
                if (!DepthProbe) Details->SetObjectField(TEXT("primary_view"), LastPrimaryView.ToJson());
                Details->SetStringField(TEXT("shadow_onepass_request"), ShadowOverride ? TEXT("off") : TEXT("preserve"));
                if (ShadowOverride) Details->SetObjectField(TEXT("shadow_onepass_override"), ShadowOverride->Describe());
                Details->SetNumberField(TEXT("warmup_engine_frames"), WarmupTicks);
                Details->SetNumberField(TEXT("legacy_warmup_draws"), Prepared->GetWarmupDraws());
                Details->SetNumberField(TEXT("sample_span_seconds"), FrameRecords.Num() > 1
                    ? FrameRecords.Last()->AsObject()->GetNumberField(TEXT("sample_time_seconds"))
                        - FrameRecords[0]->AsObject()->GetNumberField(TEXT("sample_time_seconds")) : 0);
                Details->SetNumberField(TEXT("readback_seconds"), ReadbackSeconds);
                Details->SetNumberField(TEXT("image_publication_seconds"), PublicationSeconds);
                Details->SetNumberField(TEXT("capture_until_primary_seconds"), FPlatformTime::Seconds() - OperationStarted);
                Details->SetNumberField(TEXT("sampling_elapsed_seconds"), SamplingStarted > 0 ? PublishStart - SamplingStarted : 0);
                Details->SetNumberField(TEXT("last_native_pixel_buffer_bytes"), static_cast<double>(LastPixels.GetAllocatedSize()));
                Details->SetStringField(TEXT("memory_measurement_scope"), TEXT("tracked analysis arrays and input buffer during accumulation; excludes renderer, driver, process peak and compressed output; do not add last input buffer twice"));
                Details->SetObjectField(TEXT("primary_capture"), LastInfo);
                FString PrimaryPath;
                OutData->TryGetStringField(TEXT("file_path"), PrimaryPath);
                if (!Heatmap.IsEmpty())
                {
                    const FString HeatPath = FPaths::GetBaseFilename(PrimaryPath, false) + TEXT("_temporal_heatmap.") + FPaths::GetExtension(PrimaryPath);
                    UE::UAI::Contract::FDiagnostic HeatError;
                    if (FCaptureImageProcessing::WriteCompressedImage(Heatmap, LastSize, OutData->GetStringField(TEXT("format")), 100, HeatPath, HeatError))
                    {
                        ProducedAuxiliaryPaths.Add(HeatPath);
                        OutData->SetStringField(TEXT("temporal_heatmap_file_path"), HeatPath);
                        Details->SetStringField(TEXT("heatmap"), TEXT("additional image artifact; native dimensions; red is RGB RMS amplitude"));
                    }
                    else
                    {
                        Details->SetObjectField(TEXT("heatmap_error"), HeatError.ToPublicJson());
                        DiscardProducedCaptureFile(HeatPath);
                    }
                }
                if (DepthProbe)
                {
                    TArray<FString> FramePaths;
                    DepthProbe->WriteFrameEvidence(PrimaryPath, OutData->HasField(TEXT("temporal_heatmap_file_path")) ? 1 : 0, FramePaths);
                    TArray<TSharedPtr<FJsonValue>> Files;
                    for (const auto& Path : FramePaths) { ProducedAuxiliaryPaths.Add(Path); Files.Add(MakeShared<FJsonValueString>(Path)); }
                    OutData->SetArrayField(TEXT("depth_probe_frame_file_paths"), Files);
                }
                const FString DetailPath = FPaths::GetBaseFilename(PrimaryPath, false) + TEXT("_temporal_details.json");
                FString Json;
                FJsonSerializer::Serialize(Details.ToSharedRef(), TJsonWriterFactory<>::Create(&Json));
                if (FFileHelper::SaveStringToFile(Json, *DetailPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
                {
                    ProducedAuxiliaryPaths.Add(DetailPath);
                    OutData->SetStringField(TEXT("temporal_detail_file_path"), DetailPath);
                }
                else
                {
                    DiscardProducedCaptureFile(DetailPath);
                    OutData->SetStringField(TEXT("flicker"), TEXT("未测"));
                    if (bProbeRequested)
                    {
                        auto Unmeasured = MakeShared<FJsonObject>(); Unmeasured->SetStringField(TEXT("status"), TEXT("未测"));
                        OutData->SetObjectField(TEXT("depth_probe"), Unmeasured);
                    }
                    OutData->SetObjectField(TEXT("temporal_evidence_error"), Native(TEXT("temporal_evidence_write_failed"),
                        TEXT("The optional temporal evidence report could not be written."), TEXT("capture_finalize"),
                        TEXT("evidence_written"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true)).ToPublicJson());
                }
            }
            bKeepOutputs = true;
            bOutComplete = true;
            return true;
        }
    };

    FLevelViewportImageCapture::FLevelViewportImageCapture(TUniquePtr<FImpl> InImpl) : Impl(MoveTemp(InImpl)) {}
    FLevelViewportImageCapture::~FLevelViewportImageCapture() = default;

    bool FLevelViewportImageCapture::TryCreate(const FUeAgentRequestContext& Context,
        TSharedPtr<IViewportFrameCapture>& OutCapture, UE::UAI::Contract::FDiagnostic& OutError)
    {
        OutCapture.Reset();
        FIntPoint ColdSize = FIntPoint::ZeroValue;
        const bool bExactSize = Context.Params && (Context.Params->HasField(TEXT("render_width")) || Context.Params->HasField(TEXT("render_height")));
        FString Source, TemporalCheck = TEXT("auto");
        FString DepthCheck = TEXT("off");
        FString ShadowOnePass = TEXT("preserve");
        if (Context.Params && Context.Params->HasField(TEXT("shadow_onepass"))
            && (!Context.Params->TryGetStringField(TEXT("shadow_onepass"), ShadowOnePass)
                || (ShadowOnePass != TEXT("preserve") && ShadowOnePass != TEXT("off"))))
        {
            OutError = Input(TEXT("shadow_onepass_invalid"), TEXT("shadow_onepass must be preserve or off."), TEXT("capture_prepare"), TEXT("/shadow_onepass"),
                Context.Params->TryGetField(TEXT("shadow_onepass")), MakeShared<FJsonValueString>(TEXT("preserve or off")));
            return false;
        }
        if (Context.Params && Context.Params->HasField(TEXT("depth_probe"))
            && (!Context.Params->TryGetStringField(TEXT("depth_probe"), DepthCheck) || (DepthCheck != TEXT("off") && DepthCheck != TEXT("on"))))
        {
            OutError = Input(TEXT("depth_probe_invalid"), TEXT("depth_probe must be off or on."), TEXT("capture_prepare"), TEXT("/depth_probe"),
                Context.Params->TryGetField(TEXT("depth_probe")), MakeShared<FJsonValueString>(TEXT("off or on")));
            return false;
        }
        if (Context.Params && Context.Params->HasField(TEXT("temporal_check")))
        {
            if (!Context.Params->TryGetStringField(TEXT("temporal_check"), TemporalCheck)
                || (TemporalCheck != TEXT("auto") && TemporalCheck != TEXT("off") && TemporalCheck != TEXT("on")))
            {
                OutError = Input(TEXT("temporal_check_invalid"), TEXT("temporal_check must be auto, off or on."),
                    TEXT("capture_prepare"), TEXT("/temporal_check"), Context.Params->TryGetField(TEXT("temporal_check")),
                    MakeShared<FJsonValueString>(TEXT("auto, off or on")));
                return false;
            }
        }
        if (bExactSize && Context.Params->HasField(TEXT("cold_start_render_size")))
        {
            OutError = Input(TEXT("viewport_render_size_conflict"), TEXT("Use render_width/render_height for an exact native extent or cold_start_render_size for zero-extent fallback, not both."),
                TEXT("capture_prepare"), TEXT("/render_width"), Context.Params->TryGetField(TEXT("render_width")), MakeShared<FJsonValueString>(TEXT("one sizing request")));
            return false;
        }
        if (bExactSize)
        {
            double Width = 0, Height = 0;
            if (!Context.Params->TryGetNumberField(TEXT("render_width"), Width) || !Context.Params->TryGetNumberField(TEXT("render_height"), Height)
                || !FMath::IsFinite(Width) || !FMath::IsFinite(Height) || Width != FMath::RoundToDouble(Width) || Height != FMath::RoundToDouble(Height)
                || Width < 1 || Height < 1 || Width > 4096 || Height > 4096)
            {
                OutError = Input(TEXT("viewport_render_size_invalid"), TEXT("Specify both render_width and render_height as integers from 1 to 4096."),
                    TEXT("capture_prepare"), TEXT("/render_width"), Context.Params->TryGetField(TEXT("render_width")), MakeShared<FJsonValueString>(TEXT("render_width and render_height: integers 1..4096")));
                return false;
            }
            ColdSize = FIntPoint(static_cast<int32>(Width), static_cast<int32>(Height));
            Source = TEXT("explicit_render_size");
        }
        else if (Context.Params && Context.Params->HasField(TEXT("cold_start_render_size")))
        {
            const TSharedPtr<FJsonObject>* SizeObject = nullptr;
            double Width = 0, Height = 0;
            if (!Context.Params->TryGetObjectField(TEXT("cold_start_render_size"), SizeObject)
                || !SizeObject || !SizeObject->IsValid()
                || !(*SizeObject)->TryGetNumberField(TEXT("width"), Width)
                || !(*SizeObject)->TryGetNumberField(TEXT("height"), Height)
                || !FMath::IsFinite(Width) || !FMath::IsFinite(Height)
                || Width != FMath::RoundToDouble(Width) || Height != FMath::RoundToDouble(Height)
                || Width < 1 || Height < 1 || Width > 4096 || Height > 4096)
            {
                OutError = Input(TEXT("cold_start_render_size_invalid"), TEXT("Cold-start render width and height must be integers from 1 to 4096."),
                    TEXT("capture_prepare"), TEXT("/cold_start_render_size"), Context.Params->TryGetField(TEXT("cold_start_render_size")),
                    MakeShared<FJsonValueString>(TEXT("{width: integer 1..4096, height: integer 1..4096}")));
                return false;
            }
            ColdSize = FIntPoint(static_cast<int32>(Width), static_cast<int32>(Height));
            Source = TEXT("cold_start_request");
        }
        auto State = MakeUnique<FImpl>();
        State->Context = Context;
        State->Client = WorldViewportMechanics::GetPreferredLevelViewportClient();
        if (State->Client) State->InitialWorld = State->Client->GetWorld();
        State->Viewport = WorldViewportMechanics::GetLevelSceneViewport(State->Client);
        if (!State->Client || !State->Viewport || !State->InitialWorld.IsValid() || !State->Client->GetWorld()->Scene)
        {
            OutError = Native(TEXT("no_level_editor_viewport"), TEXT("A native Level viewport and scene are required for this capture policy."),
                TEXT("capture_prepare"), TEXT("viewport_available"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true));
            return false;
        }
        State->bCold = State->Viewport && (State->Viewport->GetSizeXY().X <= 0 || State->Viewport->GetSizeXY().Y <= 0);
        State->bExtentChanged = State->bCold || bExactSize;
        if (!State->Extent.Apply(State->Viewport, State->bCold || bExactSize ? ColdSize : FIntPoint::ZeroValue, OutError, Source)) return false;
        if (!FPreparedViewportImage::TryCreate(Context, State->Prepared, OutError)) return false;
        if (ShadowOnePass == TEXT("off"))
        {
            State->ShadowOverride = MakeUnique<FScopedViewportOnePassOverride>();
            if (!State->ShadowOverride->Apply(Context.RequestId, OutError)) return false;
        }
        State->InitialLocation = State->Client->GetViewLocation(); State->InitialRotation = State->Client->GetViewRotation(); State->InitialFOV = State->Client->ViewFOV;
        State->bTemporal = TemporalCheck == TEXT("on") || (TemporalCheck == TEXT("auto")
            && UeAgentViewportViewMode::IsFinalLitCompositionViewMode(State->Client->GetViewMode()));
        State->bMeasureFlicker = State->bTemporal;
        State->bProbeRequested = DepthCheck == TEXT("on");
        State->bTemporal |= State->bProbeRequested;
        if (State->bExtentChanged || State->bTemporal) State->CPUThrottleExemption = MakeUnique<EditorRuntime::FScopedCPUThrottleExemption>();
        State->Observation = MakeUnique<FViewportTemporalObservation>(*State->Viewport, State->Client->GetWorld()->Scene, State->bTemporal);
        if (State->bTemporal)
        {
            State->ViewportActivity.Begin(*State->Client);
        }
        OutCapture = MakeShareable(new FLevelViewportImageCapture(MoveTemp(State)));
        return true;
    }

    bool FLevelViewportImageCapture::CanExecuteImmediately() const { return !Impl->bExtentChanged && !Impl->bTemporal; }

    bool FLevelViewportImageCapture::Tick(TSharedPtr<FJsonObject>& OutData, bool& bOutComplete,
        UE::UAI::Contract::FDiagnostic& OutError)
    {
        bOutComplete = false;
        if (Impl->bCancelled) return false;
        if (WorldViewportMechanics::GetPreferredLevelViewportClient() != Impl->Client
            || WorldViewportMechanics::GetLevelSceneViewport(Impl->Client) != Impl->Viewport
            || !Impl->InitialWorld.IsValid() || Impl->Client->GetWorld() != Impl->InitialWorld.Get())
        {
            Impl->Analysis.Invalidate(TEXT("viewport_context_changed"));
            if (Impl->DepthProbe) Impl->DepthProbe->Cancel();
            if (!Impl->LastPixels.IsEmpty()) return Impl->Finalize(OutData, bOutComplete, OutError);
            OutError = Native(TEXT("viewport_capture_context_changed"), TEXT("The selected level viewport changed during capture preparation."),
                TEXT("capture_native"), TEXT("active_viewport_matches"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true));
            return false;
        }
        if ((Impl->bExtentChanged || Impl->bTemporal) && Impl->LastEngineFrame == GFrameCounter) return true;
        Impl->LastEngineFrame = GFrameCounter;
        if (Impl->bTemporal) Impl->ViewportActivity.KeepActive();
        if (Impl->DepthProbe)
        {
            if (Impl->DepthProbe->Tick(*Impl->Prepared, *Impl->Observation, Impl->LastPixels, Impl->LastSize, Impl->LastInfo))
                return Impl->Finalize(OutData, bOutComplete, OutError);
            return true;
        }
        if (Impl->bExtentChanged && Impl->InitializationDraws < 2)
        {
            Impl->Viewport->Invalidate(); Impl->Viewport->Draw(false); ++Impl->InitializationDraws;
            return true;
        }
        if (!Impl->bTemporal)
        {
            if (!Impl->ReadPrimary(Impl->Prepared->GetWarmupDraws(), OutError)) return false;
            return Impl->Finalize(OutData, bOutComplete, OutError);
        }
        if (!Impl->SamplingStarted) Impl->SamplingStarted = FPlatformTime::Seconds();
        if (!Impl->bLegacyWarmupDone)
        {
            for (int32 I = 0; I < Impl->Prepared->GetWarmupDraws(); ++I)
            { Impl->Viewport->Invalidate(); Impl->Viewport->Draw(false); ++Impl->DrawsPerformed; }
            Impl->bLegacyWarmupDone = true;
        }
        const double Now = FPlatformTime::Seconds();
        if (Now - Impl->SamplingStarted > 2.0) return Impl->FinishOrProbe(OutData, bOutComplete, OutError);
        if (Impl->WarmupTicks < 4)
        {
            Impl->Viewport->Invalidate(); Impl->Viewport->Draw(false); ++Impl->DrawsPerformed; ++Impl->WarmupTicks;
            return true;
        }
        if (Impl->FrameRecords.Num() >= 4 && Now - Impl->LastSampleTime < .05) return true;
        const bool bRead = Impl->ReadPrimary(0, OutError);
        const auto& View = Impl->LastPrimaryView;
        if (!bRead)
        {
            if (Impl->LastPixels.IsEmpty()) return false;
            Impl->Analysis.Invalidate(TEXT("sample_readback_failed"));
            Impl->SamplingError = OutError.ToPublicJson();
            OutError.Reset();
            return Impl->FinishOrProbe(OutData, bOutComplete, OutError);
        }
        auto Record = View.ToJson();
        Record->SetNumberField(TEXT("sample_time_seconds"), Now - Impl->SamplingStarted);
        Record->SetNumberField(TEXT("readback_complete_seconds"), FPlatformTime::Seconds() - Impl->SamplingStarted);
        Record->SetNumberField(TEXT("world_time_seconds"), Impl->Client->GetWorld()->GetTimeSeconds());
        Record->SetObjectField(TEXT("capture"), Impl->LastInfo);
        Impl->FrameRecords.Add(MakeShared<FJsonValueObject>(Record));
        Impl->LastSampleTime = Now;
        if (!View.IsBound() || !Impl->DisplayComparable()
            || (Impl->FrameRecords.Num() > 1 && !View.IsComparableTo(Impl->PreviousView)))
        {
            Impl->Analysis.Invalidate(TEXT("actual_view_binding_or_conditions_changed"));
            return Impl->FinishOrProbe(OutData, bOutComplete, OutError);
        }
        Impl->PreviousView = View;
        if (!Impl->FirstInfo) Impl->FirstInfo = Impl->LastInfo;
        if (!Impl->Analysis.AddFrame(Impl->LastPixels, Impl->LastSize, View.OutputRect) || Impl->Analysis.GetFrameCount() == 8)
            return Impl->FinishOrProbe(OutData, bOutComplete, OutError);
        return true;
    }

    void FLevelViewportImageCapture::Cancel()
    {
        Impl->bCancelled = true;
        Impl->Restore();
        if (Impl->bCaptureAttempted)
        {
            FString NativePath;
            if (Impl->Context.Params && Impl->Context.Params->TryGetStringField(TEXT("output_file"), NativePath))
                DiscardProducedCaptureFile(NativePath);
            Impl->bCaptureAttempted = false;
        }
        for (const auto& Path : Impl->ProducedAuxiliaryPaths) DiscardProducedCaptureFile(Path);
        Impl->ProducedAuxiliaryPaths.Reset();
    }
}
