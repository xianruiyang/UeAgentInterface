#include "Domains/Animation/Analysis/UeAgentAnimatedSurfaceGeometry.h"

#include "Intersection/ExactIntrTriangle3Triangle3.h"
#include "Distance/DistTriangle3Triangle3.h"
#include "CompGeom/ExactPredicates.h"
#include "HAL/PlatformTime.h"
#include "Intersection/IntrTriangle3Triangle3.h"

#include <limits>

DEFINE_LOG_CATEGORY(LogUaiBoneCollisionWitness);

namespace UE::UAI::AnimationSurface
{
using namespace UE::Geometry;
namespace
{
    FTriangle3d Triangle(const FFace& F, const TArray<FVector3f>& P)
    {
        return FTriangle3d(FVector3d(P[F.Vertices.X]), FVector3d(P[F.Vertices.Y]), FVector3d(P[F.Vertices.Z]));
    }

    struct FSets
    {
        TArray<int32> Parent;
        explicit FSets(int32 Num)
        {
            Parent.SetNumUninitialized(Num);
            for (int32 I = 0; I < Num; ++I) Parent[I] = I;
        }
        int32 Find(int32 I)
        {
            while (I != Parent[I]) { Parent[I] = Parent[Parent[I]]; I = Parent[I]; }
            return I;
        }
        void Join(int32 A, int32 B) { A = Find(A); B = Find(B); Parent[B] = A; }
    };

    uint64 PairKey(int32 A, int32 B) { return (uint64(uint32(A)) << 32) | uint32(B); }

    // For volume, use exact signs on the posed float vertices. A shared edge/point
    // only excuses that feature; folded-back coplanar neighbors still form cutters.
    bool PossibleVolumeCut(const FTriangle3d& A, const FTriangle3d& B, const FIntVector& IdA,
        const FIntVector& IdB, bool SameShell, const TArray<int32>& Topo, int64& SharedVertexOppositeRays)
    {
        int32 Shared = 0, SharedI = INDEX_NONE, SharedJ = INDEX_NONE;
        if (SameShell)
            for (int32 I=0; I<3; ++I) for (int32 J=0; J<3; ++J)
                if (Topo[IdA[I]] == Topo[IdB[J]]) { ++Shared; SharedI=I; SharedJ=J; break; }
        if (Shared==2)
            for (int32 J=0; J<3; ++J)
            {
                const int32 V=Topo[IdB[J]];
                if (V!=Topo[IdA.X] && V!=Topo[IdA.Y] && V!=Topo[IdA.Z] &&
                    ExactPredicates::Orient3(A.V[0],A.V[1],A.V[2],B.V[J])!=0) return false;
            }
        if (Shared==1)
        {
            auto RaySide = [](const FTriangle3d& T, int32 Common, const FTriangle3d& Plane)
            {
                const double D1=ExactPredicates::Orient3(Plane.V[0],Plane.V[1],Plane.V[2],T.V[(Common+1)%3]);
                const double D2=ExactPredicates::Orient3(Plane.V[0],Plane.V[1],Plane.V[2],T.V[(Common+2)%3]);
                const int32 S1=(D1>0)-(D1<0), S2=(D2>0)-(D2<0);
                return S1!=0 && S1==S2 ? 2 : S1!=0 && S2!=0 ? S1 : 0;
            };
            const int32 ADir=RaySide(A,SharedI,B), BDir=RaySide(B,SharedJ,A);
            // In the cyclic vertex orders, the two inward slice directions are
            // ADir*(nA x nB) and BDir*(nB x nA), up to a common sign.
            if (ADir==2 || BDir==2) return false;
            if (ADir!=0 && ADir==BDir) { ++SharedVertexOppositeRays; return false; }
        }
        bool Flat = false;
        const bool Meets = TExactIntrTriangle3Triangle3<double>::TestWithoutCoplanar(A,B,Flat);
        if (!Flat) return Shared<2 && Meets;
        const auto N = FVector3d::CrossProduct(A.V[1]-A.V[0],A.V[2]-A.V[0]).GetAbs();
        const int32 Axis=N.X>=N.Y && N.X>=N.Z ? 0 : N.Y>=N.Z ? 1 : 2;
        auto Q=[Axis](const FVector3d& V){return FVector2d(V[(Axis+1)%3],V[(Axis+2)%3]);};
        auto Separated=[&](const FTriangle3d& T,const FTriangle3d& Other)
        {
            const double Sign=ExactPredicates::Orient2(Q(T.V[0]),Q(T.V[1]),Q(T.V[2]))>0 ? 1. : -1.;
            for (int32 E=0; E<3; ++E)
            {
                int32 Outside=0, On=0;
                for (const auto& V : Other.V)
                {
                    const double D=Sign*ExactPredicates::Orient2(Q(T.V[E]),Q(T.V[(E+1)%3]),Q(V));
                    Outside += D<0; On += D==0;
                }
                if (Outside==3 || (Shared==2 && Outside==1 && On==2)) return true;
                if (Shared==1 && Outside==2 && On==1 &&
                    ExactPredicates::Orient2(Q(T.V[E]),Q(T.V[(E+1)%3]),Q(A.V[SharedI]))==0) return true;
            }
            return false;
        };
        return !Separated(A,B) && !Separated(B,A);
    }

    bool Normal(const FTriangle3d& T,double Tol,FVector3d& Out,double* EdgeAllowance=nullptr)
    {
        const auto N=FVector3d::CrossProduct(T.V[1]-T.V[0],T.V[2]-T.V[0]);
        const double Length=N.Size();
        const double Edge=FMath::Sqrt(FMath::Max3((T.V[0]-T.V[1]).SizeSquared(),(T.V[1]-T.V[2]).SizeSquared(),(T.V[2]-T.V[0]).SizeSquared()));
        if(Length<=Tol*Edge)return false;
        if (EdgeAllowance)
        {
            // Moving either edge by <= r <= Edge changes the cross product by
            // at most 2*Edge*r + r*r. Allow also for the change in Tol*Edge.
            const double Margin=Length-Tol*Edge-128.*std::numeric_limits<double>::epsilon()*(Edge*Edge+Tol*Edge);
            *EdgeAllowance=FMath::Min(*EdgeAllowance,FMath::Min(Edge,Margin/(3.*Edge+Tol)));
        }
        Out=N/Length;
        return true;
    }
    void RefitFace(const FFace& Face, const TArray<FVector3f>& Positions, double Tol, FBox& Bounds, FVector3d& N,
                   double* EdgeAllowance=nullptr)
    {
        const auto T = Triangle(Face, Positions);
        if (!Normal(T, Tol, N, EdgeAllowance))
        {
            Bounds.Init();
            N = FVector3d::ZeroVector;
            return;
        }
        FBox Box(T.V[0], T.V[0]);
        Box += T.V[1]; Box += T.V[2];
        Bounds = Box.ExpandBy(Tol);
    }

    bool FindTriangleHit(FIntrTriangle3Triangle3d& Hit,double Tol)
    {
        Hit.SetTolerance(Tol);
        Hit.SetReportCoplanarIntersection(true);
        return Hit.Find() && Hit.Quantity>0;
    }
    struct FPlaneSides
    {
        int32 Positive = 0, Negative = 0, Zero = 0, OffPlane = INDEX_NONE;
        FPlaneSides(const FTriangle3d& T, const FVector3d& Origin, const FVector3d& N, double Tol)
        {
            for (int32 I = 0; I < 3; ++I)
            {
                const double D = FVector3d::DotProduct(T.V[I] - Origin, N);
                if (D > Tol) { ++Positive; OffPlane = I; }
                else if (D < -Tol) { ++Negative; OffPlane = I; }
                else ++Zero;
            }
        }
        bool Separated() const { return Positive == 3 || Negative == 3; }
        bool Straddles() const { return Positive && Negative; }
    };
}

double FSurface::InteriorCrossing(const FVector3f (&P)[2][3],double Tol)
{
    const FTriangle3d A{FVector3d(P[0][0]),FVector3d(P[0][1]),FVector3d(P[0][2])};
    const FTriangle3d B{FVector3d(P[1][0]),FVector3d(P[1][1]),FVector3d(P[1][2])};
    FVector3d NA,NB;
    if(!Normal(A,Tol,NA) || !Normal(B,Tol,NB))return 0.;
    if(!FPlaneSides(A,B.V[0],NB,Tol).Straddles() || !FPlaneSides(B,A.V[0],NA,Tol).Straddles())return 0.;
    FIntrTriangle3Triangle3d Hit(A,B);
    return FindTriangleHit(Hit,Tol) && Hit.Quantity==2 ? FVector3d::Distance(Hit.Points[0],Hit.Points[1]) : 0.;
}
TArray<int32> SpatialFaceOrder(TConstArrayView<FFace> Faces,const TArray<FVector3f>& Reference,bool TwoRegions)
{
    FBox Bounds(ForceInit);
    for (const FVector3f& P : Reference) Bounds += FVector3d(P);
    const FVector3d Extent = Bounds.GetSize();
    TArray<uint64> Sorted;
    Sorted.Reserve(Faces.Num());
    for (int32 I = 0; I < Faces.Num(); ++I)
    {
        const auto Tri = Triangle(Faces[I], Reference);
        const FVector3d Center = Tri.Centroid();
        uint32 Morton = 0;
        for (int32 Axis = 0; Axis < 3; ++Axis)
        {
            const double U = Extent[Axis] > 0 ? (Center[Axis] - Bounds.Min[Axis]) / Extent[Axis] : 0;
            Morton |= FMath::MortonCode3(uint32(FMath::Clamp(U, 0.0, 1.0) * 1023)) << Axis;
        }
        const uint64 Side=TwoRegions ? uint64(Faces[I].Bone)<<63 : 0;
        Sorted.Add(Side | (uint64(Morton) << 32) | uint32(I));
    }
    Sorted.Sort();
    TArray<int32> Order;
    Order.Reserve(Sorted.Num());
    for (uint64 Key : Sorted) Order.Add(int32(uint32(Key)));
    return Order;
}
FSurface::FSurface(TArray<FFace>&& InFaces, const TArray<FVector3f>& Reference, TArray<FVertexSkin>&& InSkin,
    TArray<int32>&& TopologyVertices,bool bTwoRegions,TSharedPtr<const FReferenceFolds> Index)
    : ReferenceFolds(MoveTemp(Index)), Faces(MoveTemp(InFaces)), Skin(MoveTemp(InSkin)), Topology(MoveTemp(TopologyVertices))
{
    const double Start=FPlatformTime::Seconds();
    BuildShells();
    Order=SpatialFaceOrder(Faces,Reference,bTwoRegions);
    LeafBase = FMath::RoundUpToPowerOfTwo(FMath::DivideAndRoundUp(Order.Num(), FacesPerLeaf));
    NodeBoxes.SetNum(2 * LeafBase);
    if (bTwoRegions)
    {
        RegionTopology.Reserve(Faces.Num());
        for (const FFace& Face : Faces)
        {
            const FIntVector V(Topology[Face.Vertices.X],Topology[Face.Vertices.Y],Topology[Face.Vertices.Z]);
            const uint64 Bits=(1ull<<(V.X&63))|(1ull<<(V.Y&63))|(1ull<<(V.Z&63));
            RegionTopology.Add({V,Bits});
        }
        FaceLeaves.SetNumUninitialized(Faces.Num());
        Ordinal.SetNumUninitialized(Faces.Num());
        for(int32 J=0;J<Order.Num();++J)
        {
            FaceLeaves[Order[J]]=LeafBase+J/FacesPerLeaf;
            Ordinal[Order[J]]=J;
        }
        RegionMasks.SetNumZeroed(2*LeafBase);
        for (int32 J=0;J<Order.Num();++J) RegionMasks[LeafBase+J/FacesPerLeaf]|=uint8(1U<<Faces[Order[J]].Bone);
        for (int32 I=LeafBase-1;I>0;--I) RegionMasks[I]=RegionMasks[2*I]|RegionMasks[2*I+1];
        const int32 Half=Faces.Num()/2;
        SelfCache.Mirrored=Half>0 && Half*2==Faces.Num() && !ClosedCount;
        double ExtentSum=0.;
        for (int32 I=0; SelfCache.Mirrored && I<Half; ++I)
        {
            SelfCache.Mirrored=Faces[I].Bone==0 && Faces[I+Half].Bone==1 &&
                Faces[I].Vertices==Faces[I+Half].Vertices && Order[I]+Half==Order[I+Half];
            const auto T=Triangle(Faces[I],Reference);
            ExtentSum+=(T.V[1]-T.V[0]).Size()+(T.V[2]-T.V[1]).Size()+(T.V[0]-T.V[2]).Size();
        }
        if (SelfCache.Mirrored) SelfCache.Padding=ExtentSum/(3.*Half*8.);
    }
    Normals.SetNum(Faces.Num());
    FaceBoxes.SetNum(Faces.Num());
    ReferenceSurfaceSeconds=FPlatformTime::Seconds()-Start;
}

void FSurface::BuildShells()
{
    struct FEdge { int32 Face, Local, Count; };
    TMap<uint64, FEdge> Edges;
    FSets Islands(Faces.Num()), Fans(Faces.Num() * 3);
    TBitArray<> Oriented(true, Faces.Num());
    Neighbor.Init(FIntVector(INDEX_NONE), Faces.Num());
    for (int32 I = 0; I < Faces.Num(); ++I)
    {
        const FIntVector& V = Faces[I].Vertices;
        for (int32 E = 0; E < 3; ++E)
        {
            const int32 Next = (E + 1) % 3;
            const int32 A = Topology[V[E]], B = Topology[V[Next]];
            const uint64 Key = PairKey(FMath::Min(A, B), FMath::Max(A, B));
            if (FEdge* First = Edges.Find(Key))
            {
                Islands.Join(I, First->Face);
                ++First->Count;
                const bool bOpposite = Topology[Faces[First->Face].Vertices[First->Local]] == B;
                if (First->Count == 2)
                {
                    Neighbor[I][E] = First->Face;
                    Neighbor[First->Face][First->Local] = I;
                    const int32 TheirNext = (First->Local + 1) % 3;
                    Fans.Join(3 * I + E, 3 * First->Face + (bOpposite ? TheirNext : First->Local));
                    Fans.Join(3 * I + Next, 3 * First->Face + (bOpposite ? First->Local : TheirNext));
                    if (!bOpposite) Oriented[I] = false;
                }
                else if (First->Count == 3)
                {
                    const int32 Other = Neighbor[First->Face][First->Local];
                    if (Other != INDEX_NONE)
                        for (int32 J = 0; J < 3; ++J)
                            if (Neighbor[Other][J] == First->Face) Neighbor[Other][J] = INDEX_NONE;
                    Neighbor[First->Face][First->Local] = INDEX_NONE;
                }
            }
            else Edges.Add(Key, {I, E, 1});
        }
    }
    Shell.SetNumUninitialized(Faces.Num());
    Closed.Init(true, Faces.Num());
    TSet<int32> Boundary, Nonmanifold, Inconsistent;
    TMap<uint64, int32> VertexFans;
    for (int32 I = 0; I < Faces.Num(); ++I)
    {
        const int32 S = Shell[I] = Islands.Find(I);
        if (S == I) ShellRoots.Add(S);
        if (!Oriented[I]) Inconsistent.Add(S);
        for (int32 E = 0; E < 3; ++E)
        {
            if (Neighbor[I][E] == INDEX_NONE)
            {
                const int32 A = Topology[Faces[I].Vertices[E]], B = Topology[Faces[I].Vertices[(E+1)%3]];
                if (Edges.FindChecked(PairKey(FMath::Min(A,B),FMath::Max(A,B))).Count == 1) Boundary.Add(S);
                else Nonmanifold.Add(S);
            }
            const int32 Fan = Fans.Find(3 * I + E);
            const uint64 Key = PairKey(S, Topology[Faces[I].Vertices[E]]);
            if (const int32* First = VertexFans.Find(Key))
            {
                if (*First != Fan) Nonmanifold.Add(S);
            }
            else VertexFans.Add(Key, Fan);
        }
    }
    ShellCount = ShellRoots.Num();
    for (int32 S : ShellRoots)
    {
        Closed[S] = !Boundary.Contains(S) && !Nonmanifold.Contains(S) && !Inconsistent.Contains(S);
        if (Closed[S]) ++ClosedCount;
    }
    BoundaryShells = Boundary.Num();
    NonmanifoldShells = Nonmanifold.Num();
    InconsistentShells = Inconsistent.Num();
}

TSharedPtr<const FReferenceFolds> FReferenceFolds::Build(const FSurface& S,TConstArrayView<FVector3f> Reference,
    TSharedPtr<const FReferenceFoldShapes> Native,double GeometryTolerance,TFunctionRef<bool()> Cancelled)
{
    if (!Native) return {};
    const double Start=FPlatformTime::Seconds();
    auto Index=MakeShared<FReferenceFolds>();
    Index->Native=MoveTemp(Native);
    const auto& Source=*Index->Native;
    const auto& Owners=Source.Owners;
    for (const auto& Shapes:Source.ShapesByBone)
    {
        double Maximum=0.;
        for (int Id:Shapes) Maximum=FMath::Max3(Maximum,Source.Shapes[Id].Radius,Source.Shapes[Id].OtherRadius);
        Index->MaximumScale.Add(Maximum);
    }
    Index->Rest.Append(Reference.GetData(),Reference.Num());
    Index->Cells.SetNum(S.Faces.Num());
    FSets Fans(3*S.Faces.Num());
    for (int I=0;I<S.Faces.Num();++I)
    {
        if (!(I&1023) && Cancelled()) return {};
        const auto& F=S.Faces[I]; auto& Cell=Index->Cells[I];
        Cell.Vertices=F.Vertices; Cell.Shell=S.Shell[I];
        if (Owners.IsValidIndex(F.Bone)) Cell.Body=Owners[F.Bone];
        if (Index->RenderToCell.Num()<=F.RenderTriangle)
            Index->RenderToCell.AddDefaulted(F.RenderTriangle+1-Index->RenderToCell.Num());
        Index->RenderToCell[F.RenderTriangle]=I+1;
        for (int E=0;E<3;++E)
        {
            const int J=S.Neighbor[I][E];
            if (J<=I) continue;
            const auto& V=S.Faces[J].Vertices;
            for (int K=0;K<3;++K)
            {
                if (S.Neighbor[J][K]!=I) continue;
                const int A=F.Vertices[E], B=F.Vertices[(E+1)%3];
                int U=K,W=(K+1)%3;
                if (S.Topology[V[U]]!=S.Topology[A]) Swap(U,W);
                if (S.Topology[V[U]]!=S.Topology[A] || S.Topology[V[W]]!=S.Topology[B] ||
                    Reference[A]!=Reference[V[U]] || Reference[B]!=Reference[V[W]]) continue;
                Fans.Join(3*I+E,3*J+U); Fans.Join(3*I+(E+1)%3,3*J+W);
                const int Node=Index->AddNode(I,(FVector(Reference[A])+FVector(Reference[B]))*.5);
                Index->Nodes[Node].Faces.Add(J); Index->Cells[J].Nodes.Add(Node);
                break;
            }
        }
    }
    TArray<int32> CornerNodes;
    CornerNodes.Init(INDEX_NONE,3*S.Faces.Num());
    for (int I=0;I<S.Faces.Num();++I)
    {
        if (!(I&1023) && Cancelled()) return {};
        for (int K=0;K<3;++K)
        {
            int& N=CornerNodes[Fans.Find(3*I+K)];
            if (N==INDEX_NONE) N=Index->AddNode(I,FVector(Reference[S.Faces[I].Vertices[K]]));
            else { Index->Cells[I].Nodes.AddUnique(N); Index->Nodes[N].Faces.AddUnique(I); }
        }
    }
    // Use the existing reference Morton hierarchy; two subtrees in one shell cannot form a fitting pair.
    if (S.ShellCount>1)
    {
        const double Gap=GeometryTolerance;
        TArray<FBox> Boxes; Boxes.Init(FBox(ForceInit),2*S.LeafBase);
        TArray<int32> Shells; Shells.Init(INDEX_NONE,2*S.LeafBase);
        auto AddShell=[](int& A,int B) { if (A==INDEX_NONE) A=B; else if (B!=INDEX_NONE && B!=A) A=-2; };
        for (int J=0;J<S.Order.Num();++J)
        {
            const int I=S.Order[J],Leaf=S.LeafBase+J/FSurface::FacesPerLeaf;
            for (int K=0;K<3;++K) Boxes[Leaf]+=FVector(Reference[S.Faces[I].Vertices[K]]);
            AddShell(Shells[Leaf],S.Shell[I]);
        }
        for (int J=S.LeafBase-1;J>0;--J)
        {
            Boxes[J]=Boxes[2*J]+Boxes[2*J+1];
            Shells[J]=Shells[2*J]; AddShell(Shells[J],Shells[2*J+1]);
        }
        int Visits=0;
        auto Visit=[&](auto&& Self,int A,int B)->bool
        {
            if (!(++Visits&255) && Cancelled()) return false;
            if (!Boxes[A].IsValid || !Boxes[B].IsValid || (Shells[A]>=0 && Shells[A]==Shells[B]) ||
                !Boxes[A].ExpandBy(Gap).Intersect(Boxes[B])) return true;
            if (A==B && A<S.LeafBase)
                return Self(Self,2*A,2*A) && Self(Self,2*A,2*A+1) && Self(Self,2*A+1,2*A+1);
            if (A<S.LeafBase && (B>=S.LeafBase || A<B)) return Self(Self,2*A,B) && Self(Self,2*A+1,B);
            if (B<S.LeafBase) return Self(Self,A,2*B) && Self(Self,A,2*B+1);
            const int StartA=(A-S.LeafBase)*FSurface::FacesPerLeaf,StartB=(B-S.LeafBase)*FSurface::FacesPerLeaf;
            for (int I=StartA;I<FMath::Min(StartA+FSurface::FacesPerLeaf,S.Order.Num());++I)
                for (int J=A==B?I+1:StartB;J<FMath::Min(StartB+FSurface::FacesPerLeaf,S.Order.Num());++J)
                    if (S.Shell[S.Order[I]]!=S.Shell[S.Order[J]]) Index->Fit(S.Order[I],S.Order[J],Gap);
            return true;
        };
        if (!Visit(Visit,1,1)) return {};
    }
    if (!Index->IndexPaths(Cancelled)) return {};
    Index->BuildSeconds=Source.CaptureSeconds+S.ReferenceSurfaceSeconds+FPlatformTime::Seconds()-Start;
    return Index;
}

bool FSurface::ClosestPair(const FVector3d (&A)[3], const FVector3d (&B)[3], FVector3d& OnA, FVector3d& OnB)
{
    if (FVector3d::CrossProduct(A[1]-A[0],A[2]-A[0]).SquaredLength() == 0. ||
        FVector3d::CrossProduct(B[1]-B[0],B[2]-B[0]).SquaredLength() == 0.) return false;
    FDistTriangle3Triangle3d Query(FTriangle3d(A[0],A[1],A[2]), FTriangle3d(B[0],B[1],B[2]));
    if (!FMath::IsFinite(Query.GetSquared())) return false;
    // UE 5.6 orders TriangleClosest by edge vs. face in its second sweep as well.
    // Each TriangleBaryCoords entry always belongs to its indexed input triangle.
    auto Point = [](const FVector3d (&Triangle)[3], FVector3d W, FVector3d& Result)
    {
        if (W.ContainsNaN() || W.GetMin() < -UE_KINDA_SMALL_NUMBER) return false;
        W = W.ComponentMax(FVector3d::ZeroVector);
        const double Sum = W.X + W.Y + W.Z;
        if (!(Sum > 0.) || !FMath::IsFinite(Sum)) return false;
        W /= Sum;
        Result = Triangle[0]*W.X + Triangle[1]*W.Y + Triangle[2]*W.Z;
        return !Result.ContainsNaN();
    };
    return Point(A, Query.TriangleBaryCoords[0], OnA) && Point(B, Query.TriangleBaryCoords[1], OnB);
}
FVector3d FSurface::Barycentric(const FVector3d& A,const FVector3d& B,const FVector3d& C,const FVector3d& P)
{
    const FVector3d N=FVector3d::CrossProduct(B-A,C-A).GetAbs();
    const int32 Axis=N.X>=N.Y && N.X>=N.Z ? 0 : N.Y>=N.Z ? 1 : 2;
    auto Project=[Axis](const FVector3d& V){return FVector2d(V[(Axis+1)%3],V[(Axis+2)%3]);};
    const auto X=Project(A), Y=Project(B), Z=Project(C), Q=Project(P);
    const double Den=ExactPredicates::Orient2(X,Y,Z);
    return FVector3d(ExactPredicates::Orient2(Y,Z,Q),ExactPredicates::Orient2(Z,X,Q),ExactPredicates::Orient2(X,Y,Q))/Den;
}

void FSurface::AddBoneScores(int32 Id, const FVector3d& Bary, double Measure, FBoneScores& Scores) const
{
    const FVector3d B(FMath::Max(Bary.X,0.), FMath::Max(Bary.Y,0.), FMath::Max(Bary.Z,0.));
    const double Sum = B.X + B.Y + B.Z;
    if (Sum <= 0) return;
    for (int32 K = 0; K < 3; ++K)
    {
        const auto& Vertex = Skin[Faces[Id].Vertices[K]];
        for (const auto& Influence : Vertex.Influences)
            Scores.FindOrAdd(Influence.Bone) += Measure * (B[K] / Sum) * (double(Influence.Weight) / Vertex.Sum);
    }
}

bool FSurface::Neighbors(int32 A, int32 B, bool SkipSharedVertex) const
{
    const auto Shares = [SkipSharedVertex](const FIntVector& X,const FIntVector& Y)
    {
        const auto Contains=[&Y](int32 I){return I==Y.X || I==Y.Y || I==Y.Z;};
        const int32 Matches=int32(Contains(X.X))+int32(Contains(X.Y))+int32(Contains(X.Z));
        return Matches >= (SkipSharedVertex ? 1 : 2);
    };
    if (!RegionTopology.IsEmpty())
    {
        const auto& L=RegionTopology[A]; const auto& R=RegionTopology[B];
        return (L.VertexBits&R.VertexBits)!=0 && Shares(L.Vertices,R.Vertices);
    }
    const auto Canonical=[this](int32 I){const auto& V=Faces[I].Vertices; return FIntVector(Topology[V.X],Topology[V.Y],Topology[V.Z]);};
    return Shares(Canonical(A),Canonical(B));
}
void FSurface::ClosestRegions(const TArray<FVector3f> &Positions, FPairFeatures &Features,
    const TMap<FIntPoint,FVector>& Accepted,double Tolerance,TFunctionRef<bool()> Cancelled)
{
    double Best = MAX_dbl;
    auto Gap2 = [](const FBox &A, const FBox &B) {
        if (!A.IsValid || !B.IsValid)
            return MAX_dbl;
        return (A.Min - B.Max).ComponentMax(B.Min - A.Max).ComponentMax(FVector::ZeroVector).SizeSquared();
    };
    struct FPatch
    {
        FVector P[3],Rest[3];
        FBox Bounds() const { FBox Box(ForceInit); for (auto& V:P) Box+=V; return Box; }
    };
    struct FDomain { FPatch Side[2]; FIntPoint Faces; double Lower2=0.; };
    TArray<FDomain> Work;
    auto Earlier=[](const FDomain& L,const FDomain& R){return L.Lower2<R.Lower2;};
    auto Push=[&](FDomain Item)
    {
        Item.Lower2=Gap2(Item.Side[0].Bounds(),Item.Side[1].Bounds());
        if (Item.Lower2<Best) Work.Add(MoveTemp(Item));
    };
    auto Take=[&](FIntPoint Pair,FPairFeature Hit)
    {
        const double D=FVector::DistSquared(Hit.PointA,Hit.PointB);
        if (D<Best) { Best=D; Hit.A=Pair.X; Hit.B=Pair.Y; Features.Nearest=Hit; }
    };
    // A preceding face pair is only a hint. Re-establish the upper bound
    // from the current pose and policy, leaving Best and all tie-breaking
    // to the ordered search. A newly exempt pair cannot supply this bound.
    double Upper2=MAX_dbl;
    const int32 HintA=NearestHint.X,HintB=NearestHint.Y;
    if (HintA!=INDEX_NONE && FaceBoxes[HintA].IsValid && FaceBoxes[HintB].IsValid &&
        !Neighbors(HintA,HintB,Features.SkipSharedVertex) &&
        !Accepted.Contains({FMath::Min(HintA,HintB),FMath::Max(HintA,HintB)}))
    {
        const auto TA=Triangle(Faces[HintA],Positions), TB=Triangle(Faces[HintB],Positions);
        FVector A,B,C,D;
        const bool Forward=ClosestPair(TA.V,TB.V,A,B), Reverse=ClosestPair(TB.V,TA.V,C,D);
        Features.ClosestPairs+=2;
        if (Forward && Reverse)
        {
            // The traversal can reverse the pair when child extents change.
            const double Gap=FMath::Max(FVector::Dist(A,B),FVector::Dist(C,D))+Tolerance;
            Upper2=Gap*Gap;
        }
    }
    auto Prune=[&](double Gap) { return Gap>=Best || Gap>Upper2; };
    // An AABB overlap often survives even when both triangles lie on a
    // single sheet. Projection of a convex triangle is the interval of its
    // three corners. Any strict interval gap gives a distance lower bound.
    const double Pad=Tolerance+128.*std::numeric_limits<double>::epsilon()*
        FMath::Max(1.,NodeBoxes[1].GetCenter().GetAbsMax()+NodeBoxes[1].GetExtent().GetMax());
    auto Beyond=[&](const FTriangle3d& A,const FTriangle3d& B,const FVector& NA,const FVector& NB)
    {
        const double Bound=FMath::Min(Best,Upper2);
        if (Bound==MAX_dbl) return false;
        const double R=FMath::Sqrt(Bound)+Pad;
        auto Separates=[&](const FVector& Axis)
        {
            const double X0=A.V[0].Dot(Axis), X1=A.V[1].Dot(Axis), X2=A.V[2].Dot(Axis);
            const double Y0=B.V[0].Dot(Axis), Y1=B.V[1].Dot(Axis), Y2=B.V[2].Dot(Axis);
            const double Gap=FMath::Max(FMath::Min3(X0,X1,X2)-FMath::Max3(Y0,Y1,Y2),
                                        FMath::Min3(Y0,Y1,Y2)-FMath::Max3(X0,X1,X2));
            return Gap>0. && Gap*Gap>R*R*Axis.SizeSquared();
        };
        if (Separates(NA) || Separates(NB)) return true;
        for (int32 E=0; E<3; ++E)
        {
            const int32 Next=(E+1)%3;
            if (Separates(NA.Cross(A.V[Next]-A.V[E])) || Separates(NB.Cross(B.V[Next]-B.V[E]))) return true;
        }
        return false;
    };
    int32 Visited = 0;
    bool Stopped = false;
    // With duplicated regions the nearest walk still has two possible
    // orientations. Only the shared-vertex predicate is symmetric.
    const int Half=Order.Num()/2;
    const bool UseNeighbors=SelfCache.Mirrored && Features.SkipSharedVertex && SelfCache.Adjacent.Num()==Half;
    auto Adjacent=[&](int I,int J) {
        if (UseNeighbors)
        {
            const int II=I>=Half ? I-Half : I;
            const int JJ=J>=Half ? J-Half : J;
            if (II==JJ) return true;
            const int Low=FMath::Min(II,JJ),Bit=FMath::Max(II,JJ)-Low/4*4;
            if (Bit<64) return (SelfCache.Adjacent[Low] & (uint64(1)<<Bit))!=0;
        }
        return Neighbors(Order[I],Order[J],Features.SkipSharedVertex);
    };
    auto Closest = [&](auto &&Self, int A, int B, double Lower) -> void {
        if ((++Visited & 63) == 0 && Cancelled()) Stopped = true;
        if (Stopped) return;
        if ((RegionMasks[A] | RegionMasks[B]) != 3 || Prune(Lower))
            return;
        if (A == B && A < LeafBase)
        {
            Self(Self, 2 * A, 2 * A, 0.);
            Self(Self, 2 * A, 2 * A + 1,Gap2(NodeBoxes[2*A],NodeBoxes[2*A+1]));
            Self(Self, 2 * A + 1, 2 * A + 1,0.);
            return;
        }
        if (A < LeafBase || B < LeafBase)
        {
            const bool SplitA = B >= LeafBase || (A < LeafBase && NodeBoxes[A].GetExtent().SizeSquared() >=
                                                                      NodeBoxes[B].GetExtent().SizeSquared());
            const int X = SplitA ? A : B, Y = SplitA ? B : A;
            int J = 2 * X, K = J + 1;
            double First=Gap2(NodeBoxes[J],NodeBoxes[Y]),Second=Gap2(NodeBoxes[K],NodeBoxes[Y]);
            if (Second<First) { Swap(J,K); Swap(First,Second); }
            // Recheck the saved bound against the live best after the
            // first child. Retain even the exact tie order of the walk.
            if (!Prune(First)) Self(Self,J,Y,First);
            if (!Prune(Second)) Self(Self,K,Y,Second);
            return;
        }
        for (int I = (A - LeafBase) * FacesPerLeaf; I < FMath::Min((A - LeafBase + 1) * FacesPerLeaf, Order.Num()); ++I)
        {
            const int X=Order[I];
            if (Prune(Gap2(FaceBoxes[X],NodeBoxes[B]))) continue;
            for (int J = A == B ? I + 1 : (B - LeafBase) * FacesPerLeaf;
                 J < FMath::Min((B - LeafBase + 1) * FacesPerLeaf, Order.Num()); ++J)
            {
                const int Y=Order[J];
                if (Faces[X].Bone == Faces[Y].Bone || Prune(Gap2(FaceBoxes[X],FaceBoxes[Y])) || Adjacent(I,J))
                    continue;
                const auto TA = Triangle(Faces[X], Positions), TB = Triangle(Faces[Y], Positions);
                const FIntPoint Key(FMath::Min(X,Y),FMath::Max(X,Y));
                const auto* Crossing=Accepted.Find(Key);
                if (!Crossing)
                {
                    if (Beyond(TA,TB,Normals[X],Normals[Y])) continue;
                    ++Features.ClosestPairs;
                    FPairFeature Hit;
                    if (ClosestPair(TA.V,TB.V,Hit.PointA,Hit.PointB)) Take({X,Y},Hit);
                    continue;
                }
                ++Features.ClosestPairs;
                FPairFeature Local;
                if (ReferenceFolds->CoincidentNearest(Faces[X].RenderTriangle,Faces[Y].RenderTriangle,TA.V,TB.V,*Crossing,
                    Tolerance,Local.PointA,Local.PointB))
                {
                    ++Features.NearestPatchPairs;
                    Take({X,Y},Local);
                    continue;
                }
                FDomain Domain; Domain.Faces={X,Y};
                for (int S=0;S<2;++S)
                {
                    auto& Patch=Domain.Side[S];
                    ReferenceFolds->ReferenceTriangle(Faces[S?Y:X].RenderTriangle,Patch.Rest);
                    for (int K=0;K<3;++K) Patch.P[K]=S?TB.V[K]:TA.V[K];
                }
                Push(MoveTemp(Domain));
            }
        }
    };
    Closest(Closest,1,1,NodeBoxes[1].IsValid ? 0. : MAX_dbl);
    Work.Sort([&](const FDomain& L,const FDomain& R){return Earlier(R,L);});
    double Unresolved=MAX_dbl;
    FReferenceFolds::FNearestPaths Nearby;
    // Only pairs with a wholly certified raw crossing entered Work. All other faces have
    // already supplied ordinary nearest candidates and a finite upper bound when possible.
    while (!Work.IsEmpty())
    {
        if (Cancelled()) return;
        FDomain D=Work.Pop(EAllowShrinking::No);
        if (D.Lower2>=Best || D.Lower2>=Unresolved) continue;
        ++Features.NearestPatchPairs;
        FPairFeature Hit;
        if (!ClosestPair(D.Side[0].P,D.Side[1].P,Hit.PointA,Hit.PointB))
        { Unresolved=FMath::Min(Unresolved,D.Lower2); continue; }
        const double Distance=FVector::Dist(Hit.PointA,Hit.PointB);
        if (Distance+Tolerance>=FMath::Sqrt(Best) || Distance>=FMath::Sqrt(Unresolved)) continue;
        const int32 Render[2]={Faces[D.Faces.X].RenderTriangle,Faces[D.Faces.Y].RenderTriangle};
        const TConstArrayView<FVector> Region[2]={D.Side[0].Rest,D.Side[1].Rest};
        FVector Center[2]; double Radius[2]={},Longest=0.; int Split=0,Edge=0;
        for (int S=0;S<2;++S)
        {
            const auto& T=D.Side[S];
            Center[S]=(T.Rest[0]+T.Rest[1]+T.Rest[2])/3.;
            for (int K=0;K<3;++K)
            {
                const int J=(K+1)%3;
                Radius[S]=FMath::Max(Radius[S],FVector::Dist(T.Rest[K],Center[S]));
                const double L=FMath::Max(FVector::Dist(T.Rest[K],T.Rest[J]),FVector::Dist(T.P[K],T.P[J]));
                if (L>Longest) { Longest=L; Split=S; Edge=K; }
            }
        }
        // A material subtriangle is determined by the actual split sequence.
        // Different poses can choose different longest edges: compare every
        // reference corner before borrowing this bound. Never cache AtClosest.
        uint32 Hash=GetTypeHash(D.Faces);
        for (const auto& Patch:D.Side)
            for (const auto& V:Patch.Rest) Hash=HashCombineFast(Hash,GetTypeHash(V));
        auto* Stored=MaterialBounds.Find(Hash);
        EReferenceFold Reason;
        if (Stored && Stored->Faces==D.Faces &&
            !FMemory::Memcmp(Stored->Rest[0],D.Side[0].Rest,sizeof(Stored->Rest[0])) &&
            !FMemory::Memcmp(Stored->Rest[1],D.Side[1].Rest,sizeof(Stored->Rest[1])))
        {
            Reason=Stored->Reason;
            ++Features.ReusedMaterialBounds;
        }
        else
        {
            FReferenceFoldInterval Proof;
            Reason=ReferenceFolds->BoundImpl(Render,Region,Center,Radius,Proof,Cancelled,&Nearby);
            if (Cancelled()) return;
            if (!Stored && MaterialBounds.Num()<FMath::Min(2048,Faces.Num())) Stored=&MaterialBounds.Add(Hash);
            if (Stored)
            {
                Stored->Faces=D.Faces;
                Stored->Reason=Reason;
                for (int S=0; S<2; ++S)
                    FMemory::Memcpy(Stored->Rest[S],D.Side[S].Rest,sizeof(Stored->Rest[S]));
            }
        }
        if (Reason==EReferenceFold::Accepted) continue;
        if (Reason==EReferenceFold::Chord || Reason==EReferenceFold::MissingShape)
        { Take(D.Faces,Hit); continue; }
        // Only these two pointwise reasons can admit the nearest witness.
        // A path decision is still required for the whole patch above.
        FVector AtClosest[2];
        for (int S=0;S<2;++S)
        {
            const auto& T=D.Side[S];
            const auto W=Barycentric(T.P[0],T.P[1],T.P[2],S?Hit.PointB:Hit.PointA);
            AtClosest[S]=T.Rest[0]*W.X+T.Rest[1]*W.Y+T.Rest[2]*W.Z;
        }
        ++Features.PointChordChecks;
        if (ReferenceFolds->ChordOrMissingShape(Render,AtClosest))
        { Take(D.Faces,Hit); continue; }
        if (Longest<=Tolerance)
        { Unresolved=FMath::Min(Unresolved,Distance*Distance); continue; }
        const int End=(Edge+1)%3;
        const auto& T=D.Side[Split];
        const FVector Mid=(T.P[Edge]+T.P[End])*.5,RestMid=(T.Rest[Edge]+T.Rest[End])*.5;
        if (Mid==T.P[Edge] || Mid==T.P[End])
        { Unresolved=FMath::Min(Unresolved,Distance*Distance); continue; }
        FDomain Other=D;
        D.Side[Split].P[End]=Other.Side[Split].P[Edge]=Mid;
        D.Side[Split].Rest[End]=Other.Side[Split].Rest[Edge]=RestMid;
        // Resolve the nearer child first. Sibling bounds survive on the stack, keeping
        // storage proportional to refinement depth even along a long equal-distance boundary.
        const double L=Gap2(D.Side[0].Bounds(),D.Side[1].Bounds()),R=Gap2(Other.Side[0].Bounds(),Other.Side[1].Bounds());
        if (L<R) Swap(D,Other);
        Push(MoveTemp(D)); Push(MoveTemp(Other));
    }
    Features.ReusedPaths+=Nearby.Reused;
    if (Unresolved<MAX_dbl && FMath::Sqrt(Unresolved)+Tolerance<FMath::Sqrt(Best))
    { Features.NearestComplete=false; Features.Nearest.Reset(); }
    if (Features.Nearest) NearestHint={Features.Nearest->A,Features.Nearest->B};
}
bool FFaceRefit::Prepare(TConstArrayView<FFace> Faces, const TArray<FVector3f>& Positions, double Tol,
    TFunctionRef<bool()> Cancelled,TConstArrayView<int32> SpatialOrder)
{
    OpenFaces={};
    EdgeAllowance=MAX_dbl;
    Order=SpatialOrder;
    Nodes.Reset();
    Boxes.SetNumUninitialized(Faces.Num());
    Normals.SetNumUninitialized(Faces.Num());
    PositionCount = Positions.Num();
    DegenerateFaces = 0;
    for (int32 I = 0; I < Faces.Num(); ++I)
    {
        if ((I & 255) == 0 && Cancelled()) return false;
        RefitFace(Faces[I], Positions, Tol, Boxes[I], Normals[I],&EdgeAllowance);
        if (!Boxes[I].IsValid) ++DegenerateFaces;
    }
    if (DegenerateFaces || Order.Num()!=Faces.Num() || Order.IsEmpty()) return true;
    const int32 Base=FMath::DivideAndRoundUp(Order.Num(),LeafSize);
    Nodes.SetNumUninitialized(2*Base);
    for (int32 Leaf=0;Leaf<Base;++Leaf)
    {
        if (!(Leaf&63) && Cancelled()) return false;
        const int32 First=Leaf*LeafSize,Last=FMath::Min(First+LeafSize,Order.Num());
        FBox Box=Boxes[Order[First]];
        for (int32 J=First+1;J<Last;++J) Box+=Boxes[Order[J]];
        Nodes[Base+Leaf]=Box;
    }
    for (int32 I=Base-1;I>0;--I)
    {
        if (!(I&255) && Cancelled()) return false;
        Nodes[I]=Nodes[2*I]+Nodes[2*I+1];
    }
    return true;
}

bool FFaceRefit::PrepareOpen(TConstArrayView<FFace> Faces,const TArray<FVector3f>& Positions,double Tol,
                            TFunctionRef<bool()> Cancelled,TConstArrayView<int32> SpatialOrder,double EdgeChange)
{
    if (Faces.IsEmpty() || SpatialOrder.Num()!=Faces.Num() || !(EdgeChange>0.) ||
        !FMath::IsFinite(EdgeChange) || !(Tol>0.) || !FMath::IsFinite(Tol)) return false;
    // Let E be the longest edge. If every edge moves by at most r
    // under pair centering, the cross product changes by <= 2Er+r²
    // and the degeneracy threshold by <= Tol*r. |N| > E(Tol+4r)
    // implies E > Tol+4r and strictly covers both changes. Enclose
    // roundoff as well. Any uncertain triangle needs the full refit.
    const int32 Base=FMath::DivideAndRoundUp(Faces.Num(),LeafSize);
    Nodes.SetNumUninitialized(2*Base);
    for (int32 Leaf=0;Leaf<Base;++Leaf)
    {
        if (!(Leaf&31) && Cancelled()) return false;
        FBox Bound(ForceInit);
        const int32 First=Leaf*LeafSize,Past=FMath::Min(First+LeafSize,Faces.Num());
        for (int32 J=First;J<Past;++J)
        {
            const auto T=Triangle(Faces[SpatialOrder[J]],Positions);
            const auto U=T.V[1]-T.V[0],V=T.V[2]-T.V[0];
            const double Edge2=FMath::Max3(U.SizeSquared(),V.SizeSquared(),(T.V[2]-T.V[1]).SizeSquared());
            const double Slack=512.*std::numeric_limits<double>::epsilon()*
                (1.+U.GetAbsMax()+V.GetAbsMax()+Tol+EdgeChange);
            const double Required=Tol+4.*EdgeChange+Slack;
            if (!(U.Cross(V).SizeSquared()>Edge2*Required*Required)) return false;
            Bound+=T.V[0]; Bound+=T.V[1]; Bound+=T.V[2];
        }
        Nodes[Base+Leaf]=Bound.ExpandBy(Tol);
    }
    for (int32 I=Base-1;I>0;--I)
    {
        if (!(I&255) && Cancelled()) return false;
        Nodes[I]=Nodes[2*I]+Nodes[2*I+1];
    }
    PositionCount=Positions.Num();
    DegenerateFaces=0;
    EdgeAllowance=EdgeChange;
    OpenFaces=Faces;
    Order=SpatialOrder;
    Boxes.Reset();
    Normals.Reset();
    return true;
}

bool FSurface::SeparatedOpenRegionBoxes(const TArray<FVector3f>& Positions, double Tol,
    const FVector3d& Axis, const FFaceRefit* PreparedPrefix, TFunctionRef<bool()> Cancelled) const
{
    // TestPair first requires its two tolerance-expanded world-axis face boxes to intersect.
    // Certify those same boxes on the original pair's centered float input, including coverage.
    if (ClosedCount || ReferenceFolds || (PreparedPrefix && PreparedPrefix->DegenerateFaces)) return false;
    double Upper = -MAX_dbl, Lower = MAX_dbl;
    const FVector3d AbsAxis = Axis.GetAbs();
    for (int32 I = 0; I < Faces.Num(); ++I)
    {
        if ((I & 255) == 0 && Cancelled()) return false;
        FBox Box;
        if (PreparedPrefix && I < PreparedPrefix->Boxes.Num()) Box = PreparedPrefix->Boxes[I];
        else
        {
            FVector3d Normal;
            RefitFace(Faces[I], Positions, Tol, Box, Normal);
        }
        if (!Box.IsValid) return false;
        const bool First = Faces[I].Bone == 0;
        const FVector3d& Positive = First ? Box.Max : Box.Min;
        const FVector3d& Negative = First ? Box.Min : Box.Max;
        const FVector3d Extremum(Axis.X >= 0. ? Positive.X : Negative.X,
            Axis.Y >= 0. ? Positive.Y : Negative.Y, Axis.Z >= 0. ? Positive.Z : Negative.Z);
        const double Projected = Extremum.Dot(Axis);
        const double Error = 8. * std::numeric_limits<double>::epsilon() * FMath::Max(1., Extremum.GetAbs().Dot(AbsAxis));
        if (!FMath::IsFinite(Projected) || !FMath::IsFinite(Error)) return false;
        if (First) Upper = FMath::Max(Upper, Projected + Error);
        else Lower = FMath::Min(Lower, Projected - Error);
        if (Upper >= Lower) return false;
    }
    return Upper > -MAX_dbl && Lower < MAX_dbl && Upper < Lower;
}

// Both halves name the same physical triangles. Share only symmetric exclusions.
// A surviving pair must still go through both directed tests: edge ownership,
// coplanar clipping and reference-fold evidence depend on the argument order.
bool FSurface::CanReuseSelf(const TArray<FVector3f>& P,double Tol,TFunctionRef<bool()> Cancelled) const
{
    const auto& Cache=SelfCache;
    bool Reuse=Cache.Tolerance==Tol && Cache.Base.Num()==P.Num();
    if (Reuse)
    {
        // For each axis the change of any inter-vertex difference is bounded
        // by max(delta)-min(delta). Common translation cancels. Keep all the
        // rotation, skinning, scale and float-center error actually observed.
        FVector Lo(MAX_dbl),Hi(-MAX_dbl);
        for (int32 I=0; I<P.Num(); ++I)
        {
            if ((I&255)==0 && Cancelled()) return false;
            const FVector Delta=FVector(P[I])-FVector(Cache.Base[I]);
            Lo=Lo.ComponentMin(Delta); Hi=Hi.ComponentMax(Delta);
            if ((Hi-Lo).GetMax()>=Cache.Guard) { Reuse=false; break; }
        }
        const double DeltaError=32.*std::numeric_limits<double>::epsilon()*
            FMath::Max(Lo.GetAbsMax(),Hi.GetAbsMax());
        Reuse &= (Hi-Lo).GetMax()+DeltaError<Cache.Guard;
    }
    return Reuse;
}
bool FSurface::PrepareAdjacency(int32 Half,TFunctionRef<bool()> Cancelled)
{
    if (SelfCache.Adjacent.Num()==Half) return true;
    TArray<uint64> Bits;
    Bits.SetNumZeroed(Half);
    for (int32 I=0;I<Half;++I)
    {
        if (!(I&63) && Cancelled()) return false;
        const int32 Begin=I/4*4;
        for (int32 J=I+1;J<FMath::Min(Half,Begin+64);++J)
            if (Neighbors(Order[I],Order[J],true)) Bits[I]|=uint64(1)<<(J-Begin);
    }
    SelfCache.Adjacent=MoveTemp(Bits);
    return true;
}

void FSurface::TestSelf(int32 I,int32 J,const TArray<FVector3f>& Points,const TArray<FBox>& Boxes,
                        const TArray<FVector3d>& Planes,double Tol,int64& Candidates,TArray<FIntPoint>& Directed) const
{
    const int32 A=Order[I],B=Order[J];
    if (!Boxes[A].Intersect(Boxes[B])) return;
    ++Candidates;
    const auto TA=Triangle(Faces[A],Points), TB=Triangle(Faces[B],Points);
    auto Apart=[Tol](const FTriangle3d& T,const FTriangle3d& Plane,const FVector& N)
    {
        const FVector& Origin=Plane.V[0];
        const double D=(T.V[0]-Origin).Dot(N);
        if (!(FMath::Abs(D)>Tol)) return false;
        const double Sign=D>0. ? 1. : -1.;
        const double E=Sign*(T.V[1]-Origin).Dot(N);
        if (!(E>Tol)) return false;
        const double F=Sign*(T.V[2]-Origin).Dot(N);
        return F>Tol;
    };
    if (Apart(TA,TB,Planes[B]) || Apart(TB,TA,Planes[A])) return;
    const int32 Half=Faces.Num()/2;
    Directed.Add({I,Half+J});
    Directed.Add({J,Half+I});
}

bool FSurface::PrepareSelfTimes(FSelfTime (&Times)[4],TFunctionRef<bool()> Cancelled,int64& NodesVisited)
{
    const int32 Half=Faces.Num()/2;
    if (!SelfCache.Mirrored || Half<64) return false;
    for (const auto& T:Times)
        if (!T.Refit || !T.Positions || T.Refit->Boxes.Num()!=Half || T.Refit->Normals.Num()!=Half ||
            T.Refit->DegenerateFaces || T.Refit->PositionCount!=T.Positions->Num()) return false;
    if (!PrepareAdjacency(Half,Cancelled)) return false;

    // A lane represents a time, never another triangle. For any true
    // overlap max(A)>=min(B), and applying the same monotone conversion
    // to both sides preserves >=, including ties. These packed endpoints
    // only select candidates: TestSelf checks the original double boxes.
    struct alignas(16) FBounds { float Low[3][4],High[3][4]; };
    struct FLayer { int32 Offset,Count; };
    TArray<FLayer,TInlineAllocator<16>> Layers;
    int32 Size=0;
    for (int32 N=Half;N>1;N=FMath::DivideAndRoundUp(N,4))
    {
        Layers.Add({Size,N});
        Size+=N;
    }
    TArray<FBounds> Tree;
    Tree.SetNumUninitialized(Size);
    for (int I=0;I<Half;++I)
    {
        if (!(I&255) && Cancelled()) return false;
        auto& Bounds=Tree[I];
        const int32 FaceId=Order[I];
        for (int T=0;T<4;++T)
        {
            const auto& Box=Times[T].Refit->Boxes[FaceId];
            for (int K=0;K<3;++K)
            {
                if (!(Box.Min[K]>=-MAX_flt && Box.Max[K]<=MAX_flt)) return false;
                Bounds.Low[K][T]=float(Box.Min[K]);
                Bounds.High[K][T]=float(Box.Max[K]);
            }
        }
    }
    for (int L=1;L<Layers.Num();++L)
    {
        const auto Here=Layers[L], Child=Layers[L-1];
        for (int I=0;I<Here.Count;++I)
        {
            if (!(I&255) && Cancelled()) return false;
            auto& Box=Tree[Here.Offset+I];
            const FBounds* First=&Tree[Child.Offset+4*I];
            const int Count=FMath::Min(4,Child.Count-4*I);
            for (int K=0;K<3;++K)
            {
                auto Lo=VectorLoad(First->Low[K]),Hi=VectorLoad(First->High[K]);
                for (int J=1;J<Count;++J)
                {
                    Lo=VectorMin(Lo,VectorLoad(First[J].Low[K]));
                    Hi=VectorMax(Hi,VectorLoad(First[J].High[K]));
                }
                VectorStore(Lo,Box.Low[K]);
                VectorStore(Hi,Box.High[K]);
            }
        }
    }
    const auto Join=[&](auto&& Self,int Level,int A,int B,uint32 Active)->bool
    {
        if (!(++NodesVisited&127) && Cancelled()) return false;
        const auto Layer=Layers[Level];
        const int PastX=FMath::Min(Layer.Count,A+4),PastY=FMath::Min(Layer.Count,B+4);
        for (int X=A;X<PastX;++X)
        {
            const auto& L=Tree[Layer.Offset+X];
            const bool Near=!Level && B-A<64;
            const uint64 Skip=Near ? SelfCache.Adjacent[X]>>(B-A) : 0;
            for (int Y=A==B ? X+int(!Level) : B; Y<PastY; ++Y)
            {
                if (Skip & (uint64(1)<<(Y-B))) continue;
                uint32 Mask=Active;
                if (X!=Y)
                {
                    const auto& R=Tree[Layer.Offset+Y];
                    auto Axis=[&](int K) {
                        return VectorBitwiseAnd(VectorCompareGE(VectorLoad(L.High[K]),VectorLoad(R.Low[K])),
                                                VectorCompareLE(VectorLoad(L.Low[K]),VectorLoad(R.High[K])));
                    };
                    Mask&=uint32(VectorMaskBits(VectorBitwiseAnd(Axis(0),VectorBitwiseAnd(Axis(1),Axis(2)))));
                    if (!Mask) continue;
                }
                if (Level)
                {
                    if (!Self(Self,Level-1,4*X,4*Y,Mask)) return false;
                    continue;
                }
                if (!Near && Neighbors(Order[X],Order[Y],true)) continue;
                while (Mask)
                {
                    auto& T=Times[FMath::CountTrailingZeros(Mask)];
                    Mask&=Mask-1;
                    TestSelf(X,Y,*T.Positions,T.Refit->Boxes,T.Refit->Normals,T.Tolerance,T.Candidates,T.Directed);
                    if (T.Directed.Num()>int64(Half)*8) return false;
                }
            }
        }
        return true;
    };
    if (!Join(Join,Layers.Num()-1,0,0,15u)) return false;
    for (auto& T:Times)
    {
        if (Cancelled()) return false;
        OrderPairs(T.Directed);
    }
    for (auto& T:Times) T.Ready=true;
    return true;
}

bool FSurface::SelfCandidates(const TArray<FVector3f>& P, double Tol, TFunctionRef<bool()> Cancelled,
    FSample& Out, TArray<FIntPoint>& Directed,bool Reuse,bool Packets)
{
    const int32 Half=Faces.Num()/2;
    auto& Cache=SelfCache;
    auto Test=[&](int32 I,int32 J)
    {
        TestSelf(I,J,P,FaceBoxes,Normals,Tol,Out.CandidatePairs,Directed);
    };
    if (Reuse)
    {
        ++Out.ReusedSelfLists;
        for (int32 K=0; K<Cache.Pairs.Num(); ++K)
        {
            if ((K&255)==0 && (Cancelled() || Directed.Num()>int64(Half)*8)) return false;
            const auto Pair=Cache.Pairs[K];
            Test(Pair.X,Pair.Y);
        }
    }
    else if (Packets)
    {
        // Four children of a Morton node occupy four consecutive lanes.
        // The scalar face predicate, exact topology, both directed narrow
        // tests and their witness order remain shared with the other paths.
        constexpr int32 Width=4;
        constexpr int32 Blocks=64/Width;
        if (!PrepareAdjacency(Half,Cancelled)) return false;
        struct FLayer { int32 Offset,Items; };
        TArray<FLayer,TInlineAllocator<16>> Layers;
        int32 Total=0;
        for (int32 Items=Half; Items>1; Items=FMath::DivideAndRoundUp(Items,Width))
        {
            Layers.Add({Total,Items});
            Total+=FMath::DivideAndRoundUp(Items,Width);
        }
        auto& Nodes=Cache.Packets;
        Nodes.SetNumUninitialized(Total,EAllowShrinking::No);
        // A node of level one covers sixteen Morton faces. Union all actual
        // vertex displacements in that node. For an omitted face pair, at
        // least one axis used to have clearance >= Padding. The span of the
        // union bounds any loss of that clearance, cancelling translation.
        TArray<FBox> Motion;
        const bool HaveList=Cache.Tolerance==Tol && Cache.Base.Num()==P.Num();
        const int32 FirstBlock=Layers[1].Offset;
        if (HaveList) Motion.SetNumUninitialized(Total-FirstBlock);
        for (int32 Level=0; Level<Layers.Num(); ++Level)
        {
            const auto& Layer=Layers[Level];
            const int32 End=FMath::DivideAndRoundUp(Layer.Items,Width)*Width;
            for (int32 I=0; I<End; ++I)
            {
                if ((I&255)==0 && Cancelled()) return false;
                auto& Node=Nodes[Layer.Offset+I/Width];
                const int32 Lane=I%Width;
                if (HaveList && I<Layer.Items && Level>0)
                {
                    FBox& Span=Motion[Layer.Offset-FirstBlock+I/Width];
                    if (!Lane) Span.Init();
                    if (Level==1)
                    {
                        for (int32 J=I*Width;J<FMath::Min((I+1)*Width,Half);++J)
                        {
                            const auto& V=Faces[Order[J]].Vertices;
                            for (int32 K:{V.X,V.Y,V.Z}) Span+=FVector(P[K])-FVector(Cache.Base[K]);
                        }
                    }
                    else Span+=Motion[Layers[Level-1].Offset-FirstBlock+I];
                }
                if (I>=Layer.Items)
                {
                    for (int32 K=0; K<3; ++K) { Node.Low[K][Lane]=MAX_dbl; Node.High[K][Lane]=-MAX_dbl; }
                }
                else if (Level==0)
                {
                    const auto& Bound=FaceBoxes[Order[I]];
                    if (!Bound.IsValid) return false;
                    for (int32 K=0; K<3; ++K) { Node.Low[K][Lane]=Bound.Min[K]; Node.High[K][Lane]=Bound.Max[K]; }
                }
                else
                {
                    const auto& Child=Nodes[Layers[Level-1].Offset+I];
                    for (int32 K=0; K<3; ++K)
                    {
                        const double* Lo=Child.Low[K];
                        const double* Hi=Child.High[K];
                        Node.Low[K][Lane]=FMath::Min(FMath::Min(Lo[0],Lo[1]),FMath::Min(Lo[2],Lo[3]));
                        Node.High[K][Lane]=FMath::Max(FMath::Max(Hi[0],Hi[1]),FMath::Max(Hi[2],Hi[3]));
                    }
                }
            }
        }
        const auto& Root=Nodes.Last();
        double Scale=1.+Cache.Padding;
        for (int32 I=0;I<Layers.Last().Items;++I)
            for (int32 K=0;K<3;++K)
                Scale=FMath::Max(Scale,FMath::Max(FMath::Abs(Root.Low[K][I]),FMath::Abs(Root.High[K][I])));
        const double Roundoff=128.*std::numeric_limits<double>::epsilon()*Scale;
        const double Guard=Cache.Guard-Roundoff;
        auto RelativeSpan=[&](int32 A,int32 B)
        {
            const auto& X=Motion[A];
            const auto& Y=Motion[B];
            return (X.Max.ComponentMax(Y.Max)-X.Min.ComponentMin(Y.Min)).GetMax();
        };
        auto Certified=[&](int32 A,int32 B) { return RelativeSpan(A,B)<Guard; };
        const int32 BlockCount=FMath::DivideAndRoundUp(Layers[1].Items,Width);
        int32 Valid=0;
        if (HaveList)
            for (int32 I=0;I<BlockCount;++I) Valid+=int32(Certified(I,I));
        const bool Local=2*Valid>BlockCount;
        if (Local)
        {
            // Membership and both directed tests are still decided at this
            // pose. A certified ancestor implies certified block descendants.
            for (int32 I=0;I<Cache.Pairs.Num();++I)
            {
                if (!(I&255) && (Cancelled() || Directed.Num()>int64(Half)*8)) return false;
                const auto Pair=Cache.Pairs[I];
                const double Span=RelativeSpan(Pair.X/(Width*Width),Pair.Y/(Width*Width));
                if (Span<Guard) Test(Pair.X,Pair.Y);
            }
        }
        // When the local certificate expires, refresh it during the required
        // traversal. A dense list exceeding the mesh-relative cap falls back
        // to ordinary packets, with no partial certificate left on cancel.
        bool Record=HaveList && !Local && Cache.Padding>Roundoff;
        if (Record)
        {
            Cache.Tolerance=-1.;
            Cache.Pairs.Reset();
            Cache.Guard=Cache.Padding-Roundoff;
        }
        int32 Visits=0;
        auto Join=[&](auto&& Self,int32 Level,int32 A,int32 B)->bool
        {
            if ((++Visits&127)==0 && (Cancelled() || Directed.Num()>int64(Half)*8)) return false;
            const auto& Layer=Layers[Level];
            if (Local && Level && Certified(Layer.Offset-FirstBlock+A,Layer.Offset-FirstBlock+B))
            {
                ++Out.ReusedSelfBlocks;
                return true;
            }
            const auto& L=Nodes[Layer.Offset+A];
            const auto& R=Nodes[Layer.Offset+B];
            const int32 Count=FMath::Min(Width,Layer.Items-Width*A);
            const double Pad=Record ? Cache.Padding : 0.;
            for (int32 I=0; I<Count; ++I)
            {
                const int32 X=Width*A+I;
                uint32 Mask=(A==B ? 0xfu<<(I+int32(Level==0)) : 0xfu)&0xfu;
                if (!Level && B-A<Blocks) Mask&=~uint32(Cache.Adjacent[X]>>(Width*(B-A)));
                if (!Mask) continue;
                // Inclusive comparisons, no float narrowing or displacement
                // approximation. An empty lane has inverted interval bounds.
                auto Axis=[&](int32 K) {
                    return VectorBitwiseAnd(VectorCompareGE(VectorSetFloat1(L.High[K][I]+Pad),VectorLoad(R.Low[K])),
                                            VectorCompareLE(VectorSetFloat1(L.Low[K][I]-Pad),VectorLoad(R.High[K])));
                };
                Mask&=uint32(VectorMaskBits(VectorBitwiseAnd(Axis(0),VectorBitwiseAnd(Axis(1),Axis(2)))));
                while (Mask)
                {
                    const int32 Y=Width*B+int32(FMath::CountTrailingZeros(Mask));
                    Mask&=Mask-1;
                    if (Level)
                    {
                        if (!Self(Self,Level-1,X,Y)) return false;
                    }
                    else if (B-A<Blocks || !Neighbors(Order[X],Order[Y],true))
                    {
                        if (Record)
                        {
                            if (Cache.Pairs.Num()<int64(Half)*8) Cache.Pairs.Add({X,Y});
                            else { Record=false; Cache.Pairs.Reset(); }
                        }
                        Test(X,Y);
                    }
                }
            }
            return true;
        };
        if (!Join(Join,Layers.Num()-1,0,0)) return false;
        if (Record) { Cache.Base=P; Cache.Tolerance=Tol; }
    }
    else
    {
        Cache.TriedEnvelope=true;
        // A turn of just one branch invalidates the whole-patch displacement
        // bound. The very same certificate still applies to any pair of
        // subtrees, in the original centered float coordinates. An omitted
        // non-neighbour was separated by Padding along at least one axis.
        // Bounds on the union of both sets of vertex deltas include every
        // change of an inter-vertex difference and cancel shared translation.
        TArray<FBox> Motion;
        const int32 End=LeafBase+(Half+FacesPerLeaf-1)/FacesPerLeaf;
        bool Local=false;
        double Guard=0.;
        auto Certified=[&](int32 A,int32 B) {
            const auto& X=Motion[A];
            const auto& Y=Motion[B];
            return (X.Max.ComponentMax(Y.Max)-X.Min.ComponentMin(Y.Min)).GetMax()<Guard;
        };
        if (!Out.DegenerateFaces && Cache.Tolerance==Tol && Cache.Base.Num()==P.Num() && Half>FacesPerLeaf)
        {
            Motion.SetNumUninitialized(End);
            const double Roundoff=64.*std::numeric_limits<double>::epsilon()*
                FMath::Max(1.,NodeBoxes[1].GetExtent().GetMax()+NodeBoxes[1].GetCenter().GetAbsMax());
            Guard=Cache.Guard-Roundoff;
            int32 Valid=0;
            for (int32 N=LeafBase; N<End; ++N)
            {
                if ((N&63)==0 && Cancelled()) return false;
                auto& Box=Motion[N];
                Box.Init();
                int32 First=(N-LeafBase)*FacesPerLeaf;
                for (int32 K=First; K<FMath::Min(First+FacesPerLeaf,Half); ++K)
                {
                    const auto& V=Faces[Order[K]].Vertices;
                    for (int32 J : {V.X,V.Y,V.Z}) Box+=FVector(P[J])-FVector(Cache.Base[J]);
                }
                Valid+=int32(Certified(N,N));
            }
            // If most leaves moved, regenerating the list is cheaper. This
            // only selects a traversal, never changes the pair predicate.
            Local=2*Valid>End-LeafBase;
            if (Local)
            {
                int32 Past=End;
                for (int32 First=LeafBase/2; First>0; First/=2)
                {
                    const int32 Parents=(Past+1)/2;
                    for (int32 N=First; N<Parents; ++N)
                        Motion[N]=2*N+1<Past ? Motion[2*N]+Motion[2*N+1] : Motion[2*N];
                    Past=Parents;
                }
                // A certified parent implies certified descendants. Process
                // the recorded leaf pairs once here; Visit descends all
                // non-certified branches to the original exact test.
                for (int32 K=0; K<Cache.Pairs.Num(); ++K)
                {
                    if ((K&255)==0 && (Cancelled() || Directed.Num()>int64(Half)*8)) return false;
                    const auto Pair=Cache.Pairs[K];
                    if (Certified(LeafBase+Pair.X/FacesPerLeaf,LeafBase+Pair.Y/FacesPerLeaf)) Test(Pair.X,Pair.Y);
                }
            }
        }
        if (!Local)
        {
            Cache.Tolerance=-1.;
            Cache.Pairs.Reset();
        }
        bool Record=!Local && Out.DegenerateFaces==0;
        // The envelope only determines when to rebuild, never the tolerance
        // of a pair test. Its storage is bounded linearly in the actual mesh.
        const double Padding=Cache.Padding;
        const double Roundoff=64.*std::numeric_limits<double>::epsilon()*
            FMath::Max(1.,NodeBoxes[1].GetExtent().GetMax()+NodeBoxes[1].GetCenter().GetAbsMax()+Padding);
        if (!Local) Cache.Guard=Padding-Roundoff;
        Record &= Cache.Guard>0.;
        int32 Visits=0;
        auto Visit=[&](auto&& Self,int32 A,int32 B)->bool
        {
            if ((++Visits&63)==0 && (Cancelled() || Directed.Num()>int64(Half)*8)) return false;
            if (!(RegionMasks[A]&1) || !(RegionMasks[B]&1) || !NodeBoxes[A].IsValid || !NodeBoxes[B].IsValid) return true;
            if (A!=B && !NodeBoxes[A].ExpandBy(Record?Padding:0.).Intersect(NodeBoxes[B])) return true;
            if (Local && Certified(A,B)) { ++Out.ReusedSelfBlocks; return true; }
            if (A==B && A<LeafBase)
                return Self(Self,2*A,2*A) && Self(Self,2*A,2*A+1) && Self(Self,2*A+1,2*A+1);
            if (A<LeafBase && (A<B || B>=LeafBase))
                return Self(Self,2*A,B) && Self(Self,2*A+1,B);
            if (B<LeafBase) return Self(Self,A,2*B) && Self(Self,A,2*B+1);
            const int32 First=(A-LeafBase)*FacesPerLeaf,Second=(B-LeafBase)*FacesPerLeaf;
            for (int32 I=First; I<FMath::Min(First+FacesPerLeaf,Half); ++I)
            {
                const int32 X=Order[I];
                if (!FaceBoxes[X].IsValid) continue;
                const auto Box=FaceBoxes[X].ExpandBy(Record?Padding:0.);
                for (int32 J=A==B?I+1:Second; J<FMath::Min(Second+FacesPerLeaf,Half); ++J)
                {
                    const int32 Y=Order[J];
                    if (!FaceBoxes[Y].IsValid || !Box.Intersect(FaceBoxes[Y]) || Neighbors(X,Y,true)) continue;
                    if (Record)
                    {
                        if (Cache.Pairs.Num()<int64(Half)*8) Cache.Pairs.Add({I,J});
                        else { Record=false; Cache.Pairs.Reset(); }
                    }
                    Test(I,J);
                }
            }
            return true;
        };
        if (!Visit(Visit,1,1)) return false;
        if (Record) { Cache.Base=P; Cache.Tolerance=Tol; }
    }
    OrderPairs(Directed);
    return !Cancelled();
}
void FSurface::OrderPairs(TArray<FIntPoint>& Directed)
{
    // Visit alternates the high bits of leaf A and B, then enumerates
    // the local face indices I and J. Restore precisely that directed order.
    auto Rank=[](FIntPoint Pair)
    {
        auto Spread=[](uint64 V)
        {
            V=(V|(V<<16))&0x0000ffff0000ffffull;
            V=(V|(V<<8))&0x00ff00ff00ff00ffull;
            V=(V|(V<<4))&0x0f0f0f0f0f0f0f0full;
            V=(V|(V<<2))&0x3333333333333333ull;
            return (V|(V<<1))&0x5555555555555555ull;
        };
        return ((2*Spread(Pair.X/FacesPerLeaf)+Spread(Pair.Y/FacesPerLeaf))*FacesPerLeaf+Pair.X%FacesPerLeaf)
            *FacesPerLeaf+Pair.Y%FacesPerLeaf;
    };
    if (Directed.Num()<16 || Directed.Num()>65536)
    {
        Directed.Sort([&](FIntPoint A,FIntPoint B) { return Rank(A)<Rank(B); });
        return;
    }
    // A leaf visit has a unique rank. Compute the interleaved bits once,
    // rather than twice for each comparison in a dense directed list.
    struct FOrderedPair { uint64 Key; FIntPoint Indices; };
    TArray<FOrderedPair,TInlineAllocator<64>> Keys;
    Keys.Reserve(Directed.Num());
    for (const auto& IJ : Directed) Keys.Add({Rank(IJ),IJ});
    Keys.Sort([](const FOrderedPair& A,const FOrderedPair& B) { return A.Key<B.Key; });
    for (int32 I=0;I<Keys.Num();++I) Directed[I]=Keys[I].Indices;
}

bool FSurface::SeparatedOpenPredicate(const TArray<FVector3f>& Left,const FFaceRefit& A,const FSecondRegion& B,
                                     double Tol,TFunctionRef<bool()> Cancelled) const
{
    if (ClosedCount || ReferenceFolds || SelfCache.Mirrored || A.DegenerateFaces || B.Faces.DegenerateFaces ||
        Left.Num()!=A.PositionCount || !(Tol>0.) || !FMath::IsFinite(Tol)) return false;
    // Null output asks for an emptiness proof. Stop on the first
    // possible pair and leave all measurement state untouched.
    return OpenCandidates(Left,A,B,Tol,true,nullptr,Cancelled);
}

bool FSurface::OpenCandidates(const TArray<FVector3f>& P,const FFaceRefit& A,const FSecondRegion& B,
                             double Tol,bool SkipShared,TArray<FIntPoint>* Pairs,TFunctionRef<bool()> Cancelled) const
{
    const FFaceRefit& Right=B.Faces;
    const int32 Split=A.Order.Num();
    if (A.Nodes.IsEmpty() || Right.Nodes.IsEmpty() || Split+Right.Order.Num()!=Faces.Num() ||
        A.PositionCount>P.Num() ||
        Right.PositionCount!=B.Positions.Num() || B.Positions.IsEmpty() || Ordinal.Num()!=Faces.Num()) return false;
    // The two centering passes bound the change for all ordinary points.
    // Only duplicate IDs can take a different source point in the pair.
    // All actual face tests still use the exact pair-centered float data.
    FVector Lo=B.CenterShift-FVector(B.CenterError),Hi=B.CenterShift+FVector(B.CenterError);
    for (int32 I=0;I<B.Aliases.Num();++I)
    {
        if (!(I&255) && Cancelled()) return false;
        const auto Alias=B.Aliases[I];
        if (!P.IsValidIndex(Alias.Y) || !B.Positions.IsValidIndex(Alias.X)) return false;
        const FVector Delta=FVector(P[Alias.Y])-FVector(B.Positions[Alias.X]);
        Lo=Lo.ComponentMin(Delta);
        Hi=Hi.ComponentMax(Delta);
    }
    const double Pad=128.*std::numeric_limits<double>::epsilon()*
        (1.+Lo.GetAbsMax()+Hi.GetAbsMax()+Right.Nodes[1].Min.GetAbsMax()+Right.Nodes[1].Max.GetAbsMax());
    Lo-=FVector(Pad);
    Hi+=FVector(Pad);
    // Edge perturbations are differences of two such changes. If we
    // cannot certify non-degeneracy, count all faces in the original frame.
    if (!((Hi-Lo).Size()<Right.EdgeAllowance)) return false;
    auto Overlaps=[&](const FBox& X,const FBox& Y)
    {
        return X.Intersect(FBox(Y.Min+Lo,Y.Max+Hi));
    };
    auto Box=[&](const FFaceRefit& Region,TConstArrayView<FVector3f> Points,int32 Id)
    {
        if (Region.OpenFaces.IsEmpty()) return Region.Boxes[Id];
        const auto& V=Region.OpenFaces[Id].Vertices;
        const FVector P0(Points[V.X]);
        FBox Result(P0,P0);
        Result+=FVector(Points[V.Y]);
        Result+=FVector(Points[V.Z]);
        return Result.ExpandBy(Tol);
    };
    const int32 LeftBase=A.Nodes.Num()/2,RightBase=Right.Nodes.Num()/2;
    constexpr int32 Stride=FFaceRefit::LeafSize;
    const int64 Limit=FMath::Min<int64>(65536,int64(Faces.Num())*8);
    int32 Visits=0;
    auto Visit=[&](auto&& Self,int32 I,int32 J)->bool
    {
        if (!(++Visits&63) && Cancelled()) return false;
        const FBox& L=A.Nodes[I];
        const FBox& R=Right.Nodes[J];
        if (!Overlaps(L,R)) return true;
        if (I<LeftBase && (J>=RightBase || L.GetSize().SizeSquared()>=R.GetSize().SizeSquared()))
            return Self(Self,2*I,J) && Self(Self,2*I+1,J);
        if (J<RightBase) return Self(Self,I,2*J) && Self(Self,I,2*J+1);
        const int32 First=(I-LeftBase)*Stride,Second=(J-RightBase)*Stride;
        for (int32 K=First;K<FMath::Min(First+Stride,A.Order.Num());++K)
        {
            const int32 X=A.Order[K];
            const FBox BX=Box(A,P,X);
            if (!Overlaps(BX,R)) continue;
            for (int32 N=Second;N<FMath::Min(Second+Stride,Right.Order.Num());++N)
            {
                const int32 Y=Right.Order[N];
                if (!Overlaps(BX,Box(Right,B.Positions,Y)) || Neighbors(X,Split+Y,SkipShared)) continue;
                if (!Pairs || Pairs->Num()>=Limit) return false;
                Pairs->Add({Ordinal[X],Ordinal[Split+Y]});
            }
        }
        return true;
    };
    if (!Visit(Visit,1,1)) return false;
    if (Pairs) OrderPairs(*Pairs);
    return !Cancelled();
}

bool FSurface::Scan(const TArray<FVector3f>& Positions, double Tol, double VolumeErrorCm3, int32 MaxRefinements,
    TFunctionRef<bool()> Cancelled, FSample& Out,bool bRegionPairsOnly,FPairFeatures* Features,const FFaceRefit* PreparedPrefix,
    const FSecondRegion* PreparedOther,const FSelfTime* SharedTime)
{
    if (Cancelled()) return false;
    const double RefitStart = FPlatformTime::Seconds();
    TBitArray<> Solid = Closed;
    TSet<int32> DegenerateShells, SeparatedSeams;
    const bool Mirrored=SelfCache.Mirrored && bRegionPairsOnly && Features &&
        Features->SkipSharedVertex && !Features->ReviewLocal && !Features->FindNearest;
    const bool Remember=bRegionPairsOnly && !FaceLeaves.IsEmpty();
    TArray<FIntPoint> Directed;
    bool SharedTree=Remember && !ClosedCount && !SelfCache.Mirrored && Features && !Features->ReviewLocal &&
        !Features->FindNearest && PreparedPrefix && PreparedOther &&
        OpenCandidates(Positions,*PreparedPrefix,*PreparedOther,Tol,Features->SkipSharedVertex,&Directed,Cancelled);
    if (Cancelled()) return false;
    if (PreparedOther) Out.SharedSearchSeconds=FPlatformTime::Seconds()-RefitStart;
    if (SharedTree)
    {
        int32 PreparedPairs=0;
        for (const auto& Pair:Directed)
        {
            if (!(++PreparedPairs&255) && Cancelled())
            {
                RefitTolerance=-1.;
                return false;
            }
            const int32 X=Order[Pair.X],Y=Order[Pair.Y];
            if (PreparedPrefix->OpenFaces.IsEmpty())
            {
                FaceBoxes[X]=PreparedPrefix->Boxes[X];
                Normals[X]=PreparedPrefix->Normals[X];
            }
            else
            {
                RefitFace(Faces[X],Positions,Tol,FaceBoxes[X],Normals[X]);
                if (!FaceBoxes[X].IsValid) { SharedTree=false; RefitTolerance=-1.; break; }
            }
            RefitFace(Faces[Y],Positions,Tol,FaceBoxes[Y],Normals[Y]);
            if (!FaceBoxes[Y].IsValid) { SharedTree=false; RefitTolerance=-1.; break; }
        }
    }
    const bool Partial=!SharedTree && !Mirrored && Remember && RefitTolerance==Tol && RefitPositions.Num()==Positions.Num();
    // Any early exit during the in-place refit forces a full rebuild at the next scan.
    RefitTolerance = -1.;
    const int32 PreparedFaces = PreparedPrefix ? PreparedPrefix->Boxes.Num() : 0;
    if (PreparedFaces && Remember && OpenLeftPrefixFaces == INDEX_NONE)
    {
        int32 Count = 0;
        while (Count < Faces.Num() && Faces[Count].Bone == 0 && !Closed[Shell[Count]])
        {
            if ((Count & 255) == 0 && Cancelled()) return false;
            LastOpenPrefixLeaf = FMath::Max(LastOpenPrefixLeaf, FaceLeaves[Count]);
            ++Count;
        }
        OpenLeftPrefixFaces = Count;
    }
    // Open shells have no welded-seam coverage to check. The prepared face boxes
    // already identify every degenerate face in these exact centered coordinates.
    const int32 CoveredPrefix = PreparedFaces && PreparedFaces == OpenLeftPrefixFaces ? PreparedFaces : 0;
    if (CoveredPrefix)
    {
        Out.DegenerateFaces += PreparedPrefix->DegenerateFaces;
        if (PreparedPrefix->DegenerateFaces)
            Out.FirstDegenerate=PreparedPrefix->Boxes.IndexOfByPredicate([](const FBox& Box){return !Box.IsValid;});
        Out.PreparedCoverageFaces = CoveredPrefix;
    }
    if (SharedTree)
    {
        ++Out.SharedOpen;
        Out.SharedClears+=Directed.IsEmpty();
    }
    else if (PreparedFaces)
    {
        CopyAssignItems(FaceBoxes.GetData(), PreparedPrefix->Boxes.GetData(), PreparedFaces);
        CopyAssignItems(Normals.GetData(), PreparedPrefix->Normals.GetData(), PreparedFaces);
    }
    if(Partial)
    {
        ChangedVertices.Init(false,Positions.Num());
        ChangedNodes.Init(false,2*LeafBase);
        // The pair supplied these left vertices unchanged in their original order.
        // Any right face sharing a left vertex is conservatively refitted as well.
        const int32 CoveredVertices = CoveredPrefix ? PreparedPrefix->PositionCount : 0;
        if (CoveredPrefix)
        {
            ChangedVertices.SetRange(0, CoveredVertices, true);
            ChangedNodes.SetRange(LeafBase, LastOpenPrefixLeaf - LeafBase + 1, true);
        }
        for(int32 J=CoveredVertices;J<Positions.Num();++J)
        {
            if ((J & 255) == 0 && Cancelled()) return false;
            ChangedVertices[J]=Positions[J]!=RefitPositions[J];
        }
    }
    const int32 RefitCount=Mirrored ? Faces.Num()/2 : Faces.Num();
    for (int32 I = SharedTree ? RefitCount : CoveredPrefix; I < RefitCount; ++I)
    {
        if ((I & 255) == 0 && Cancelled()) return false;
        const auto& Verts=Faces[I].Vertices;
        for (int32 V : {Verts.X,Verts.Y,Verts.Z})
            if (Closed[Shell[I]] && Positions[V] != Positions[Topology[V]])
            {
                SeparatedSeams.Add(Shell[I]);
                Solid[Shell[I]] = false;
            }
        if(Partial)
        {
            if(!(ChangedVertices[Verts.X] || ChangedVertices[Verts.Y] || ChangedVertices[Verts.Z]))
            {
                ++Out.ReusedFaceBounds;
                if(!FaceBoxes[I].IsValid)
                {
                    if (Out.FirstDegenerate==INDEX_NONE) Out.FirstDegenerate=I;
                    ++Out.DegenerateFaces;
                    if(Closed[Shell[I]])DegenerateShells.Add(Shell[I]);
                    Solid[Shell[I]]=false;
                }
                continue;
            }
            ChangedNodes[FaceLeaves[I]]=true;
        }
        if (I >= PreparedFaces) RefitFace(Faces[I], Positions, Tol, FaceBoxes[I], Normals[I]);
        if (!FaceBoxes[I].IsValid)
        {
            if (Out.FirstDegenerate==INDEX_NONE) Out.FirstDegenerate=I;
            ++Out.DegenerateFaces;
            if (Closed[Shell[I]]) DegenerateShells.Add(Shell[I]);
            Solid[Shell[I]] = false;
        }
    }
    if (Mirrored)
    {
        Out.DegenerateFaces*=2;
        Out.ReusedFaceBounds+=RefitCount;
    }
    const bool TimeList=Mirrored && SharedTime && SharedTime->Ready && SharedTime->Refit==PreparedPrefix &&
        SharedTime->Tolerance==Tol && CoveredPrefix==RefitCount && !Out.DegenerateFaces;
    const bool ReuseSelf=Mirrored && !TimeList && !Out.DegenerateFaces && CanReuseSelf(Positions,Tol,Cancelled);
    const bool PacketSelf=Mirrored && !TimeList && !ReuseSelf && !Out.DegenerateFaces &&
        SelfCache.TriedEnvelope && RefitCount>=FacesPerLeaf*FacesPerLeaf;
    // A mirrored directed pair has two face IDs but a single posed
    // triangle. Its cached candidate list needs no hierarchy. On a
    // rebuild only the first region participates in SelfCandidates.
    // The general fallback and the exterior nearest-point traversal
    // still require the original two-region tree, including tie order.
    bool CompleteTree=false;
    auto Rebuild=[&](bool Both) {
        if (Both && CompleteTree) return true;
        if (Both && SharedTree)
        {
            // Fully exempt intersections can still require the exact closest
            // exterior pair. Restore the complete original tree and tie order.
            CopyAssignItems(FaceBoxes.GetData(),PreparedPrefix->Boxes.GetData(),PreparedFaces);
            CopyAssignItems(Normals.GetData(),PreparedPrefix->Normals.GetData(),PreparedFaces);
            for (int32 I=PreparedFaces;I<RefitCount;++I)
            {
                if (!(I&255) && Cancelled()) return false;
                RefitFace(Faces[I],Positions,Tol,FaceBoxes[I],Normals[I]);
            }
        }
        if (Both && Mirrored)
        {
            CopyAssignItems(FaceBoxes.GetData()+RefitCount,FaceBoxes.GetData(),RefitCount);
            CopyAssignItems(Normals.GetData()+RefitCount,Normals.GetData(),RefitCount);
        }
        const int32 End=Both ? Order.Num() : RefitCount;
        int32 Past=Both ? LeafBase*2 : LeafBase+(End+FacesPerLeaf-1)/FacesPerLeaf;
        for (int32 I=LeafBase; I<Past; ++I)
        {
            if ((I&255)==0 && Cancelled()) return false;
            auto& Bounds=NodeBoxes[I];
            Bounds.Init();
            const int32 Begin=(I-LeafBase)*FacesPerLeaf;
            for (int32 J=Begin; J<FMath::Min(Begin+FacesPerLeaf,End); ++J)
                Bounds+=FaceBoxes[Order[J]];
        }
        for (int32 First=LeafBase/2; First>0; First/=2)
        {
            const int32 Parents=(Past+1)/2;
            for (int32 I=First; I<Parents; ++I)
            {
                if ((I&255)==0 && Cancelled()) return false;
                NodeBoxes[I]=2*I+1<Past ? NodeBoxes[2*I]+NodeBoxes[2*I+1] : NodeBoxes[2*I];
            }
            Past=Parents;
        }
        CompleteTree=Both;
        return true;
    };
    if(Partial)
    {
        for(int N=LeafBase;N<2*LeafBase;++N)
        {
            if ((N & 255) == 0 && Cancelled()) return false;
            if(!ChangedNodes[N]){++Out.ReusedTreeNodes;continue;}
            auto& Box=NodeBoxes[N];Box.Init();
            const int First=(N-LeafBase)*FacesPerLeaf,Last=FMath::Min(First+FacesPerLeaf,Order.Num());
            for(int J=First;J<Last;++J)Box+=FaceBoxes[Order[J]];
            ChangedNodes[N/2]=true;
        }
        for(int N=LeafBase-1;N>0;--N)
        {
            if ((N & 255) == 0 && Cancelled()) return false;
            if(!ChangedNodes[N]){++Out.ReusedTreeNodes;continue;}
            NodeBoxes[N]=NodeBoxes[2*N]+NodeBoxes[2*N+1];ChangedNodes[N/2]=true;
        }
    }
    else if (!SharedTree && !TimeList && !ReuseSelf && !PacketSelf && !Rebuild(!Mirrored)) return false;
    CompleteTree|=Partial;
    if(Remember && !Mirrored && !SharedTree){RefitPositions=Positions;RefitTolerance=Tol;}
    else RefitTolerance=-1.;

    const double TraversalStart = FPlatformTime::Seconds();
    Out.RefitSeconds = TraversalStart - RefitStart;
    for (int32 S : ShellRoots) if (Solid[S]) ++Out.Volume.Eligible;
    Out.Volume.DegenerateShells = DegenerateShells.Num();
    Out.Volume.SeparatedSeams = SeparatedSeams.Num();
    TArray<TArray<int32>> Cuts;
    FLocalGeometry Local;
    const bool Review=Features && Features->ReviewLocal;
    if ((!bRegionPairsOnly || Review) && Out.Volume.Eligible) Cuts.SetNum(Faces.Num());
    auto RecordCut = [&](int32 I,int32 Other)
    {
        auto& List = Cuts[I];
        if (!List.IsEmpty() && List[0] == INDEX_NONE) return;
        if (List.Num() < MaxVolumeCutsPerFace) List.Add(Other);
        else { List.Reset(); List.Add(INDEX_NONE); ++Out.Volume.SaturatedFaces; }
    };

    TArray<FFoldLine> Lines;
    TArray<FIntPoint> LineFaces;
    TMap<FIntPoint,FVector> AcceptedNearest;
    TSet<uint64> RawCrossedShells;
    const bool TraceFolds=bRegionPairsOnly && Features && UE_LOG_ACTIVE(LogUaiBoneCollisionWitness,Verbose);
    const FFoldEvidence* ClassifiedLine=nullptr;
    double LongestEffective=0.;
    auto EmitCrossing=[&](int32 A,int32 B,const FVector3d& P,const FVector3d& Q,bool Count,uint8 ClippedEnds=0)
    {
        const double Length=FVector3d::Dist(P,Q);
        if (Length<=0.) return;
        Out.Crossings+=int32(Count);
        const auto Center=(P+Q)*.5;
        if (!bRegionPairsOnly || Review) Local.Segments.Add({{A,B},{P,Q},ClippedEnds});
        if (bRegionPairsOnly)
        {
            Out.Witnesses.Add({A,B,Center,Length,false});
            if (ClassifiedLine && Length>LongestEffective)
            {
                LongestEffective=Length;
                Out.Folds.LongestEffectiveLine=MakeShared<FFoldEvidence>(*ClassifiedLine);
            }
            if (Features) Features->Hits.Add({A,B,Center,Center,P,Q,Length});
            return;
        }
        const int32 BA=Faces[A].Bone,BB=Faces[B].Bone;
        const bool First=BA<BB || (BA==BB && Faces[A].RenderTriangle<Faces[B].RenderTriangle);
        FGroup& G=Out.Groups.FindOrAdd({FMath::Min(BA,BB),FMath::Max(BA,BB),int32(EHit::Crossing)});
        G.Sum+=Length; G.Pairs+=int32(Count);
        const auto TA=Triangle(Faces[A],Positions),TB=Triangle(Faces[B],Positions);
        AddBoneScores(A,Barycentric(TA.V[0],TA.V[1],TA.V[2],Center),Length,First?G.BonesA:G.BonesB);
        AddBoneScores(B,Barycentric(TB.V[0],TB.V[1],TB.V[2],Center),Length,First?G.BonesB:G.BonesA);
        if (Length>G.Largest) { G.Largest=Length; G.A=First?A:B; G.B=First?B:A; G.Witness=Center; }
    };
    auto TestPair = [&](int32 A, int32 B,bool Prepared)
    {
        // Keep directed topology and witness IDs, alias only the
        // boxes and plane normals of exactly duplicated triangles.
        const int32 X=A>=RefitCount ? A-RefitCount : A;
        const int32 Y=B>=RefitCount ? B-RefitCount : B;
        // SelfCandidates performed the exact face test on the same vertices.
        // OpenCandidates tested a conservative box for the right side only.
        // Both already tested the same topology in the final pair numbering.
        if ((!Prepared || !Mirrored) && (!FaceBoxes[X].IsValid || !FaceBoxes[Y].IsValid || !FaceBoxes[X].Intersect(FaceBoxes[Y]))) return;
        if (!Prepared && bRegionPairsOnly && (Faces[A].Bone==Faces[B].Bone || (Features && Neighbors(A,B,Features->SkipSharedVertex)))) return;
        if (!Mirrored) ++Out.CandidatePairs;
        const auto TA = Triangle(Faces[A], Positions), TB = Triangle(Faces[B], Positions);
        if ((!bRegionPairsOnly || Review) && Solid[Shell[A]] && Solid[Shell[B]] &&
            PossibleVolumeCut(TA,TB,Faces[A].Vertices,Faces[B].Vertices,Shell[A]==Shell[B],Topology,Out.Volume.SharedVertexOppositeRays))
        {
            RecordCut(A,B);
            RecordCut(B,A);
        }
        const FPlaneSides SA(TA, TB.V[0], Normals[Y], Tol), SB(TB, TA.V[0], Normals[X], Tol);
        if (SA.Separated() || SB.Separated()) return;
        FVector3d Shared[3];
        int32 Common = 0;
        if (!Prepared || !Features->SkipSharedVertex)
            for (int32 I = 0; I < 3; ++I)
                for (int32 J = 0; J < 3; ++J)
                    if (Faces[A].Vertices[I] == Faces[B].Vertices[J]) { Shared[Common++] = TA.V[I]; break; }
        const bool bCoplanar = SA.Zero == 3 && SB.Zero == 3;
        if (!bCoplanar && Common == 2) return; // Two noncoplanar triangle planes meet only on that shared edge.
        if (bCoplanar && Common == 2)
        {
            // A flat triangulation touches only on its shared edge. A folded-back adjacent face can overlap.
            const FVector3d Edge = Shared[1] - Shared[0];
            const FVector3d ToA = TA.Centroid() - Shared[0];
            const FVector3d ToB = TB.Centroid() - Shared[0];
            if (FVector3d::DotProduct(FVector3d::CrossProduct(Edge, ToA), FVector3d::CrossProduct(Edge, ToB)) <= 0)
                return;
        }
        if (Common == 1 && ((SA.Zero == 1 && !SA.Straddles()) || (SB.Zero == 1 && !SB.Straddles()))) return;
        auto OnlyTopology = [&](const FVector3d& P)
        {
            if (Common >= 2) return FMath::PointDistToSegmentSquared(P, Shared[0], Shared[1]) <= Tol * Tol;
            return Common == 1 && FVector3d::DistSquared(P, Shared[0]) <= Tol * Tol;
        };

        const bool bSwap = SB.Zero == 3 && !bCoplanar;
        FIntrTriangle3Triangle3d Hit(bSwap ? TB : TA, bSwap ? TA : TB);
        const bool bHit = FindTriangleHit(Hit,Tol);
        EHit Kind = EHit::Crossing;
        double Measure = 0;
        FVector3d Center(0);
        if (bHit)
        {
            for (int32 I = 0; I < Hit.Quantity; ++I) Center += Hit.Points[I];
            Center /= Hit.Quantity;
        }
        if (bCoplanar)
        {
            FVector3d AreaVector(0);
            for (int32 I = 1; bHit && I + 1 < Hit.Quantity; ++I)
                AreaVector += FVector3d::CrossProduct(Hit.Points[I] - Hit.Points[0], Hit.Points[I+1] - Hit.Points[0]);
            Measure = 0.5 * AreaVector.Size();
            Kind = EHit::Coplanar;
            if (Common == 3)
            {
                Measure = 0.5 * FVector3d::CrossProduct(TA.V[1] - TA.V[0], TA.V[2] - TA.V[0]).Size();
                Center = TA.Centroid();
            }
            if (Measure <= Tol * Tol)
            {
                // The coplanar polygon query may return empty for a point or edge.
                auto BoundaryContact = [&](const FTriangle3d& X, const FTriangle3d& Y)
                {
                    for (const FVector3d& P : X.V)
                        if (!OnlyTopology(P))
                            for (int32 J = 0; J < 3; ++J)
                                if (FMath::PointDistToSegmentSquared(P, Y.V[J], Y.V[(J+1)%3]) <= Tol*Tol) return true;
                    return false;
                };
                if (!BoundaryContact(TA, TB) && !BoundaryContact(TB, TA)) return;
                Measure = 0;
            }
        }
        else
        {
            if (!bHit) return;
            if (Hit.Quantity == 1 && OnlyTopology(Center)) return;
            if (Hit.Quantity == 2)
            {
                const double Length = FVector3d::Distance(Hit.Points[0], Hit.Points[1]);
                // A cut following a triangulation edge can still cross a manifold sheet.
                // Count that segment once, on the lower indexed incident triangle.
                bool bDuplicate = false;
                auto Crosses = [&](int32 FaceId, const FPlaneSides& S,
                    const FVector3d& Origin, const FVector3d& N)
                {
                    if (S.Straddles()) return true;
                    if (S.Zero != 2) return false;
                    const int32 Edge = (S.OffPlane + 1) % 3, Other = Neighbor[FaceId][Edge];
                    if (Other == INDEX_NONE) return false;
                    const int32 U = Faces[FaceId].Vertices[Edge], V = Faces[FaceId].Vertices[(Edge+1)%3];
                    const auto& OtherIds = Faces[Other].Vertices;
                    if ((OtherIds.X!=U && OtherIds.Y!=U && OtherIds.Z!=U) || (OtherIds.X!=V && OtherIds.Y!=V && OtherIds.Z!=V)) return false;
                    for (int32 K = 0; K < 3; ++K)
                    {
                        const int32 Index = Faces[Other].Vertices[K];
                        if (Index == U || Index == V) continue;
                        const double D = FVector3d::DotProduct(FVector3d(Positions[Index]) - Origin, N);
                        const bool bCross = (S.Positive && D < -Tol) || (S.Negative && D > Tol);
                        if (bCross && Other < FaceId) bDuplicate = true;
                        return bCross;
                    }
                    return false;
                };
                if (Length > Tol && Crosses(A, SA, TB.V[0], Normals[Y]) && Crosses(B, SB, TA.V[0], Normals[X]))
                {
                    if (bDuplicate) return;
                    Measure = Length;
                }
                else if (OnlyTopology(Hit.Points[0]) && OnlyTopology(Hit.Points[1])) return;
            }
        }
        if (Measure == 0)
        {
            ++Out.TouchingPairs;
            if(Features && bHit && !OnlyTopology(Center))
                Features->Hits.Add({A,B,Center,Center,Center,Center,0,bCoplanar,false,true});
            return;
        }
        if (Kind==EHit::Crossing)
        {
            if (ReferenceFolds)
            {
                ++Out.Folds.RawPairs;
                Out.Folds.RawCm+=Measure;
                if (bRegionPairsOnly && Out.Volume.Eligible)
                    RawCrossedShells.Add(PairKey(FMath::Min(Shell[A],Shell[B]),FMath::Max(Shell[A],Shell[B])));
                {
                    FFoldLine& L=Lines.AddDefaulted_GetRef();
                    L.Face[0]=Faces[A].RenderTriangle; L.Face[1]=Faces[B].RenderTriangle;
                    for (int E=0; E<2; ++E)
                    {
                        L.End[E]=Hit.Points[E];
                        L.Bary[0][E]=Barycentric(TA.V[0],TA.V[1],TA.V[2],L.End[E]);
                        L.Bary[1][E]=Barycentric(TB.V[0],TB.V[1],TB.V[2],L.End[E]);
                    }
                    LineFaces.Add({A,B});
                    return;
                }
            }
            EmitCrossing(A,B,Hit.Points[0],Hit.Points[1],true);
            return;
        }
        ++Out.CoplanarPairs;
        if (bRegionPairsOnly)
        {
            if(Kind==EHit::Coplanar && Solid[Shell[A]] && Solid[Shell[B]] && Normals[X].Dot(Normals[Y])<-.99999)
            {
                if (Features)
                    Features->Hits.Add({A,B,Center,Center,Center,Center,0,true,false,true});
                return; // exterior faces on opposite sides of a common support plane
            }
            Out.Witnesses.Add({A,B,Center,Measure,Kind==EHit::Coplanar});
            if(Features)
                Features->Hits.Add({A,B,Center,Center,Hit.Quantity ? Hit.Points[0] : Center,
                    Hit.Quantity>1 ? Hit.Points[1] : Center,Measure,Kind==EHit::Coplanar});
            return;
        }
        const int32 BA = Faces[A].Bone, BB = Faces[B].Bone;
        FGroup& G = Out.Groups.FindOrAdd(FIntVector(FMath::Min(BA, BB), FMath::Max(BA, BB), int32(Kind)));
        G.Sum += Measure; ++G.Pairs;
        if (Measure > G.Largest)
        {
            G.Largest = Measure;
            const bool bFirst = BA < BB || (BA == BB && Faces[A].RenderTriangle < Faces[B].RenderTriangle);
            G.A = bFirst ? A : B;
            G.B = bFirst ? B : A;
            G.Witness = Center;
        }
    };

    uint64 NodeVisits = 0;
    auto Visit = [&](auto&& Self, int32 A, int32 B) -> bool
    {
        if ((++NodeVisits & 63) == 0 && Cancelled()) return false;
        if (bRegionPairsOnly && !RegionMasks.IsEmpty() && (RegionMasks[A]|RegionMasks[B])!=3) return true;
        if (!NodeBoxes[A].IsValid || !NodeBoxes[B].IsValid || !NodeBoxes[A].Intersect(NodeBoxes[B])) return true;
        if (A == B && A < LeafBase)
            return Self(Self, 2*A, 2*A) && Self(Self, 2*A, 2*A+1) && Self(Self, 2*A+1, 2*A+1);
        if (A < LeafBase && (A < B || B >= LeafBase))
            return Self(Self, 2*A, B) && Self(Self, 2*A+1, B);
        if (B < LeafBase) return Self(Self, A, 2*B) && Self(Self, A, 2*B+1);
        const int32 BeginA = (A - LeafBase)*FacesPerLeaf, BeginB = (B - LeafBase)*FacesPerLeaf;
        for (int32 I = BeginA; I < FMath::Min(BeginA+FacesPerLeaf, Order.Num()); ++I)
            for (int32 J = A == B ? I+1 : BeginB; J < FMath::Min(BeginB+FacesPerLeaf, Order.Num()); ++J)
                TestPair(Order[I], Order[J],false);
        return true;
    };
    if (SharedTree || TimeList || (Mirrored && SelfCandidates(Positions,Tol,Cancelled,Out,Directed,ReuseSelf,PacketSelf)))
    {
        if (TimeList) Out.CandidatePairs+=SharedTime->Candidates;
        int32 Tested=0;
        const auto& Ordered=TimeList ? SharedTime->Directed : Directed;
        for (const auto& Pair : Ordered)
        {
            if ((++Tested&63)==0 && Cancelled()) return false;
            TestPair(Order[Pair.X],Order[Pair.Y],true);
        }
    }
    else if (Cancelled() || !Rebuild(true) || !Visit(Visit,1,1)) return false;
    if (!Lines.IsEmpty())
    {
        const double FoldStart=FPlatformTime::Seconds();
        for (int I=0; I<Lines.Num(); ++I)
        {
            if ((I & 255) == 0 && Cancelled()) return false;
            const auto& L=Lines[I]; const auto AB=LineFaces[I];
            FFoldEvidence Evidence;
            Evidence.Line=L; Evidence.RawCm=FVector::Dist(L.End[0],L.End[1]);
            if (!ReferenceFolds->Classify(L,Tol,Evidence.ReferenceIntervals,Cancelled)) return false;
            double Fraction=0.;
            for (const auto& R:Evidence.ReferenceIntervals)
                if (R.Reason==EReferenceFold::Accepted) Fraction+=R.To-R.From;
            Evidence.AllowedCm=Evidence.RawCm*FMath::Clamp(Fraction,0.,1.);
            const double Raw=Evidence.RawCm,Allowed=Evidence.AllowedCm;
            if (!bRegionPairsOnly)
            {
                const int A=Faces[AB.X].Bone,B=Faces[AB.Y].Bone;
                auto& G=Out.FoldsByBone.FindOrAdd({FMath::Min(A,B),FMath::Max(A,B)});
                ++G.RawPairs; G.RawCm+=Raw;
                if (Allowed>0.) { ++G.AllowedPairs; G.AllowedCm+=Allowed; }
                if (Allowed>G.Accepted.AllowedCm) G.Accepted=Evidence;
                if (Raw-Allowed>G.Retained.RawCm-G.Retained.AllowedCm) G.Retained=Evidence;
            }
            ClassifiedLine=TraceFolds ? &Evidence : nullptr;
            if (Allowed>0.)
            {
                ++Out.Folds.AllowedPairs; Out.Folds.AllowedCm+=Allowed;
                if (Features && (Features->FindNearest || Features->FindOutsideIfFullyExempt) && Raw==Allowed)
                    AcceptedNearest.Add({FMath::Min(AB.X,AB.Y),FMath::Max(AB.X,AB.Y)},(L.End[0]+L.End[1])*.5);
                if (Features && Allowed<Raw && Raw>Out.Folds.Partial.RawCm) Out.Folds.Partial=Evidence;
                if (Allowed>Out.Folds.Accepted.AllowedCm) Out.Folds.Accepted=Evidence;
                if (!bRegionPairsOnly || Review) Local.FoldCuts.Add({FMath::Min(AB.X,AB.Y),FMath::Max(AB.X,AB.Y)});
                {
                    bool Count = true;
                    bool OnlyUnmapped = true;
                    double Start = -1.;
                    for (int J=0;J<Evidence.ReferenceIntervals.Num();++J)
                    {
                        const auto& R=Evidence.ReferenceIntervals[J];
                        if (R.Reason==EReferenceFold::Accepted) continue;
                        if (Start<0.) Start=R.From;
                        OnlyUnmapped &= R.Reason == EReferenceFold::InvalidCoordinates;
                        if (J+1<Evidence.ReferenceIntervals.Num() && Evidence.ReferenceIntervals[J+1].Reason!=EReferenceFold::Accepted) continue;
                        // Retain the unresolved fold evidence without promoting a boundary remainder
                        // smaller than the original crossing tolerance into a collision constraint.
                        if (!OnlyUnmapped || Raw * (R.To - Start) > Tol)
                        {
                            EmitCrossing(AB.X,AB.Y,FMath::Lerp(L.End[0],L.End[1],Start),FMath::Lerp(L.End[0],L.End[1],R.To),
                                Count,(Start>0.?1:0)|(R.To<1.?2:0));
                            Count = false;
                        }
                        Start = -1.;
                        OnlyUnmapped = true;
                    }
                }
            }
            else EmitCrossing(AB.X,AB.Y,L.End[0],L.End[1],true);
            ClassifiedLine=nullptr;
            if (Raw-Allowed>Out.Folds.Retained.RawCm-Out.Folds.Retained.AllowedCm)
                Out.Folds.Retained=Evidence;
        }
        Out.FoldSeconds=FPlatformTime::Seconds()-FoldStart;
    }
    Out.TraversalSeconds = FPlatformTime::Seconds() - TraversalStart;
    const double VolumeStart = FPlatformTime::Seconds();
    if (bRegionPairsOnly)
    {
        if (Features && Features->Hits.IsEmpty() && (Features->FindNearest ||
            (Features->FindOutsideIfFullyExempt && Out.Folds.AllowedCm>0.)))
        {
            const double NearestStart=FPlatformTime::Seconds();
            if (!Rebuild(true)) return false;
            ClosestRegions(Positions,*Features,AcceptedNearest,Tol,Cancelled);
            Out.Folds.NearestSeconds=FPlatformTime::Seconds()-NearestStart;
            Out.Folds.NearestComplete=Features->NearestComplete;
            Out.Folds.NearestPatchPairs=Features->NearestPatchPairs;
            if (Cancelled()) return false;
            Out.Folds.SearchedBeyondFold=!AcceptedNearest.IsEmpty();
            if (Out.Folds.SearchedBeyondFold && Features->Nearest)
            {
                const auto& N=*Features->Nearest;
                Out.Folds.OutsideNearestCm=FVector::Dist(N.PointA,N.PointB);
                Out.Folds.NearestFaces={Faces[N.A].RenderTriangle,Faces[N.B].RenderTriangle};
            }
        }
        else if (Features && Features->FindNearest && !AcceptedNearest.IsEmpty() && !Features->Hits.IsEmpty())
        {
            // A retained feature elsewhere on the two surfaces already realizes the global lower bound.
            const auto& H=Features->Hits[0];
            Out.Folds.SearchedBeyondFold=true;
            Out.Folds.OutsideNearestCm=0.;
            Out.Folds.NearestFaces={Faces[H.A].RenderTriangle,Faces[H.B].RenderTriangle};
        }
        if (Features && ReferenceFolds && Out.Folds.RawPairs)
        {
            Out.Folds.Index=ReferenceFolds;
            Out.Folds.ReferenceBuildSeconds=ReferenceFolds->BuildSeconds;
            Out.Folds.ClassificationSeconds=Out.FoldSeconds;
            Features->Folds=MakeShared<FFoldTotals>(Out.Folds);
        }
        if(Review && !Local.Segments.IsEmpty())
        {
            if(Out.Volume.Eligible && !MeasureVolume(Positions,Solid,Cuts,VolumeErrorCm3,MaxRefinements,Cancelled,Out.Volume,Local))return false;
            if(!LocalFootprints(Positions,Solid,Local,Tol,Cancelled,Out.LocalEvents))return false;
        }
        if((!Features && !Out.Witnesses.IsEmpty()) || !Out.Volume.Eligible) return true;
        TSet<uint64> IntersectedShells=MoveTemp(RawCrossedShells);
        if(Features) for(const auto& H:Features->Hits)
        {
            const int X=Shell[H.A],Y=Shell[H.B];
            IntersectedShells.Add(PairKey(FMath::Min(X,Y),FMath::Max(X,Y)));
        }
        // Disjoint surfaces can still enclose one another. Test a representative
        // face of each connected component against each closed, oriented shell.
        for(int32 Container:ShellRoots) if(Solid[Container])
        {
            FBox Bounds(ForceInit);TArray<int32> Boundary;
            for(int32 F=0;F<Faces.Num();++F)
            {
                if ((F & 255) == 0 && Cancelled()) return false;
                if(Shell[F]==Container) {Bounds+=FaceBoxes[F];Boundary.Add(F);}
            }
            for(int32 Probe:ShellRoots)
            {
                if(Faces[Probe].Bone==Faces[Container].Bone ||
                    IntersectedShells.Contains(PairKey(FMath::Min(Probe,Container),FMath::Max(Probe,Container)))) continue;
                const auto T=Triangle(Faces[Probe],Positions);
                const FVector3d Point=(T.V[0]+T.V[1]+T.V[2])/3.;
                if(!Bounds.IsInside(Point)) continue;
                double Angle=0.,Nearest=MAX_dbl;int32 NearFace=INDEX_NONE;
                int32 Tested = 0;
                for(int32 F:Boundary)
                {
                    if ((++Tested & 255) == 0 && Cancelled()) return false;
                    const auto Tri=Triangle(Faces[F],Positions);
                    const FVector3d A=Tri.V[0]-Point,B=Tri.V[1]-Point,C=Tri.V[2]-Point;
                    const double LA=A.Size(),LB=B.Size(),LC=C.Size();
                    Angle+=2.*FMath::Atan2(A.Dot(B.Cross(C)),LA*LB*LC+A.Dot(B)*LC+B.Dot(C)*LA+C.Dot(A)*LB);
                    const FVector Closest=FMath::ClosestPointOnTriangleToPoint(Point,Tri.V[0],Tri.V[1],Tri.V[2]);
                    const double D=FVector::DistSquared(Point,Closest);
                    if(D<Nearest) {Nearest=D;NearFace=F;}
                }
                if(NearFace!=INDEX_NONE && Nearest>Tol*Tol && FMath::Abs(Angle)>2.*UE_DOUBLE_PI)
                {
                    Out.Witnesses.Add({Probe,NearFace,Point,FMath::Sqrt(Nearest),false,true});
                    if(Features)
                    {
                        const auto Tri=Triangle(Faces[NearFace],Positions);
                        const auto OnShell=FMath::ClosestPointOnTriangleToPoint(Point,Tri.V[0],Tri.V[1],Tri.V[2]);
                        Features->Hits.Add({Probe,NearFace,Point,OnShell,Point,Point,FMath::Sqrt(Nearest),false,true});
                    }
                }
            }
        }
        return true;
    }
    if (Out.Volume.Eligible && !MeasureVolume(Positions, Solid, Cuts, VolumeErrorCm3, MaxRefinements, Cancelled, Out.Volume, Local)) return false;
    Out.VolumeSeconds = FPlatformTime::Seconds() - VolumeStart;
    const double LocalStart=FPlatformTime::Seconds();
    if (!Local.Segments.IsEmpty() && !LocalFootprints(Positions,Solid,Local,Tol,Cancelled,Out.LocalEvents)) return false;
    Out.LocalSeconds=FPlatformTime::Seconds()-LocalStart;
    return true;
}

}
