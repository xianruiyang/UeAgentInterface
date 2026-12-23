#pragma once

#include "CoreMinimal.h"

class FJsonObject;
class FLevelEditorViewportClient;

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
    class FPreparedViewportImage;
    class FViewportTemporalObservation;
    struct FViewportTemporalView;

    /** Optional operation-local camera probe. Owns its CPU continuation and conditional camera restoration. */
    class FViewportDepthProbe final
    {
    public:
        FViewportDepthProbe(FLevelEditorViewportClient& Client,const FViewportTemporalView& Base,
            const TArray<FColor>& Pixels,FIntPoint Size,bool bStationaryComparable);
        ~FViewportDepthProbe();
        bool Tick(FPreparedViewportImage& Prepared,FViewportTemporalObservation& Observation,
            TArray<FColor>& Primary,FIntPoint& Size,TSharedPtr<FJsonObject>& Info);
        void Cancel();
        void WriteFrameEvidence(const FString& PrimaryPath, int32 FirstAdditionalIndex, TArray<FString>& OutPaths);
        TSharedPtr<FJsonObject> CompactResult() const;
        TSharedPtr<FJsonObject> Details() const;
    private:
        class FImpl;
        TUniquePtr<FImpl> Impl;
    };
}
