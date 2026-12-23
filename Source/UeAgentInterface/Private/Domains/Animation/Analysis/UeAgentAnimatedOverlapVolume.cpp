#include "Domains/Animation/Analysis/UeAgentAnimatedSurfaceGeometry.h"
#include "Domains/Animation/Analysis/UeAgentVolumeFacePartition.h"

#include "CompGeom/ExactPredicates.h"
#include "Intersection/ExactIntrTriangle3Triangle3.h"
#include "TriangleTypes.h"
#include <cmath>
#include <limits>

namespace UE::UAI::AnimationSurface
{
using namespace UE::Geometry;
namespace
{
    using namespace ExactPredicates;
    int32 ProjectionAxis(const FTriangle3d& T)
    {
        const FVector3d N = FVector3d::CrossProduct(T.V[1]-T.V[0],T.V[2]-T.V[0]).GetAbs();
        return N.X >= N.Y && N.X >= N.Z ? 0 : N.Y >= N.Z ? 1 : 2;
    }
    FVector2d Project(const FVector3d& P, int32 Axis) { return {P[(Axis+1)%3], P[(Axis+2)%3]}; }
    bool Coplanar(const FTriangle3d& T, const FTriangle3d& Other)
    {
        for (const auto& P : Other.V) if (Orient3(T.V[0],T.V[1],T.V[2],P) != 0) return false;
        return true;
    }
    bool CutsInterior(const FTriangle3d& Part, const FTriangle3d& Other)
    {
        bool Pos = false, Neg = false;
        for (const auto& P : Part.V)
        {
            const double D = Orient3(Other.V[0], Other.V[1], Other.V[2], P);
            Pos |= D > 0; Neg |= D < 0;
        }
        if (Pos && Neg)
        {
            bool Flat;
            return TExactIntrTriangle3Triangle3<double>::TestWithoutCoplanar(Part, Other, Flat);
        }
        if (Pos || Neg) return false; // The patch interior is strictly on one side.
        const int32 Axis = ProjectionAxis(Other);
        auto OutsideEdge = [&](const FTriangle3d& A, const FTriangle3d& B, bool& AllInside)
        {
            const int32 Sign = Orient2(Project(A.V[0],Axis),Project(A.V[1],Axis),Project(A.V[2],Axis)) > 0 ? 1 : -1;
            for (int32 E = 0; E < 3; ++E)
            {
                bool AnyInside = false;
                for (const auto& P : B.V)
                {
                    double H = Sign * Orient2(Project(A.V[E],Axis),Project(A.V[(E+1)%3],Axis),Project(P,Axis));
                    AnyInside |= H > 0;
                    AllInside &= H >= 0;
                }
                if (!AnyInside) return true;
            }
            return false;
        };
        bool InOther = true, Unused = true;
        if (OutsideEdge(Other, Part, InOther) || InOther) return false;
        return !OutsideEdge(Part, Other, Unused);
    }
    // A midpoint must be exactly representable before using equal-area children.
    bool Midpoint(const FVector3d& A, const FVector3d& B, FVector3d& P)
    {
        const FVector3d HalfA = A*0.5, HalfB = B*0.5;
        P = HalfA + HalfB;
        return P - HalfA == HalfB && P - HalfB == HalfA;
    }
    struct FPatch
    {
        int32 Face;
        FTriangle3d T;
        double Fraction, Radius;
    };
    bool LargerFirst(const FPatch& A, const FPatch& B) { return A.Radius > B.Radius; }
    struct FBoundaryState
    {
        double OverlapFlux = 0, OccupiedFlux = 0; // relative to this face's own winding
        double AreaShare = 0;
    };
    constexpr double VolumeEpsilon = 2.2204460492503131e-16;
    struct FFluxIntegral
    {
        double Value=0, Compensation=0, Rounding=0;
        void Add(double Flux)
        {
            const double Y=Flux-Compensation, Next=Value+Y;
            Compensation=(Next-Value)-Y;
            Value=Next;
            Rounding+=16*VolumeEpsilon*FMath::Abs(Flux);
        }
        void Bounds(double SharedError,double& Lower,double& Upper) const
        {
            const double Error=SharedError+Rounding;
            Lower=FMath::Max(0.,FMath::FloorToDouble((Value-Error)*1.e6)/1.e6);
            Upper=FMath::Max(Lower,FMath::CeilToDouble((Value+Error)*1.e6)/1.e6);
        }
    };
}

bool FSurface::MeasureVolume(const TArray<FVector3f>& P, const TBitArray<>& Eligible,
    const TArray<TArray<int32>>& Cuts, double ErrorCm3, int32 MaxRefinements,
    TFunctionRef<bool()> Cancelled, FVolumeSample& Out,FLocalGeometry& Local) const
{
    auto Tri = [&](int32 I)
    {
        const auto& V = Faces[I].Vertices;
        return FTriangle3d(FVector3d(P[V.X]),FVector3d(P[V.Y]),FVector3d(P[V.Z]));
    };
    // An embedded, oriented connected shell can only have |w| <= 1. If each
    // closed shell is embedded and every pair is separated by a supporting
    // plane (including coincident contact planes), the overlap is exactly zero.
    auto SeparatedSolids = [&]()
    {
        if (Out.Eligible > 32 || Out.SaturatedFaces) return false;
        struct FShell { FBox Box = FBox(ForceInit); TArray<int32> Faces; };
        TMap<int32,FShell> Shells;
        for (int32 I=0; I<Faces.Num(); ++I)
        {
            if (!Eligible[Shell[I]]) continue;
            for (int32 J : Cuts[I]) if (Shell[I] == Shell[J]) return false;
            auto& S = Shells.FindOrAdd(Shell[I]);
            S.Faces.Add(I);
            for (const auto& V : Tri(I).V) S.Box += V;
        }
        TArray<int32> Roots;
        Shells.GetKeys(Roots);
        for (int32 A=0; A<Roots.Num(); ++A) for (int32 B=0; B<A; ++B)
        {
            const auto& X=Shells[Roots[A]];
            const auto& Y=Shells[Roots[B]];
            if (X.Box.Max.X<=Y.Box.Min.X || Y.Box.Max.X<=X.Box.Min.X ||
                X.Box.Max.Y<=Y.Box.Min.Y || Y.Box.Max.Y<=X.Box.Min.Y ||
                X.Box.Max.Z<=Y.Box.Min.Z || Y.Box.Max.Z<=X.Box.Min.Z) continue;
            bool Separated=false;
            int32 Trials=0;
            for (int32 I : X.Faces)
            {
                if (!Cuts[I].ContainsByPredicate([&](int32 J){ return Shell[J]==Roots[B]; })) continue;
                const auto Plane=Tri(I);
                auto Side=[&](const FShell& S)
                {
                    int32 Sign=0;
                    for (int32 J : S.Faces) for (const auto& V : Tri(J).V)
                    {
                        const double H=ExactPredicates::Orient3(Plane.V[0],Plane.V[1],Plane.V[2],V);
                        const int32 NewSign=(H>0)-(H<0);
                        if (!NewSign) continue;
                        if (Sign==-NewSign) return 0;
                        Sign=NewSign;
                    }
                    return Sign;
                };
                const int32 SX=Side(X);
                if (SX && Side(Y)==-SX) { Separated=true; break; }
                if (++Trials==16) break; // remaining cases use the general integral
            }
            if (!Separated) return false;
        }
        return true;
    };
    const bool bSeparated=SeparatedSolids();
    const bool bLocal=!bSeparated && !Local.Segments.IsEmpty();
    if (bLocal) Local.Measures.SetNum(Faces.Num());
    // Both multiplicity thresholds use the same windings on the two sides
    // of each regular sheet. A half-open projected ray assigns
    // shared edges consistently. Coincident faces contribute that boundary only once.
    auto Classify = [&](int32 Face, const FTriangle3d& Base, const FVector3d& Point, FBoundaryState& State)
    {
        const int32 Axis = ProjectionAxis(Base);
        const int32 U = (Axis+1)%3, V = (Axis+2)%3;
        const FVector2d XY = Project(Point,Axis);
        TMap<int32, FIntPoint> Winds; // positive-ray winding, jump to the other side
        int32 Coincident = 0;
        bool Valid = true;
        auto Trace = [&](auto&& Self, int32 Node) -> void
        {
            const FBox& Box = NodeBoxes[Node];
            if (!Valid || !Box.IsValid || Box.Max[Axis] < Point[Axis] || Box.Min[U] > Point[U] ||
                Box.Max[U] < Point[U] || Box.Min[V] > Point[V] || Box.Max[V] < Point[V]) return;
            if (Node < LeafBase) { Self(Self,2*Node); Self(Self,2*Node+1); return; }
            const int32 Begin = (Node - LeafBase)*FacesPerLeaf;
            for (int32 J = Begin; J < FMath::Min(Begin+FacesPerLeaf,Order.Num()); ++J)
            {
                const int32 I = Order[J], S = Shell[I];
                if (!Eligible[S]) continue;
                const auto T = Tri(I);
                const FVector2d Q[3] = {Project(T.V[0],Axis), Project(T.V[1],Axis), Project(T.V[2],Axis)};
                const double Orientation = ExactPredicates::Orient2(Q[0], Q[1], Q[2]);
                if (Orientation == 0) continue;
                const int32 Sign = Orientation > 0 ? 1 : -1;
                bool Hit = true;
                for (int32 K = 0; K < 3; ++K)
                {
                    const FVector2d A = Q[K], B = Q[(K+1)%3];
                    const double H = Sign * ExactPredicates::Orient2(A,B,XY);
                    const FVector2d D = (B-A) * double(Sign);
                    if (H < 0 || (H == 0 && !(D.Y > 0 || (D.Y == 0 && D.X < 0)))) { Hit = false; break; }
                }
                if (!Hit) continue;
                const double D = Sign * ExactPredicates::Orient3(T.V[0],T.V[1],T.V[2],Point);
                if (I == Face || D == 0)
                {
                    if (I != Face && !Coplanar(Base,T)) { Valid = false; return; }
                    Winds.FindOrAdd(S,FIntPoint(0,0)).Y += Sign;
                    ++Coincident;
                }
                else if (D > 0) Winds.FindOrAdd(S,FIntPoint(0,0)).X += Sign;
            }
        };
        Trace(Trace,1);
        if (!Valid || Coincident == 0) return false;
        int32 Above = 0, Below = 0;
        for (const auto& It : Winds)
        {
            Above += FMath::Abs(It.Value.X);
            Below += FMath::Abs(It.Value.X + It.Value.Y);
        }
        const int32 OverlapJump = int32(Below >= 2) - int32(Above >= 2);
        const int32 OccupiedJump = int32(Below >= 1) - int32(Above >= 1);
        if (OverlapJump || OccupiedJump)
        {
            const double Projected = ExactPredicates::Orient2(Project(Base.V[0],Axis),Project(Base.V[1],Axis),Project(Base.V[2],Axis));
            const double SignShare=(Projected > 0 ? 1. : -1.)/Coincident;
            State = {OverlapJump*SignShare, OccupiedJump*SignShare, OverlapJump ? 1.0/Coincident : 0.};
        }
        if (OverlapJump)
        {
            for (const auto& It : Winds)
                if ((Above >= 2 && It.Value.X) || (Below >= 2 && It.Value.X + It.Value.Y)) Out.OccupyingShells.Add(It.Key);
        }
        return true;
    };

    const FVector3d Origin = NodeBoxes[1].GetCenter();
    TArray<double> Tet, Area;
    if (!bSeparated) { Tet.SetNumZeroed(Faces.Num()); Area.SetNumZeroed(Faces.Num()); }
    TArray<FPatch> Pending;
    FFluxIntegral Overlap, Occupied;
    TMap<int32,FFluxIntegral> SeparateShellFlux;
    bool bSimplePair=bLocal && ShellCount==2 && Out.Eligible==2 && !Out.SaturatedFaces;
    double Radius = 0, Rounding = 0;
    int64 Unresolved = 0;
    bool AnyBoundary = false;
    auto Accumulate = [&](int32 I,double Fraction,const FVector3d& Bary,const FBoundaryState& State,uint8 Edges)
    {
        if (bLocal)
        {
            auto& M=Local.Measures[I];
            ++Local.ClassifiedPatches;
            // Coincident active sheets have no unique local side. Their area
            // remains possible for local bounds; global flux still shares it.
            if (State.AreaShare==1. || State.OverlapFlux==0.) M.KnownMoment+=Fraction*Bary;
            if (State.AreaShare==1.)
            {
                M.ActiveMoment+=Fraction*Bary;
                M.ActiveFraction+=Fraction;
                M.PositiveEdges|=Edges;
                M.WholeActive|=Fraction==1.;
            }
            else if (State.OverlapFlux==0.) M.InactiveFraction+=Fraction;
        }
        const double PatchTet=Tet[I]*Fraction;
        if (State.OccupiedFlux!=0.) Occupied.Add(PatchTet*State.OccupiedFlux);
        if (State.OverlapFlux!=0.)
        {
            AnyBoundary = true;
            Overlap.Add(PatchTet*State.OverlapFlux);
            AddBoneScores(I,Bary,Area[I]*Fraction*State.AreaShare, Out.BoundaryBones.FindOrAdd(Shell[I]));
        }
    };
    for (int32 I = 0; I < Faces.Num(); ++I)
    {
        if (!Eligible[Shell[I]]) continue;
        const auto T = Tri(I);
        const FVector3d E = T.V[1]-T.V[0], F = T.V[2]-T.V[0], N = FVector3d::CrossProduct(E,F);
        const double SignedTet=FVector3d::DotProduct(T.V[0]-Origin,N)/6.;
        if (bSimplePair && Cuts[I].ContainsByPredicate([&](int32 J){return Shell[J]==Shell[I];})) bSimplePair=false;
        if (bSeparated || bSimplePair) SeparateShellFlux.FindOrAdd(Shell[I]).Add(SignedTet);
        if (!bSeparated) { Tet[I]=SignedTet; Area[I]=N.Size()*0.5; }
        if (bLocal) Local.Measures[I].Area=Area[I];
        // Absolute arithmetic allowance for the determinant of binary32 input
        // positions evaluated in binary64 (includes local-origin subtraction).
        const auto A = T.V[0].GetAbs()+Origin.GetAbs();
        const auto B = T.V[1].GetAbs()+T.V[0].GetAbs(), C = T.V[2].GetAbs()+T.V[0].GetAbs();
        Rounding += 64*VolumeEpsilon*(A.X*(B.Y*C.Z+B.Z*C.Y)+A.Y*(B.X*C.Z+B.Z*C.X)+A.Z*(B.X*C.Y+B.Y*C.X));
    }
    if (bSeparated)
    {
        // Embedded shells have disjoint interiors here. Each absolute signed
        // volume contributes once, including when shell orientations differ.
        for (const auto& It : SeparateShellFlux)
        {
            Occupied.Add(FMath::Abs(It.Value.Value));
            Rounding+=It.Value.Rounding;
        }
        Occupied.Bounds(Rounding,Out.OccupiedLower,Out.OccupiedUpper);
        return true;
    }
    if (bSimplePair)
        for (const auto& It : SeparateShellFlux)
            Local.EmbeddedVolumeLower.Add(It.Key,FMath::Max(0.,FMath::Abs(It.Value.Value)-It.Value.Rounding-2.*Rounding));
    auto ClassifyCenter = [&](const FPatch& Part, FBoundaryState& State)
    {
        FVector3d M, Point;
        return Midpoint(Part.T.V[0],Part.T.V[1],M) && Midpoint(M,Part.T.V[2],Point) &&
            Classify(Part.Face,Tri(Part.Face),Point,State);
    };
    auto Resolve = [&](const FPatch& Part, FBoundaryState& State)
    {
        if (!Cuts[Part.Face].IsEmpty() && Cuts[Part.Face][0] == INDEX_NONE) return false;
        for (int32 Other : Cuts[Part.Face]) if (CutsInterior(Part.T,Tri(Other))) return false;
        return ClassifyCenter(Part,State);
    };
    auto ChargeUnknown = [&](const FPatch& Part)
    {
        ++Unresolved;
        Radius = std::nextafter(Radius + Part.Radius, std::numeric_limits<double>::infinity());
        Out.UnresolvedArea += Area[Part.Face] * Part.Fraction;
    };
    auto SaveUnknown = [&](const FPatch& Part)
    {
        ChargeUnknown(Part);
        if (Cuts[Part.Face].IsEmpty() || Cuts[Part.Face][0] != INDEX_NONE) Pending.HeapPush(Part,LargerFirst);
    };
    TBitArray<> Done(false,Faces.Num());
    TArray<int32> Stack;
    TArray<FTriangle3d> InteriorCutters;
    for (int32 I = 0; I < Faces.Num(); ++I)
    {
        if ((I & 511) == 0 && Cancelled()) return false;
        if (Done[I] || !Eligible[Shell[I]]) continue;
        const FPatch Patch{I,Tri(I),1.,FMath::Abs(Tet[I])};
        if (!Cuts[I].IsEmpty() && Cuts[I][0]==INDEX_NONE)
        {
            Done[I]=true;
            SaveUnknown(Patch);
            continue;
        }
        InteriorCutters.Reset();
        for (int32 Other : Cuts[I])
        {
            const auto Cutter=Tri(Other);
            if (CutsInterior(Patch.T,Cutter))
            {
                InteriorCutters.Add(Cutter);
                if (bLocal) Local.InteriorCuts.Add({I,Other});
            }
        }
        FBoundaryState State;
        if (!InteriorCutters.IsEmpty() || !ClassifyCenter(Patch,State))
        {
            Done[I]=true;
            if (InteriorCutters.IsEmpty()) ++Out.FailedCenterFaces;
            else ++Out.CutFaces;
            auto ResolveRegion = [&](const FVector3d& Point,double Fraction,const FVector3d& Bary,uint8 Edges)
            {
                FBoundaryState RegionState;
                if (!Classify(I,Patch.T,Point,RegionState)) return false;
                Accumulate(I,Fraction,Bary,RegionState,Edges);
                return true;
            };
            FVolumeFacePartition Direct;
            if (!PartitionVolumeFace(Patch.T,InteriorCutters,26,ResolveRegion,Direct))
            {
                ++Out.PartitionLimitFaces;
                SaveUnknown(Patch);
                continue;
            }
            Out.PartitionRegions+=Direct.Regions;
            Out.UnclassifiedRegions+=Direct.UnclassifiedRegions;
            if (bLocal && Direct.ResolvedFraction==1. && Local.Measures[I].ActiveFraction==1.)
                Local.Measures[I].PartitionAllActive=true;
            if (Direct.ResolvedFraction==0.) { SaveUnknown(Patch); continue; }
            const double Missing=1.-Direct.ResolvedFraction;
            if (Missing>0.)
            {
                // Disjoint inner polygons are already integrated. Only their
                // uncovered area can contribute additional signed flux.
                ChargeUnknown({I,Patch.T,Missing,std::nextafter(Patch.Radius*Missing,std::numeric_limits<double>::infinity())});
            }
            continue;
        }
        Stack.Add(I); Done[I] = true;
        while (!Stack.IsEmpty())
        {
            const int32 Current = Stack.Pop(EAllowShrinking::No);
            Accumulate(Current,1.,FVector3d(1./3.),State,7);
            // A consistently oriented connected patch with no other sheet touching
            // it has the same two winding states along its interior.
            if (!Cuts[Current].IsEmpty()) continue;
            for (int32 K = 0; K < 3; ++K)
            {
                const int32 Next = Neighbor[Current][K];
                if (Next != INDEX_NONE && !Done[Next] && Cuts[Next].IsEmpty())
                { Done[Next] = true; Stack.Add(Next); }
            }
        }
    }
    while (!Pending.IsEmpty() && Pending.HeapTop().Radius>0 && Radius*2 > ErrorCm3 && Out.Refinements < MaxRefinements)
    {
        if ((Out.Refinements & 127) == 0 && Cancelled()) return false;
        FPatch Parent;
        Pending.HeapPop(Parent,LargerFirst,EAllowShrinking::No);
        FVector3d M[3];
        bool Exact = true;
        for (int32 K=0; K<3; ++K) Exact &= Midpoint(Parent.T.V[K],Parent.T.V[(K+1)%3],M[K]);
        if (!Exact) continue; // Its full possible contribution stays in Radius.
        ++Out.Refinements;
        --Unresolved;
        Radius = std::nextafter(Radius - Parent.Radius, std::numeric_limits<double>::infinity());
        Out.UnresolvedArea -= Area[Parent.Face]*Parent.Fraction;
        const auto Base = Tri(Parent.Face);
        for (int32 K=0; K<4; ++K)
        {
            const FTriangle3d T = K < 3 ? FTriangle3d(Parent.T.V[K],M[K],M[(K+2)%3]) : FTriangle3d(M[0],M[1],M[2]);
            const FPatch Child{Parent.Face,T,Parent.Fraction*0.25,Parent.Radius*0.25};
            FBoundaryState State;
            if (Resolve(Child,State)) Accumulate(Child.Face,Child.Fraction,Barycentric(Base.V[0],Base.V[1],Base.V[2],T.Centroid()),State,0);
            else SaveUnknown(Child);
        }
    }
    Out.UnresolvedArea = Unresolved ? FMath::Max(0.,Out.UnresolvedArea) : 0.;
    // Each unresolved patch can contribute +/- |signed tetrahedron| to either
    // integral. The rounding allowance for each sum is tracked separately.
    const double SharedError=(Unresolved ? FMath::Max(0.,Radius) : 0.)+Rounding;
    if (AnyBoundary || Unresolved) Overlap.Bounds(SharedError,Out.Lower,Out.Upper);
    Occupied.Bounds(SharedError,Out.OccupiedLower,Out.OccupiedUpper);
    Out.OccupiedLower=FMath::Max(Out.OccupiedLower,Out.Lower);
    Local.PairOverlapUpper=Out.Upper;
    return true;
}
}
