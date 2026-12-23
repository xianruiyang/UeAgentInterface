#include "Domains/Animation/Analysis/UeAgentLocalOverlapEvents.h"

namespace UE::UAI::AnimationSurface
{
namespace
{
    double LocalLower(const FLocalFootprint& F)
    {
        return F.Measured ? FMath::Max(F.Side[0].LowerPercent,F.Side[1].LowerPercent) : 0.;
    }
    ELocalPriority EvidenceLevel(ELocalPriority Priority)
    {
        // These two classes both prove more than the observation threshold.
        // Their certified lower bounds determine which event comes first.
        return Priority==ELocalPriority::AboveLightUnresolved ? ELocalPriority::RegularReview : Priority;
    }
    bool HigherLocalPriority(const FLocalFootprint& A,const FLocalFootprint& B)
    {
        const auto Left=EvidenceLevel(A.Priority), Right=EvidenceLevel(B.Priority);
        return Left!=Right ? Left<Right : LocalLower(A)>LocalLower(B);
    }
    bool EarlierLocalRecord(const FLocalEventRecord& A,const FLocalEventRecord& B)
    {
        if (HigherLocalPriority(A.Best,B.Best)) return true;
        if (HigherLocalPriority(B.Best,A.Best)) return false;
        if (A.Start!=B.Start) return A.Start<B.Start;
        if (A.Peak!=B.Peak) return A.Peak<B.Peak;
        if (A.Best.WitnessFace[0]!=B.Best.WitnessFace[0]) return A.Best.WitnessFace[0]<B.Best.WitnessFace[0];
        return A.Best.WitnessFace[1]<B.Best.WitnessFace[1];
    }
    double BilateralLowerArea(const FLocalEventRecord& Row)
    {
        return FMath::Min(Row.Best.Side[0].LowerArea,Row.Best.Side[1].LowerArea);
    }
}
void FLocalEventHistory::ConsiderOmitted(FLocalEventRecord&& Row)
{
    if (EvidenceLevel(Row.Priority())>ELocalPriority::RegularReview) return;
    const bool Next=!NextByRatio || EarlierLocalRecord(Row,*NextByRatio);
    const double Area=BilateralLowerArea(Row);
    const double PreviousArea=WidestBilateral ? BilateralLowerArea(*WidestBilateral) : 0.;
    const bool Widest=Area>0. && (!WidestBilateral || Area>PreviousArea ||
        (Area==PreviousArea && EarlierLocalRecord(Row,*WidestBilateral)));
    if (Next || Widest)
    {
        const auto Selected=MakeShared<FLocalEventRecord>(MoveTemp(Row));
        if (Next) NextByRatio=Selected;
        if (Widest) WidestBilateral=Selected;
    }
}
void FLocalEventHistory::Keep(FLocalEventRecord&& Row)
{
    ++Count[int32(Row.Priority())];
    if (!Limit) return;
    if (Top.Num()==Limit)
    {
        if (!EarlierLocalRecord(Row,Top.Last()))
        {
            ConsiderOmitted(MoveTemp(Row));
            return;
        }
        ConsiderOmitted(Top.Pop(EAllowShrinking::No));
    }
    Top.Add(MoveTemp(Row));
    Top.Sort(EarlierLocalRecord);
}
void FLocalEventHistory::Advance(double Frame,TArray<FLocalPoseEvent>& Samples)
{
    // Only a unique continuation sharing an actual material triangle pair
    // across adjacent samples may inherit the preceding contour's history.
    TArray<int32> Match,Users;
    Match.Init(INDEX_NONE,Samples.Num()); Users.SetNumZeroed(Active.Num());
    TSet<int32> Linked;
    for (int32 I=0; I<Samples.Num(); ++I)
    {
        Linked.Reset();
        for (const FIntPoint& Pair : Samples[I].FacePairs)
        {
            if (const int32* Last=LastPairs.Find(Pair)) Linked.Add(*Last);
        }
        for (int32 Last : Linked) { ++Users[Last]; if (Linked.Num()==1) Match[I]=Last; }
    }
    TArray<FLocalEventRecord> Next;
    Next.Reserve(Samples.Num());
    TBitArray<> Continued(false,Active.Num());
    LastPairs.Reset();
    for (int32 I=0; I<Samples.Num(); ++I)
    {
        auto& Sample=Samples[I];
        const auto& F=Sample.Footprint;
        const int32 SampleKind=int32(F.Priority);
        const bool PotentialPriority=F.Priority==ELocalPriority::AboveLightUnresolved ||
            (F.Priority==ELocalPriority::Unresolved &&
                (!F.Measured || FMath::Max(F.Side[0].UpperPercent,F.Side[1].UpperPercent)>=PrioritySurfacePercent));
        const int32 Last=Match[I];
        FLocalEventRecord Row;
        if (Last>=0 && Users[Last]==1)
        {
            Continued[Last]=true; Row=MoveTemp(Active[Last]); Row.End=Frame;
            if (HigherLocalPriority(Sample.Footprint,Row.Best)) {Row.Best=MoveTemp(Sample.Footprint); Row.Peak=Frame;}
        }
        else { Row.Best=MoveTemp(Sample.Footprint); Row.Start=Row.End=Row.Peak=Frame; }
        ++Row.SampleCounts[SampleKind];
        Row.HasUnresolvedPriorityBound|=PotentialPriority;
        Next.Add(MoveTemp(Row));
        for (const auto& P : Sample.FacePairs) LastPairs.Add(P,I);
    }
    for (int32 I=0; I<Active.Num(); ++I) if (!Continued[I]) Keep(MoveTemp(Active[I]));
    Active=MoveTemp(Next);
}
void FLocalEventHistory::Finish()
{
    for (auto& E : Active) Keep(MoveTemp(E));
    Active.Reset(); LastPairs.Reset();
}
}
