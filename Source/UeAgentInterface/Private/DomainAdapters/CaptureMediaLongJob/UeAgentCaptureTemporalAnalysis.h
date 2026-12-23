#pragma once

#include "CoreMinimal.h"

class FJsonObject;
class FJsonValue;

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
    /** Operation-local RGB code-value statistics. No Editor, renderer or file IO. */
    class FCaptureTemporalAnalysis final
    {
    public:
        FCaptureTemporalAnalysis();
        ~FCaptureTemporalAnalysis();
        bool AddFrame(const TArray<FColor>& Pixels, FIntPoint Size, FIntRect ValidRect);
        void Invalidate(const FString& Reason);
        TSharedPtr<FJsonValue> Finish(TSharedPtr<FJsonObject>& OutDetails, TArray<FColor>& OutHeatmap);
        int32 GetFrameCount() const;
        bool HasComparableWindow() const;
        uint64 GetAllocatedBytes() const;
    private:
        class FImpl;
        TUniquePtr<FImpl> Impl;
    };
}
