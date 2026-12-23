#pragma once

#include "Domains/Animation/Analysis/UeAgentLocalOverlapEvidence.h"
#include "Templates/SharedPointer.h"

namespace UE::UAI::AnimationSurface
{
    struct FLocalEventRecord
    {
        FLocalFootprint Best;
        double Start=0, End=0, Peak=0;
        int32 SampleCounts[LocalPriorityCount]{};
        bool HasUnresolvedPriorityBound=false;
        ELocalPriority Priority() const
        {
            return Best.Priority==ELocalPriority::RegularReview && HasUnresolvedPriorityBound ?
                ELocalPriority::AboveLightUnresolved : Best.Priority;
        }
    };
    class FLocalEventHistory
    {
    public:
        explicit FLocalEventHistory(int32 InLimit):Limit(InLimit) {}
        void Advance(double Frame,TArray<FLocalPoseEvent>& Samples);
        void Finish();
        int64 Count[LocalPriorityCount]{};
        TArray<FLocalEventRecord> Top;
        TSharedPtr<const FLocalEventRecord> NextByRatio, WidestBilateral;
    private:
        void Keep(FLocalEventRecord&& Row);
        void ConsiderOmitted(FLocalEventRecord&& Row);
        int32 Limit;
        TArray<FLocalEventRecord> Active;
        TMap<FIntPoint,int32> LastPairs;
    };
}
