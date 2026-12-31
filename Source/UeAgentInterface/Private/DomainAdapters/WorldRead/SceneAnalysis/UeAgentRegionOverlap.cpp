#include "DomainAdapters/WorldRead/SceneAnalysis/UeAgentRegionOverlap.h"
#include "DomainAdapters/WorldRead/SceneAnalysis/UeAgentSceneGeometry.h"

namespace UE::UAI::SceneAnalysis
{
namespace
{
    using FTree = Geometry::TMeshAABBTree3<FTriangleMesh>;
    using FPolygon = TArray<FVector3d, TInlineAllocator<24>>;

    struct FTriangle
    {
        FVector3d P[3], Normal;
        FBox Bounds{ForceInit};
        double Scale = 0;

        bool Read(const FTriangleMesh& Mesh, int32 Id, const FMatrix44d& Transform)
        {
            Mesh.GetTriVertices(Id, P[0], P[1], P[2]);
            for (auto& V : P)
            {
                V = FVector3d(Transform.TransformPosition(V));
                Bounds += V;
            }
            Normal = (P[1] - P[0]) ^ (P[2] - P[0]);
            const double Length = Normal.Length();
            Scale = Bounds.GetSize().GetMax();
            if (!(Length > Scale * Scale * 1.e-14)) return false;
            Normal /= Length;
            return true;
        }
    };

    // Clip a convex polygon by a linear signed half-space. Intersections use
    // differences around a triangle vertex to preserve precision in large worlds.
    template<typename FDistance>
    void Clip(FPolygon& Polygon, FPolygon& Scratch, FDistance Distance)
    {
        if (Polygon.IsEmpty()) return;
        Scratch.Reset();
        FVector3d Prev = Polygon.Last();
        double PrevD = Distance(Prev);
        for (const FVector3d& Curr : Polygon)
        {
            const double CurrD = Distance(Curr);
            if ((PrevD < 0) != (CurrD < 0))
                Scratch.Add(Prev + (Curr - Prev) * (PrevD / (PrevD - CurrD)));
            if (CurrD >= 0) Scratch.Add(Curr);
            Prev = Curr;
            PrevD = CurrD;
        }
        Polygon = Scratch;
    }

    bool Intersect(const FTriangle& A, const FTriangle& B, const FBox& Box, double NearCm,
        bool bOppositeCullModes, FRegionOverlapStats& Stats, FRegionOverlapFragment& Hit)
    {
        const double Dot = A.Normal | B.Normal;
        // Clip with the vertex winding, but compare the raster-facing sides.
        const double FacingDot = bOppositeCullModes ? -Dot : Dot;
        if (FacingDot < 1.0 - 1.e-8) return false;
        const double Scale = FMath::Max(A.Scale, B.Scale);
        const double Eps = FMath::Max(1.e-7, Scale * 1.e-10);
        const double Radius = FMath::Max(Eps, NearCm);
        if (!A.Bounds.ExpandBy(Radius).Intersect(B.Bounds)) return false;
        double Min = TNumericLimits<double>::Max(), Max = -Min;
        FPolygon Polygon, Scratch;
        for (const FVector3d& V : B.P)
        {
            const double D = (V - A.P[0]) | A.Normal;
            Min = FMath::Min(Min, D);
            Max = FMath::Max(Max, D);
            Polygon.Add(V - A.Normal * D);
        }
        if (Min > Radius || Max < -Radius) return false;
        ++Stats.ClippedPairs;
        for (int32 I = 0; I < 3 && Polygon.Num() >= 3; ++I)
        {
            const FVector3d Inward = A.Normal ^ (A.P[(I + 1) % 3] - A.P[I]);
            Clip(Polygon, Scratch, [&](const FVector3d& V){ return (V - A.P[I]) | Inward; });
        }
        auto OffsetToB = [&](const FVector3d& V){ return ((B.P[0] - V) | B.Normal) / Dot; };
        // Near-parallel, slightly tilted sheets may straddle the distance bound.
        if (Min < -Radius || Max > Radius)
        {
            Clip(Polygon, Scratch, [&](const FVector3d& V){return Radius - OffsetToB(V);});
            Clip(Polygon, Scratch, [&](const FVector3d& V){return Radius + OffsetToB(V);});
        }
        for (int32 Axis = 0; Axis < 3 && Polygon.Num() >= 3; ++Axis)
        {
            if (A.Bounds.Min[Axis] < Box.Min[Axis])
                Clip(Polygon, Scratch, [&](const FVector3d& V){return V[Axis] - Box.Min[Axis];});
            if (A.Bounds.Max[Axis] > Box.Max[Axis])
                Clip(Polygon, Scratch, [&](const FVector3d& V){return Box.Max[Axis] - V[Axis];});
            if (B.Bounds.Min[Axis] < Box.Min[Axis])
                Clip(Polygon, Scratch, [&](const FVector3d& V){return V[Axis] + OffsetToB(V) * A.Normal[Axis] - Box.Min[Axis];});
            if (B.Bounds.Max[Axis] > Box.Max[Axis])
                Clip(Polygon, Scratch, [&](const FVector3d& V){return Box.Max[Axis] - V[Axis] - OffsetToB(V) * A.Normal[Axis];});
        }
        if (Polygon.Num() < 3) return false;
        FVector3d TwiceArea = FVector3d::ZeroVector;
        for (int32 I = 2; I < Polygon.Num(); ++I)
            TwiceArea += (Polygon[I-1] - Polygon[0]) ^ (Polygon[I] - Polygon[0]);
        Hit.AreaCm2 = FMath::Abs(TwiceArea | A.Normal) * .5;
        if (Hit.AreaCm2 <= Eps * FMath::Max(Eps, Scale)) return false;
        Hit.MinDistanceCm = TNumericLimits<double>::Max();
        Hit.MaxDistanceCm = -Hit.MinDistanceCm;
        for (const auto& P : Polygon)
        {
            const double D = OffsetToB(P);
            Hit.MinDistanceCm = FMath::Min(Hit.MinDistanceCm, D);
            Hit.MaxDistanceCm = FMath::Max(Hit.MaxDistanceCm, D);
        }
        Hit.bCoplanar = FMath::Max(FMath::Abs(Hit.MinDistanceCm), FMath::Abs(Hit.MaxDistanceCm)) <= Eps
            && FacingDot >= 1.0 - 1.e-12;
        Hit.WorldPolygon.Append(Polygon.GetData(), Polygon.Num());
        return true;
    }
}

bool PrepareRegionIndex(FGeometry& G, const TFunction<bool()>& Cancelled, FString& Error)
{
    if (G.Tree) return true;
    G.Mesh.TriangleIds.Reset(G.Mesh.Triangles.Num());
    // Preserve the full source scale for the pair's tolerance even when a
    // large static neighbour was copied for just this query's world box.
    G.Bounds=G.CapturedLocalBounds;
    for (const auto& V : G.Mesh.Vertices)
    {
        if (V.ContainsNaN()) { Error = TEXT("non_finite_vertex"); return false; }
        G.Bounds += V;
    }
    for (int32 I=0; I<G.Mesh.Triangles.Num(); ++I)
    {
        if (!(I % 4096) && Cancelled && Cancelled()) {Error=TEXT("cancelled"); return false;}
        const auto T=G.Mesh.Triangles[I];
        if (!G.Mesh.Vertices.IsValidIndex(T.A) || !G.Mesh.Vertices.IsValidIndex(T.B) || !G.Mesh.Vertices.IsValidIndex(T.C))
        { Error=TEXT("invalid_triangle_index"); return false; }
        const auto Cross = (G.Mesh.Vertices[T.B] - G.Mesh.Vertices[T.A]) ^ (G.Mesh.Vertices[T.C] - G.Mesh.Vertices[T.A]);
        if (Cross.IsZero()) {G.Limitations.AddUnique(TEXT("degenerate_triangles")); continue;}
        G.Mesh.TriangleIds.Add(I);
    }
    if (G.Mesh.TriangleIds.IsEmpty()) {Error=TEXT("no_valid_triangles"); return false;}
    G.Tree = MakeUnique<FTree>(&G.Mesh, false);
    G.Tree->Build(G.Mesh.TriangleIds);
    return true;
}

FRegionOverlapStats QueryRegionPair(const FGeometry& A, const FMatrix44d& TA, const FGeometry& B, const FMatrix44d& TB,
    const FBox& Box, double NearCm, int64 Budget, bool bFirstConfirmed,
    const TFunction<bool()>& Cancelled, TFunctionRef<void(const FRegionOverlapFragment&)> OnFragment, bool bOppositeCullModes)
{
    FRegionOverlapStats Stats;
    const double DetA=TA.Determinant(), DetB=TB.Determinant();
    if (!Box.IsValid || !A.Tree || !B.Tree || FMath::Abs(DetA)<UE_DOUBLE_SMALL_NUMBER || FMath::Abs(DetB)<UE_DOUBLE_SMALL_NUMBER)
    {Stats.bComplete=false; return Stats;}
    const FBox WorldA=A.Bounds.TransformBy(TA), WorldB=B.Bounds.TransformBy(TB);
    const double Radius=FMath::Max3(1.e-7, NearCm, FMath::Max(WorldA.GetSize().GetMax(),WorldB.GetSize().GetMax()) * 1.e-10);
    if (!Box.Intersect(WorldA) || !Box.Intersect(WorldB) || !WorldA.ExpandBy(Radius).Intersect(WorldB)) return Stats;
    // Large queried region with a small actual intersection: prune both trees
    // by the common world footprint before transforming any leaf triangles.
    const FBox LocalA=Box.Overlap(WorldB.ExpandBy(Radius)).TransformBy(TA.Inverse());
    const FMatrix44d InverseB=TB.Inverse();
    FTree::FTreeTraversal WalkA;
    WalkA.NextBoxF=[&](const Geometry::FAxisAlignedBox3d& Bounds,int32)
    {
        if (Stats.bComplete && Cancelled && Cancelled()) {Stats.bComplete=false; Stats.bCancelled=true;}
        return Stats.bComplete && LocalA.Intersect(FBox(Bounds.Min,Bounds.Max));
    };
    WalkA.NextTriangleF=[&](int32 IA)
    {
        if (!Stats.bComplete) return;
        ++Stats.VisitedA;
        FTriangle TriA;
        if (!TriA.Read(A.Mesh,IA,TA) || !TriA.Bounds.Intersect(Box)) return;
        const FBox LocalSearch=TriA.Bounds.Overlap(Box).ExpandBy(Radius).TransformBy(InverseB);
        FTree::FTreeTraversal WalkB;
        WalkB.NextBoxF=[&](const Geometry::FAxisAlignedBox3d& Bounds,int32)
        {return Stats.bComplete && LocalSearch.Intersect(FBox(Bounds.Min,Bounds.Max));};
        WalkB.NextTriangleF=[&](int32 IB)
        {
            if (!Stats.bComplete) return;
            if (Stats.CandidateTriangles>=Budget) {Stats.bComplete=false; return;}
            ++Stats.CandidateTriangles;
            if (!(Stats.CandidateTriangles % 1024) && Cancelled && Cancelled())
            {Stats.bComplete=false;Stats.bCancelled=true;return;}
            FTriangle TriB;
            if (!TriB.Read(B.Mesh,IB,TB) || !TriB.Bounds.Intersect(Box)) return;
            FRegionOverlapFragment Hit;
            if (!Intersect(TriA,TriB,Box,NearCm,bOppositeCullModes,Stats,Hit)) return;
            Hit.TriangleA=IA; Hit.TriangleB=IB;
            if (Hit.bCoplanar) ++Stats.Coplanar; else ++Stats.Near;
            OnFragment(Hit);
            if (bFirstConfirmed && Hit.bCoplanar) Stats.bComplete=false;
        };
        B.Tree->DoTraversal(WalkB);
    };
    A.Tree->DoTraversal(WalkA);
    return Stats;
}
}
