#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureTemporalAnalysis.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "HAL/PlatformTime.h"
#include "Misc/ScopeExit.h"

#include <algorithm>

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
    namespace
    {
        constexpr float Noise = 2.f / 255.f;
        constexpr uint64 DiagnosticMemoryBudget = 384ull * 1024 * 1024;
        constexpr int32 TileSize = 32;
        int32 Code(const FColor& Pixel, int32 C) { return C == 0 ? Pixel.R : C == 1 ? Pixel.G : Pixel.B; }
        float Luma(const FColor& Pixel) { return (.2126f * Pixel.R + .7152f * Pixel.G + .0722f * Pixel.B) / 255.f; }
        float Quantile(TArray<float>& Values, float Q)
        {
            if (Values.IsEmpty()) return 0;
            const double Index = (Values.Num() - 1) * static_cast<double>(Q);
            const int32 Low = FMath::FloorToInt(Index), High = FMath::CeilToInt(Index);
            std::nth_element(Values.GetData(), Values.GetData() + Low, Values.GetData() + Values.Num());
            const float A = Values[Low];
            if (Low == High) return A;
            std::nth_element(Values.GetData() + Low + 1, Values.GetData() + High, Values.GetData() + Values.Num());
            return FMath::Lerp(A, Values[High], static_cast<float>(Index - Low));
        }
        double TwoSignificantFigures(double Value)
        {
            if (Value <= 0) return 0;
            const double Scale = FMath::Pow(10.0, 1.0 - FMath::FloorToDouble(FMath::LogX(10.0, Value)));
            return FMath::RoundToDouble(Value * Scale) / Scale;
        }
        struct FPixelStatistics
        {
            float SumSquaredDelta = 0, MeanLuma = 0, M2Luma = 0;
            uint8 Counts[3] = {}; // low nibble support, high nibble sign reversals (<=7)
            uint8 Signs = 0;     // two bits per channel: zero/positive/negative
            uint8 Motion = 0;
        };
    }

    class FCaptureTemporalAnalysis::FImpl
    {
    public:
        FIntPoint Size = FIntPoint::ZeroValue;
        FIntRect ValidRect;
        TArray<FColor> Previous;
        TArray<FPixelStatistics> Statistics;
        TArray<TSharedPtr<FJsonValue>> DriftRecords;
        FString InvalidReason;
        int32 Frames = 0, MotionPixels = 0;
        double AnalysisSeconds = 0;
        uint64 PeakAllocatedBytes = 0;
        uint64 LastInputAllocatedBytes = 0;

        uint64 AllocatedBytes() const { return Previous.GetAllocatedSize() + Statistics.GetAllocatedSize(); }

        bool EstimateDrift(const TArray<FColor>& Pixels)
        {
            TArray<float> Ratios, Differences;
            const int32 StepX = FMath::Max(1, ValidRect.Width() / 64), StepY = FMath::Max(1, ValidRect.Height() / 64);
            for (int32 Y = ValidRect.Min.Y; Y < ValidRect.Max.Y; Y += StepY)
                for (int32 X = ValidRect.Min.X; X < ValidRect.Max.X; X += StepX)
                {
                    const int32 I = Y * Size.X + X;
                    const float A = Luma(Previous[I]), B = Luma(Pixels[I]);
                    if (A > .05f && A < .9f && B > .05f && B < .9f)
                    {
                        Ratios.Add(B / A);
                        Differences.Add(B - A);
                    }
                }
            const float Ratio = Ratios.IsEmpty() ? 1.f : Quantile(Ratios, .5f);
            const float Offset = Differences.IsEmpty() ? 0.f : Quantile(Differences, .5f);
            auto Record = MakeShared<FJsonObject>();
            Record->SetNumberField(TEXT("median_luma_ratio"), Ratio);
            Record->SetNumberField(TEXT("median_luma_difference"), Offset);
            Record->SetNumberField(TEXT("supported_grid_samples"), Ratios.Num());
            DriftRecords.Add(MakeShared<FJsonValueObject>(Record));
            // A global image change cannot be uniquely distinguished from lighting
            // or exposure. Do not subtract it away and manufacture zero flicker.
            return FMath::Abs(Offset) > Noise || (FMath::Abs(Ratio - 1.f) > .02f && FMath::Abs(Offset) > Noise * .5f);
        }

        void DetectCoherentMotion(const TArray<FColor>& Pixels)
        {
            for (int32 Y0 = ValidRect.Min.Y + 4; Y0 < ValidRect.Max.Y - 4; Y0 += TileSize)
                for (int32 X0 = ValidRect.Min.X + 4; X0 < ValidRect.Max.X - 4; X0 += TileSize)
                {
                    const int32 X1 = FMath::Min(X0 + TileSize, ValidRect.Max.X - 4);
                    const int32 Y1 = FMath::Min(Y0 + TileSize, ValidRect.Max.Y - 4);
                    float Stationary = 0, Best = MAX_flt;
                    int32 BestDX = 0, BestDY = 0, Count = 0;
                    for (int32 Y = Y0; Y < Y1; Y += 8)
                        for (int32 X = X0; X < X1; X += 8)
                        { Stationary += FMath::Abs(Luma(Pixels[Y * Size.X + X]) - Luma(Previous[Y * Size.X + X])); ++Count; }
                    if (!Count || Stationary / Count < .03f) continue;
                    for (int32 DY = -4; DY <= 4; DY += 2)
                        for (int32 DX = -4; DX <= 4; DX += 2)
                        {
                            if (!DX && !DY) continue;
                            float Error = 0;
                            for (int32 Y = Y0; Y < Y1; Y += 8)
                                for (int32 X = X0; X < X1; X += 8)
                                    Error += FMath::Abs(Luma(Pixels[Y * Size.X + X]) - Luma(Previous[(Y + DY) * Size.X + X + DX]));
                            if (Error < Best) { Best = Error; BestDX = DX; BestDY = DY; }
                        }
                    if (Best >= Stationary * .25f || (!BestDX && !BestDY)) continue;
                    for (int32 Y = Y0; Y < Y1; ++Y)
                        for (int32 X = X0; X < X1; ++X)
                        {
                            auto& State = Statistics[Y * Size.X + X];
                            if (!State.Motion) { State.Motion = 1; ++MotionPixels; }
                        }
                }
        }
    };

    FCaptureTemporalAnalysis::FCaptureTemporalAnalysis() : Impl(MakeUnique<FImpl>()) {}
    FCaptureTemporalAnalysis::~FCaptureTemporalAnalysis() = default;
    int32 FCaptureTemporalAnalysis::GetFrameCount() const { return Impl->Frames; }
    bool FCaptureTemporalAnalysis::HasComparableWindow() const { return Impl->Frames == 8 && Impl->InvalidReason.IsEmpty(); }
    uint64 FCaptureTemporalAnalysis::GetAllocatedBytes() const { return Impl->PeakAllocatedBytes; }
    void FCaptureTemporalAnalysis::Invalidate(const FString& Reason) { if (Impl->InvalidReason.IsEmpty()) Impl->InvalidReason = Reason; }

    bool FCaptureTemporalAnalysis::AddFrame(const TArray<FColor>& Pixels, FIntPoint Size, FIntRect ValidRect)
    {
        const double Start = FPlatformTime::Seconds();
        ON_SCOPE_EXIT { Impl->AnalysisSeconds += FPlatformTime::Seconds() - Start; };
        if (!Impl->InvalidReason.IsEmpty()) return false;
        const int64 Count = static_cast<int64>(Size.X) * Size.Y;
        ValidRect.Clip(FIntRect(FIntPoint::ZeroValue, Size));
        if (Count <= 0 || Count != Pixels.Num() || ValidRect.Area() <= 0)
        { Invalidate(TEXT("invalid_native_pixel_extent")); return false; }
        // This only skips the optional diagnostic; it never limits a screenshot.
        if (static_cast<uint64>(Count) * (sizeof(FPixelStatistics) + sizeof(FColor) * 3 + sizeof(float) + sizeof(int32)) > DiagnosticMemoryBudget)
        { Invalidate(TEXT("diagnostic_memory_budget")); return false; }
        if (!Impl->Frames)
        {
            Impl->Size = Size;
            Impl->ValidRect = ValidRect;
            Impl->Statistics.SetNumZeroed(Pixels.Num());
        }
        else if (Size != Impl->Size || ValidRect != Impl->ValidRect)
        { Invalidate(TEXT("native_extent_or_valid_rect_changed")); return false; }
        else
        {
            if (Impl->EstimateDrift(Pixels))
            { Invalidate(TEXT("global_lighting_or_exposure_change")); return false; }
            Impl->DetectCoherentMotion(Pixels);
        }
        for (int32 Y = ValidRect.Min.Y; Y < ValidRect.Max.Y; ++Y)
            for (int32 X = ValidRect.Min.X; X < ValidRect.Max.X; ++X)
            {
                const int32 I = Y * Size.X + X;
                auto& State = Impl->Statistics[I];
                const float Value = Luma(Pixels[I]), Delta = Value - State.MeanLuma;
                State.MeanLuma += Delta / (Impl->Frames + 1);
                State.M2Luma += Delta * (Value - State.MeanLuma);
                if (!Impl->Frames) continue;
                float MaxDifference = 0;
                for (int32 C = 0; C != 3; ++C)
                {
                    const int32 CodeDifference = Code(Pixels[I], C) - Code(Impl->Previous[I], C);
                    const float Difference = CodeDifference / 255.f;
                    MaxDifference = FMath::Max(MaxDifference, FMath::Abs(Difference));
                    const uint8 Sign = FMath::Abs(CodeDifference) > 2 ? (CodeDifference > 0 ? 1 : 2) : 0;
                    const uint8 LastSign = (State.Signs >> (C * 2)) & 3;
                    uint8 Support = State.Counts[C] & 15, Flips = State.Counts[C] >> 4;
                    if (Sign)
                    { ++Support; if (LastSign && Sign != LastSign) ++Flips; }
                    State.Counts[C] = static_cast<uint8>(Support | (Flips << 4));
                    State.Signs = static_cast<uint8>((State.Signs & ~(3 << (C * 2))) | (Sign << (C * 2)));
                }
                State.SumSquaredDelta += MaxDifference * MaxDifference;
            }
        Impl->Previous = Pixels;
        ++Impl->Frames;
        Impl->LastInputAllocatedBytes = Pixels.GetAllocatedSize();
        Impl->PeakAllocatedBytes = FMath::Max(Impl->PeakAllocatedBytes, Impl->AllocatedBytes() + Impl->LastInputAllocatedBytes);
        return true;
    }

    TSharedPtr<FJsonValue> FCaptureTemporalAnalysis::Finish(TSharedPtr<FJsonObject>& Details, TArray<FColor>& Heatmap)
    {
        const double Start = FPlatformTime::Seconds();
        Heatmap.Reset();
        Details = MakeShared<FJsonObject>();
        Details->SetStringField(TEXT("schema"), TEXT("uai.capture.temporal_details.v1"));
        Details->SetStringField(TEXT("algorithm"), TEXT("rgb-code-rms-p95-repeat-v1"));
        Details->SetNumberField(TEXT("valid_samples"), Impl->Frames);
        Details->SetNumberField(TEXT("noise_code_values"), 2);
        Details->SetArrayField(TEXT("global_drift"), Impl->DriftRecords);
        Details->SetNumberField(TEXT("coherent_motion_pixel_count"), Impl->MotionPixels);
        Details->SetStringField(TEXT("scope"), TEXT("short stationary captured-pixel window; not Z-fight or TSR cause identification"));
        if (!HasComparableWindow())
        {
            Details->SetStringField(TEXT("reason"), Impl->InvalidReason.IsEmpty() ? TEXT("incomplete_sample_window") : Impl->InvalidReason);
            Details->SetNumberField(TEXT("analysis_seconds"), Impl->AnalysisSeconds);
            Details->SetNumberField(TEXT("analysis_allocated_bytes"), static_cast<double>(Impl->PeakAllocatedBytes));
            return MakeShared<FJsonValueString>(Impl->InvalidReason.IsEmpty() || Impl->InvalidReason == TEXT("diagnostic_memory_budget") ? TEXT("未测") : TEXT("无法比较"));
        }
        const int64 ValidPixels = Impl->ValidRect.Area();
        if (Impl->MotionPixels > ValidPixels / 4)
        {
            Details->SetStringField(TEXT("reason"), TEXT("substantial_coherent_motion"));
            Details->SetNumberField(TEXT("analysis_seconds"), Impl->AnalysisSeconds + FPlatformTime::Seconds() - Start);
            Details->SetNumberField(TEXT("analysis_allocated_bytes"), static_cast<double>(Impl->PeakAllocatedBytes));
            return MakeShared<FJsonValueString>(TEXT("无法比较"));
        }
        TArray<float> Amplitudes;
        int32 ActivePixels = 0;
        FIntRect ActiveBounds(FIntPoint(Impl->Size.X, Impl->Size.Y), FIntPoint::ZeroValue);
        for (int32 Y = Impl->ValidRect.Min.Y; Y < Impl->ValidRect.Max.Y; ++Y)
            for (int32 X = Impl->ValidRect.Min.X; X < Impl->ValidRect.Max.X; ++X)
            {
                const auto& State = Impl->Statistics[Y * Impl->Size.X + X];
                const float Amplitude = FMath::Sqrt(State.SumSquaredDelta / 7.f);
                bool bRepeated = false;
                for (int32 C = 0; C != 3; ++C)
                    bRepeated |= (State.Counts[C] & 15) >= 3 && (State.Counts[C] >> 4) >= 2;
                if (State.Motion || !bRepeated || Amplitude <= Noise) continue;
                if (Heatmap.IsEmpty()) Heatmap.Init(FColor::Black, Impl->Previous.Num());
                Heatmap[Y * Impl->Size.X + X] = FColor(static_cast<uint8>(FMath::Clamp(Amplitude * 255.f, 1.f, 255.f)), 0, 0, 255);
                ++ActivePixels;
                Amplitudes.Add(Amplitude);
                ActiveBounds.Min.X = FMath::Min(ActiveBounds.Min.X, X); ActiveBounds.Min.Y = FMath::Min(ActiveBounds.Min.Y, Y);
                ActiveBounds.Max.X = FMath::Max(ActiveBounds.Max.X, X + 1); ActiveBounds.Max.Y = FMath::Max(ActiveBounds.Max.Y, Y + 1);
            }
        const double Intensity = ActivePixels ? Quantile(Amplitudes, .95f) * 100.0 : 0;
        const double Area = ActivePixels * 100.0 / ValidPixels;
        auto Result = MakeShared<FJsonObject>();
        Result->SetNumberField(TEXT("intensity_pct"), TwoSignificantFigures(Intensity));
        Result->SetNumberField(TEXT("area_pct"), TwoSignificantFigures(Area));
        Details->SetObjectField(TEXT("flicker"), Result);
        Details->SetNumberField(TEXT("intensity_pct_unrounded"), Intensity);
        Details->SetNumberField(TEXT("area_pct_unrounded"), Area);
        Details->SetNumberField(TEXT("active_pixel_union"), ActivePixels);
        Details->SetNumberField(TEXT("valid_native_pixels"), static_cast<double>(ValidPixels));
        if (ActivePixels)
            Details->SetArrayField(TEXT("native_active_bbox_xywh"), {MakeShared<FJsonValueNumber>(ActiveBounds.Min.X), MakeShared<FJsonValueNumber>(ActiveBounds.Min.Y),
                MakeShared<FJsonValueNumber>(ActiveBounds.Width()), MakeShared<FJsonValueNumber>(ActiveBounds.Height())});
        Details->SetStringField(TEXT("bbox_semantics"), TEXT("native screenshot pixels, top-left origin, half-open; bbox is not the area metric"));
        // Bounded detail output, not part of the two-number public measurement.
        // Visit pixels in the existing statistics allocation; the heatmap remains
        // untouched, and no full-frame label/identity table is allocated.
        TArray<int32> Stack;
        TArray<TSharedPtr<FJsonObject>> Regions;
        int32 RegionCount = 0;
        if (ActivePixels)
            for (int32 Y = Impl->ValidRect.Min.Y; Y < Impl->ValidRect.Max.Y; ++Y)
                for (int32 X = Impl->ValidRect.Min.X; X < Impl->ValidRect.Max.X; ++X)
                {
                    const int32 Seed = Y * Impl->Size.X + X;
                    if (!Heatmap[Seed].R || (Impl->Statistics[Seed].Signs & 128)) continue;
                    ++RegionCount;
                    Stack.Reset(); Stack.Add(Seed); Impl->Statistics[Seed].Signs |= 128;
                    FIntRect Bounds(FIntPoint(X, Y), FIntPoint(X + 1, Y + 1));
                    int32 RegionPixels = 0;
                    while (!Stack.IsEmpty())
                    {
                        const int32 I = Stack.Pop(EAllowShrinking::No), PX = I % Impl->Size.X, PY = I / Impl->Size.X;
                        ++RegionPixels;
                        Bounds.Min.X = FMath::Min(Bounds.Min.X, PX); Bounds.Min.Y = FMath::Min(Bounds.Min.Y, PY);
                        Bounds.Max.X = FMath::Max(Bounds.Max.X, PX + 1); Bounds.Max.Y = FMath::Max(Bounds.Max.Y, PY + 1);
                        for (int32 DY = -1; DY <= 1; ++DY)
                            for (int32 DX = -1; DX <= 1; ++DX)
                            {
                                if ((!DX && !DY) || PX + DX < Impl->ValidRect.Min.X || PX + DX >= Impl->ValidRect.Max.X
                                    || PY + DY < Impl->ValidRect.Min.Y || PY + DY >= Impl->ValidRect.Max.Y) continue;
                                const int32 Next = (PY + DY) * Impl->Size.X + PX + DX;
                                if (Heatmap[Next].R && !(Impl->Statistics[Next].Signs & 128))
                                { Impl->Statistics[Next].Signs |= 128; Stack.Add(Next); }
                            }
                    }
                    auto Region = MakeShared<FJsonObject>();
                    Region->SetNumberField(TEXT("active_pixel_count"), RegionPixels);
                    Region->SetArrayField(TEXT("bbox_xywh"), {MakeShared<FJsonValueNumber>(Bounds.Min.X), MakeShared<FJsonValueNumber>(Bounds.Min.Y),
                        MakeShared<FJsonValueNumber>(Bounds.Width()), MakeShared<FJsonValueNumber>(Bounds.Height())});
                    Regions.Add(Region);
                    Regions.Sort([](const auto& A, const auto& B) { return A->GetNumberField(TEXT("active_pixel_count")) > B->GetNumberField(TEXT("active_pixel_count")); });
                    if (Regions.Num() > 5) Regions.Pop(EAllowShrinking::No);
                }
        TArray<TSharedPtr<FJsonValue>> RegionValues;
        for (const auto& Region : Regions) RegionValues.Add(MakeShared<FJsonValueObject>(Region));
        Details->SetArrayField(TEXT("native_rois"), RegionValues);
        Details->SetNumberField(TEXT("roi_count"), RegionCount);
        Details->SetNumberField(TEXT("roi_details_omitted"), FMath::Max(0, RegionCount - 5));
        Details->SetStringField(TEXT("cause"), TEXT("not_identified"));
        Impl->PeakAllocatedBytes = FMath::Max(Impl->PeakAllocatedBytes,
            Impl->AllocatedBytes() + Impl->LastInputAllocatedBytes + Amplitudes.GetAllocatedSize() + Heatmap.GetAllocatedSize() + Stack.GetAllocatedSize());
        Impl->AnalysisSeconds += FPlatformTime::Seconds() - Start;
        Details->SetNumberField(TEXT("analysis_seconds"), Impl->AnalysisSeconds);
        Details->SetNumberField(TEXT("analysis_allocated_bytes"), static_cast<double>(Impl->PeakAllocatedBytes));
        return MakeShared<FJsonValueObject>(Result);
    }
}
