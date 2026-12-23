#include "UeAgentReferenceFolds.h"
#include "UeAgentAnimatedSurfaceGeometry.h"
#include <limits>

namespace UE::UAI::AnimationSurface
{
bool FReferenceFoldShapes::SameGeometry(const FReferenceFoldShapes& Other) const
{
    if (PhysicsAsset!=Other.PhysicsAsset || ShapesByBone!=Other.ShapesByBone || Owners!=Other.Owners ||
        UnresolvedBodies.Num()!=Other.UnresolvedBodies.Num() || Shapes.Num()!=Other.Shapes.Num()) return false;
    for (int32 Bone:UnresolvedBodies) if (!Other.UnresolvedBodies.Contains(Bone)) return false;
    for (int32 I=0;I<Shapes.Num();++I)
    {
        const auto& X=Shapes[I];
        const auto& Y=Other.Shapes[I];
        if (X.Name!=Y.Name || X.Type!=Y.Type || !X.Pose.Equals(Y.Pose,0.) ||
            X.A!=Y.A || X.B!=Y.B || X.HalfBox!=Y.HalfBox || X.Radius!=Y.Radius ||
            X.OtherRadius!=Y.OtherRadius || X.Points!=Y.Points || X.Indices!=Y.Indices) return false;
    }
    return true;
}

const TCHAR* ReferenceFoldName(EReferenceFold Reason)
{
    switch (Reason)
    {
        case EReferenceFold::Accepted: return TEXT("verified_reference_path");
        case EReferenceFold::MissingFace: return TEXT("missing_reference_triangle");
        case EReferenceFold::InvalidCoordinates: return TEXT("invalid_triangle_coordinates");
        case EReferenceFold::MissingShape: return TEXT("missing_reliable_local_shape");
        case EReferenceFold::ShapeBoundary: return TEXT("unresolved_shape_boundary");
        case EReferenceFold::Chord: return TEXT("reference_distance_exceeds_scale");
        case EReferenceFold::Precision: return TEXT("unproven_at_geometric_precision");
        default: return TEXT("no_certified_reference_path");
    }
}

bool FReferenceFolds::IndexPaths(TFunctionRef<bool()> Cancelled)
{
    // The fitted positions and corner fans are immutable after Build.
    // Keep even repeated destinations in the old face/vertex order so
    // equal A* priorities and fitted-shell transitions stay unchanged.
    constexpr int64 Budget=16*1024*1024;
    int Count=0;
    int64 Size=0;
    for (const auto& Node:Nodes)
    {
        if (!(Count&1023) && Cancelled()) return false;
        int64 Add=0;
        for (int Face:Node.Faces) Add+=Cells[Face].Nodes.Num()-1;
        if ((Size+Add)*int64(sizeof(FPathEdge))+(Count+2LL)*int64(sizeof(int32))>Budget) break;
        Size+=Add;
        ++Count;
    }
    EdgeOffsets.Reserve(Count+1);
    Edges.Reserve(int32(Size));
    EdgeOffsets.Add(0);
    for (int I=0;I<Count;++I)
    {
        if (!(I&1023) && Cancelled()) return false;
        const auto& Node=Nodes[I];
        for (int Face:Node.Faces)
            for (int Next:Cells[Face].Nodes)
                if (Next!=I) Edges.Add({FVector::Distance(Node.Position,Nodes[Next].Position),Next});
        EdgeOffsets.Add(Edges.Num());
    }
    return true;
}

int32 FReferenceFolds::AddNode(int32 Cell,const FVector& P)
{
    const int N=Nodes.AddDefaulted();
    Nodes[N].Position=P; Nodes[N].Faces.Add(Cell); Cells[Cell].Nodes.Add(N);
    return N;
}

void FReferenceFolds::Fit(int32 A,int32 B,double Gap)
{
    FVector X[3],Y[3];
    for (int I=0;I<3;++I)
    {
        X[I]=FVector(Rest[Cells[A].Vertices[I]]);
        Y[I]=FVector(Rest[Cells[B].Vertices[I]]);
    }
    const FVector N=(X[1]-X[0]).Cross(X[2]-X[0]).GetSafeNormal();
    const FVector M=(Y[1]-Y[0]).Cross(Y[2]-Y[0]).GetSafeNormal();
    const double Cos=N.Dot(M);
    if (Cos>=-UE_DOUBLE_SMALL_NUMBER) return;
    double Scale=1.;
    for (int I=0;I<3;++I) Scale=FMath::Max3(Scale,X[I].GetAbsMax(),Y[I].GetAbsMax());
    Gap=FMath::Min(Gap,2.*std::numeric_limits<float>::epsilon()*Scale);
    TArray<FVector,TInlineAllocator<10>> Poly;
    for (const auto& P:Y) Poly.Add(P-N*(P-X[0]).Dot(N));
    auto Clip=[&](auto Signed)
    {
        if (Poly.IsEmpty()) return;
        auto Old=Poly; Poly.Reset();
        FVector P=Old.Last(); double D=Signed(P);
        for (const auto& Q:Old)
        {
            const double T=Signed(Q);
            if ((D<0.)!=(T<0.)) Poly.Add(FMath::Lerp(P,Q,D/(D-T)));
            if (T>=0.) Poly.Add(Q);
            P=Q; D=T;
        }
    };
    for (int K=0;K<3;++K)
    {
        const auto In=N.Cross(X[(K+1)%3]-X[K]);
        Clip([&](const FVector& P){return (P-X[K]).Dot(In);});
    }
    auto Separation=[&](const FVector& P){return (Y[0]-P).Dot(M)/Cos;};
    // Each connector runs along N to its corresponding point in Y. Contact may be exactly coplanar.
    const double Roundoff=32.*std::numeric_limits<double>::epsilon()*Scale;
    // Signed separation is affine over the full projected overlap. Opposite sides there
    // mean the reference faces penetrate, even if clipping would leave a thin near-zero strip.
    for (const auto& P:Poly) if (Separation(P)<-Roundoff) return;
    Clip([&](const FVector& P){return Separation(P)+Roundoff;});
    Clip([&](const FVector& P){return Gap-Separation(P);});
    if (Poly.Num()<3) return;
    FVector Area=FVector::ZeroVector,Center=FVector::ZeroVector;
    for (int K=0;K<Poly.Num();++K)
    {
        Area+=(Poly[K]-Poly[0]).Cross(Poly[(K+1)%Poly.Num()]-Poly[0]); Center+=Poly[K];
    }
    if (Area.Size()<=FMath::Square(Gap)) return;
    Center/=Poly.Num(); Poly.Add(Center);
    auto& Patch=FittingPatches.Add({A,B});
    for (const auto& P:Poly)
    {
        const FVector Q=P+Separation(P)*N;
        int L=AddNode(A,P),R=AddNode(B,Q);
        Nodes[L].Mate=R; Nodes[R].Mate=L;
        Patch.Nodes.Add(L);
    }
    FittedShells.Add({FMath::Min(Cells[A].Shell,Cells[B].Shell),FMath::Max(Cells[A].Shell,Cells[B].Shell)});
}

double FReferenceFolds::FittedPath(int32 A,int32 B,const FVector& P,const FVector& Q) const
{
    double Direct=MAX_dbl;
    bool Reversed=false;
    const auto* Patch=FittingPatches.Find({A,B});
    if (!Patch) { Patch=FittingPatches.Find({B,A}); Reversed=true; }
    if (Patch)
    {
        const auto& NS=Patch->Nodes;
        const FVector L=Reversed?Q:P,R=Reversed?P:Q;
        for (int K=1;K+1<NS.Num()-1;++K)
        {
            const int Id[3]={NS[0],NS[K],NS[K+1]};
            FVector X[3],Y[3];
            for (int J=0;J<3;++J) { X[J]=Nodes[Id[J]].Position; Y[J]=Nodes[Nodes[Id[J]].Mate].Position; }
            for (int Side=0;Side<2;++Side)
            {
                const FVector* T=Side?Y:X;
                if ((T[1]-T[0]).Cross(T[2]-T[0]).SizeSquared()<=UE_DOUBLE_SMALL_NUMBER*UE_DOUBLE_SMALL_NUMBER) continue;
                const auto P0=FMath::ClosestPointOnTriangleToPoint(Side?R:L,T[0],T[1],T[2]);
                const auto W=FSurface::Barycentric(T[0],T[1],T[2],P0);
                const FVector P1=X[0]*W.X+X[1]*W.Y+X[2]*W.Z,P2=Y[0]*W.X+Y[1]*W.Y+Y[2]*W.Z;
                Direct=FMath::Min(Direct,FVector::Dist(L,P1)+FVector::Dist(P1,P2)+FVector::Dist(P2,R));
            }
        }
    }
    return Direct;
}

double FReferenceFolds::Path(int32 A,int32 B,const FVector& P,const FVector& Q,double Limit,TFunctionRef<bool()> Cancelled,
    TArrayView<double> Row) const
{
    if (A==B) return FVector::Distance(P,Q);
    const int SA=Cells[A].Shell,SB=Cells[B].Shell;
    if (SA!=SB && !FittedShells.Contains({FMath::Min(SA,SB),FMath::Max(SA,SB)})) return MAX_dbl;
    const auto& End=Cells[B].Nodes;
    FBox Targets(ForceInit);
    double Direct=MAX_dbl;
    if (!Row.IsEmpty())
    {
        for (int I:End) Targets+=Nodes[I].Position;
    }
    else
    {
        Direct=FittedPath(A,B,P,Q);
        if (Direct<=Limit && Direct<=FVector::Dist(P,Q)+UE_DOUBLE_SMALL_NUMBER) return Direct;
        if (Direct>Limit) Direct=MAX_dbl;
        Limit=FMath::Min(Limit,Direct);
    }
    struct FVisit { int N; double Length,Estimate; };
    auto Nearer=[](const FVisit& X,const FVisit& Y){return X.Estimate<Y.Estimate;};
    TMap<int,double,TInlineSetAllocator<64>> Best;
    TArray<FVisit,TInlineAllocator<64>> Queue;
    auto Enqueue=[&](int N,double D)
    {
        const double* Old=Best.Find(N);
        if (Old && *Old<=D) return;
        const double Estimate=D+(Row.IsEmpty()?FVector::Distance(Nodes[N].Position,Q):
            FMath::Sqrt(Targets.ComputeSquaredDistanceToPoint(Nodes[N].Position)));
        if (Estimate>Limit) return;
        Best.Add(N,D); Queue.HeapPush({N,D,Estimate},Nearer);
    };
    for (int N:Cells[A].Nodes) Enqueue(N,FVector::Dist(P,Nodes[N].Position));
    int Visits=0;
    while (!Queue.IsEmpty())
    {
        if (!(++Visits&127) && Cancelled()) return MAX_dbl;
        FVisit V; Queue.HeapPop(V,Nearer,EAllowShrinking::No);
        if (V.Length>Best.FindChecked(V.N)) continue;
        const auto& Node=Nodes[V.N];
        if (Node.Faces.Contains(B))
        {
            if (Row.IsEmpty()) return V.Estimate;
            // All remaining destinations lie on this triangle. A detour
            // after arrival cannot beat its straight segment on the face.
            double Last=0.;
            for (int I=0;I<End.Num();++I)
            {
                const double D=V.Length+FVector::Dist(Node.Position,Nodes[End[I]].Position);
                if (D<Row[I] && D<=Limit) Row[I]=D;
                Last=FMath::Max(Last,Row[I]);
            }
            Limit=FMath::Min(Limit,Last);
            if (!Queue.IsEmpty() && Queue[0].Estimate>Limit) break;
            continue;
        }
        if (EdgeOffsets.IsValidIndex(V.N+1))
        {
            const int Exit=EdgeOffsets[V.N+1];
            for (int I=EdgeOffsets[V.N];I<Exit;++I) Enqueue(Edges[I].Next,V.Length+Edges[I].Length);
        }
        else
            for (int Face:Node.Faces)
                for (int Next:Cells[Face].Nodes)
                    if (Next!=V.N) Enqueue(Next,V.Length+FVector::Distance(Node.Position,Nodes[Next].Position));
        // One witnessed fitting pair, approached and left on the two respective surfaces.
        if (SA!=SB && Node.Mate!=INDEX_NONE && Cells[Node.Faces[0]].Shell==SA &&
            Cells[Nodes[Node.Mate].Faces[0]].Shell==SB)
            Enqueue(Node.Mate,V.Length+FVector::Dist(Node.Position,Nodes[Node.Mate].Position));
    }
    return Direct;
}

bool FReferenceFolds::MayExempt(int32 RenderA,int32 RenderB) const
{
    if (!RenderToCell.IsValidIndex(RenderA) || !RenderToCell.IsValidIndex(RenderB)) return false;
    const int A=RenderToCell[RenderA]-1,B=RenderToCell[RenderB]-1;
    if (!Cells.IsValidIndex(A) || !Cells.IsValidIndex(B)) return false;
    const auto& L=Cells[A]; const auto& R=Cells[B];
    if (!MaximumScale.IsValidIndex(L.Body) || !MaximumScale.IsValidIndex(R.Body) ||
        Native->UnresolvedBodies.Contains(L.Body) || Native->UnresolvedBodies.Contains(R.Body)) return false;
    const double Max=FMath::Min(MaximumScale[L.Body],MaximumScale[R.Body]);
    if (Max<=0. || (L.Shell!=R.Shell && !FittedShells.Contains({FMath::Min(L.Shell,R.Shell),FMath::Max(L.Shell,R.Shell)}))) return false;
    FBox Box[2]={FBox(ForceInit),FBox(ForceInit)};
    for (int K=0;K<3;++K) { Box[0]+=FVector(Rest[L.Vertices[K]]); Box[1]+=FVector(Rest[R.Vertices[K]]); }
    return (Box[0].Min-Box[1].Max).ComponentMax(Box[1].Min-Box[0].Max).ComponentMax(FVector::ZeroVector).SizeSquared()<=Max*Max;
}

TOptional<double> FReferenceFolds::CoincidentScale(int32 RenderA,int32 RenderB) const
{
    const int A=RenderToCell[RenderA]-1,B=RenderToCell[RenderB]-1;
    if (!FittingPatches.Contains({A,B}) && !FittingPatches.Contains({B,A})) return {};
    double Scale=MAX_dbl;
    for (int Id:{A,B})
    {
        const int Body=Cells[Id].Body;
        if (!Native->ShapesByBone.IsValidIndex(Body) || Native->UnresolvedBodies.Contains(Body) ||
            Native->ShapesByBone[Body].Num()!=1) return {};
        const auto& Shape=Native->Shapes[Native->ShapesByBone[Body][0]];
        using EType=FReferenceFoldShapes::FShape::EType;
        if (Shape.Type!=EType::Round && Shape.Type!=EType::Box) return {};
        Scale=FMath::Min(Scale,Shape.Radius);
    }
    // Every point of these two verified fitting faces has its identical mate.
    for (int I=0;I<3;++I)
    {
        bool Matched=false;
        for (int J=0;J<3;++J) Matched|=Rest[Cells[A].Vertices[I]]==Rest[Cells[B].Vertices[J]];
        if (!Matched) return {};
    }
    return Scale;
}

bool FReferenceFolds::Locate(int32 Render,const FVector& Bary,FVector& Point,int32& Shell) const
{
    if (!RenderToCell.IsValidIndex(Render) || !Cells.IsValidIndex(RenderToCell[Render]-1) || Bary.ContainsNaN())
        return false;
    FVector P[3];
    ReferenceTriangle(Render,P);
    Point=P[0]*Bary.X+P[1]*Bary.Y+P[2]*Bary.Z;
    Shell=Cells[RenderToCell[Render]-1].Shell;
    return true;
}

void FReferenceFolds::ReferenceTriangle(int32 Render,FVector (&Vertices)[3]) const
{
    const auto& V=Cells[RenderToCell[Render]-1].Vertices;
    for (int K=0;K<3;++K) Vertices[K]=FVector(Rest[V[K]]);
}

TOptional<EReferenceFold> FReferenceFolds::CheckShapes(const int32 (&Render)[2],const TConstArrayView<FVector> (&Points)[2],
    const FVector (&Center)[2],const double (&Motion)[2],FReferenceFoldInterval& R,FShapeBound& Domain) const
{
    auto& F=Domain.Cells;
    auto& MaxScale=Domain.MaxScale;
    auto& Ambiguous=Domain.Ambiguous;
    for (int S=0;S<2;++S)
    {
        F[S]=RenderToCell.IsValidIndex(Render[S])?RenderToCell[Render[S]]-1:INDEX_NONE;
        if (!Cells.IsValidIndex(F[S])) return EReferenceFold::MissingFace;
        const int Body=Cells[F[S]].Body;
        if (!Native->ShapesByBone.IsValidIndex(Body) || Native->ShapesByBone[Body].IsEmpty() || Native->UnresolvedBodies.Contains(Body))
            return EReferenceFold::MissingShape;
        const auto& Options=Native->ShapesByBone[Body];
        auto Width=[&](int Id,double& Upper)
        {
            const auto& Shape=Native->Shapes[Id];
            FVector L=Points[S][0],H=L;
            const auto Axis=Shape.B-Shape.A;
            for (const auto& V:Points[S])
            {
                if ((V-L).Dot(Axis)<0.) L=V;
                if ((V-H).Dot(Axis)>0.) H=V;
            }
            return Shape.Thickness(L,H,Upper);
        };
        double Nearest=MAX_dbl,Radius=MAX_dbl,SideMax=0.;
        for (int Id:Options)
        {
            double Upper;
            const double D=FMath::Max(0.,Native->Shapes[Id].Distance(Center[S])),Thickness=Width(Id,Upper);
            if (D<Nearest || (D==Nearest && Thickness<Radius))
            { Nearest=D; Radius=Thickness; SideMax=Upper; R.Shape[S]=Id; }
        }
        R.HalfThickness[S]=Radius;
        for (int Id:Options)
        {
            if (Id==R.Shape[S]) continue;
            const auto& Candidate=Native->Shapes[Id]; const auto& Chosen=Native->Shapes[R.Shape[S]];
            const double D=Candidate.Distance(Center[S]);
            if (D-Motion[S]>Nearest+Motion[S]) continue;
            using EType=FReferenceFoldShapes::FShape::EType;
            if (Motion[S]==0. || (D+Motion[S]<=0. && Chosen.Distance(Center[S])+Motion[S]<=0. &&
                Candidate.Type!=EType::Convex && Chosen.Type!=EType::Convex &&
                Candidate.Type!=EType::Tapered && Chosen.Type!=EType::Tapered)) continue;
            Ambiguous=true;
            double Upper; Width(Id,Upper);
            SideMax=FMath::Max(SideMax,Upper);
        }
        MaxScale=FMath::Min(MaxScale,SideMax);
    }
    const double Drift=Motion[0]+Motion[1];
    if (MaxScale<=0.) return EReferenceFold::MissingShape;
    if (FVector::Dist(Center[0],Center[1])-Drift>MaxScale) return EReferenceFold::Chord;
    return {};
}
bool FReferenceFolds::ChordOrMissingShape(const int32 (&Render)[2],const FVector (&Point)[2]) const
{
    const TConstArrayView<FVector> Points[2]={{&Point[0],1},{&Point[1],1}};
    const double Zero[2]={};
    FReferenceFoldInterval R;
    FShapeBound Domain;
    const auto Reason=CheckShapes(Render,Points,Point,Zero,R,Domain);
    return Reason && (*Reason==EReferenceFold::Chord || *Reason==EReferenceFold::MissingShape);
}
EReferenceFold FReferenceFolds::Bound(const int32 (&Render)[2],const TConstArrayView<FVector> (&Points)[2],
    const FVector (&Center)[2],const double (&Motion)[2],FReferenceFoldInterval& R,TFunctionRef<bool()> Cancelled) const
{
    return BoundImpl(Render,Points,Center,Motion,R,Cancelled,nullptr);
}
EReferenceFold FReferenceFolds::BoundImpl(const int32 (&Render)[2],const TConstArrayView<FVector> (&Points)[2],
    const FVector (&Center)[2],const double (&Motion)[2],FReferenceFoldInterval& R,TFunctionRef<bool()> Cancelled,
    FNearestPaths* Nearby,bool FullWitness) const
{
    FShapeBound Domain;
    // A single round/box owner has the same transverse radius
    // throughout the reference triangle. Never cache a shape winner
    // across a Voronoi edge or assume a tapered width is constant.
    bool Fixed=false;
    if (FullWitness && Nearby && Nearby->Mesh==this && Nearby->Face==FIntPoint(Render[0],Render[1]) && Nearby->Constant)
    {
        Fixed=true;
        Domain.Cells[0]=Nearby->Pair.X; Domain.Cells[1]=Nearby->Pair.Y;
        for (int S=0;S<2;++S)
        {
            R.Shape[S]=Nearby->FixedShape[S];
            R.HalfThickness[S]=Native->Shapes[R.Shape[S]].Radius;
        }
        Domain.MaxScale=FMath::Min(R.HalfThickness[0],R.HalfThickness[1]);
        if (FVector::Dist(Center[0],Center[1])-(Motion[0]+Motion[1])>Domain.MaxScale) return EReferenceFold::Chord;
    }
    if (!Fixed) if (const auto Reason=CheckShapes(Render,Points,Center,Motion,R,Domain)) return *Reason;
    const auto& F=Domain.Cells;
    const double MaxScale=Domain.MaxScale,Drift=Motion[0]+Motion[1];
    const bool Ambiguous=Domain.Ambiguous;
    const double Radius=FMath::Min(R.HalfThickness[0],R.HalfThickness[1]);
    if (Nearby)
    {
        // Outside-nearest needs only three decisions: accepted, verified
        // pointwise exclusion (already returned by CheckShapes), or refine.
        // A shape boundary cannot accept. A path also cannot be shorter
        // than the chord. Keep the original full witness for Classify.
        // The path matrix and the point query reuse the very same edge
        // lengths. Their additions are nonnegative and a shortest path is
        // simple. Its round-off scales with path length, not the distance
        // of the rig from the origin times the number of vertices. For
        // either addition order gamma_n <= 2*n*epsilon (n <= INT32_MAX).
        // Include the two endpoint comparisons and a separate allowance
        // for computing a norm in the original reference coordinates.
        const double SizeOfDomain=1.+MaxScale+Drift;
        const double CenterMagnitude=Center[0].GetAbsMax()+Center[1].GetAbsMax();
        const double Guard=std::numeric_limits<double>::epsilon()*
            (16.*(8.+Nodes.Num())*SizeOfDomain+256.*(SizeOfDomain+CenterMagnitude));
        if (!FullWitness && Ambiguous) return EReferenceFold::ShapeBoundary;
        if (!FullWitness && FVector::Distance(Center[0],Center[1])+Drift>Radius+Guard) return EReferenceFold::Precision;

        const FIntPoint Pair(F[0],F[1]);
        if (Nearby->Pair!=Pair || Nearby->Mesh!=this)
        {
            Nearby->Pair=Pair;
            Nearby->Mesh=this;
            Nearby->Face={Render[0],Render[1]};
            Nearby->Constant=true;
            Nearby->HasFit=FittingPatches.Contains(Pair) || FittingPatches.Contains({F[1],F[0]});
            Nearby->Route=-1.;
            for (int S=0;S<2;++S)
            {
                Nearby->FixedShape[S]=R.Shape[S];
                using EType=FReferenceFoldShapes::FShape::EType;
                const auto Type=Native->Shapes[R.Shape[S]].Type;
                Nearby->Constant&=Native->ShapesByBone[Cells[F[S]].Body].Num()==1 &&
                    (Type==EType::Round || Type==EType::Box);
            }
            Nearby->Requests=0;
            Nearby->Lengths.Reset();
        }
        const auto& L=Cells[F[0]].Nodes;
        const auto& H=Cells[F[1]].Nodes;
        const int64 Size=int64(L.Num())*H.Num();
        // The directed graph part is min |p-i| + D(i,j) + |j-q|.
        // Build one row per entrance, not one graph search per cell
        // product. Fitted interior shortcuts still depend on both actual
        // points and are recomputed independently of this matrix.
        if (F[0]!=F[1] && Size>0 && Size<=4096 && ++Nearby->Requests>2*L.Num())
        {
            if (Nearby->Lengths.IsEmpty())
            {
                Nearby->Limit=MaxScale+2.*Guard;
                if (FullWitness)
                {
                    // Cover every later interval on this material pair.
                    // Each half-line length is bounded by the face diameter.
                    for (int K:F)
                    {
                        const auto& V=Cells[K].Vertices;
                        const FVector A(Rest[V.X]),B(Rest[V.Y]),C(Rest[V.Z]);
                        Nearby->Limit+=FMath::Max3((A-B).Size(),(B-C).Size(),(C-A).Size());
                    }
                }
                for (int I:L)
                {
                    if (Cancelled()) { Nearby->Lengths.Reset(); return EReferenceFold::Precision; }
                    const int Offset=Nearby->Lengths.AddUninitialized(H.Num());
                    TArrayView<double> Row(Nearby->Lengths.GetData()+Offset,H.Num());
                    for (double& D:Row) D=MAX_dbl;
                    Path(F[0],F[1],Nodes[I].Position,Center[1],Nearby->Limit,Cancelled,Row);
                    if (Cancelled()) { Nearby->Lengths.Reset(); return EReferenceFold::Precision; }
                }
            }
            if (Nearby->Lengths.Num()==Size && (FullWitness?MaxScale+Drift:Radius)+Guard<=Nearby->Limit && Radius<=MaxScale)
            {
                if (FullWitness && !Nearby->HasFit && Nearby->Route>=0.)
                {
                    // An immutable graph of routes is 1-Lipschitz in each
                    // endpoint. Bound the minimum on either side, and only
                    // reuse a decision strictly away from its threshold.
                    const double Pad=Guard+FVector::Distance(Nearby->Anchor[0],Center[0])+FVector::Distance(Nearby->Anchor[1],Center[1]);
                    if (Nearby->Route-Pad>MaxScale+Drift) { ++Nearby->Bounded; return EReferenceFold::NoPath; }
                    if (!Ambiguous && Nearby->Route<Nearby->Limit && Nearby->Route+Pad+Drift<Radius)
                    {
                        ++Nearby->Bounded;
                        R.PathUpper=Nearby->Route+Pad+Drift;
                        return EReferenceFold::Accepted;
                    }
                }
                double Best=Nearby->HasFit ? FittedPath(F[0],F[1],Center[0],Center[1]) : MAX_dbl;
                if (Best>FVector::Dist(Center[0],Center[1])+UE_DOUBLE_SMALL_NUMBER || Best>MaxScale+Drift)
                {
                    TArray<double,TInlineAllocator<32>> Tail;
                    for (int J:H) Tail.Add(FVector::Distance(Center[1],Nodes[J].Position));
                    const double* Middle=Nearby->Lengths.GetData();
                    for (int I:L)
                    {
                        const double D=FVector::Distance(Center[0],Nodes[I].Position);
                        for (int K=0;K<Tail.Num();++K)
                            if (Middle[K]<Best) Best=FMath::Min(Best,D+Middle[K]+Tail[K]);
                        Middle+=Tail.Num();
                    }
                }
                if (FullWitness && !Nearby->HasFit)
                {
                    Nearby->Anchor[0]=Center[0];
                    Nearby->Anchor[1]=Center[1];
                    // If all entries were truncated, Limit is a lower
                    // bound only. It cannot pass as an upper certificate.
                    Nearby->Route=FMath::Min(Best,Nearby->Limit);
                }
                // A truncated graph entry cannot supply a shorter route.
                // Close comparisons retain the original addition order.
                if (FullWitness)
                {
                    if (Best>MaxScale+Drift+Guard) { ++Nearby->Reused; return EReferenceFold::NoPath; }
                    if (Best<MaxScale+Drift-Guard)
                    {
                        if (Ambiguous) { ++Nearby->Reused; return EReferenceFold::ShapeBoundary; }
                        if (Best+Drift<Radius-Guard)
                        { R.PathUpper=Best+Drift; ++Nearby->Reused; return EReferenceFold::Accepted; }
                        if (Best+Drift>Radius+Guard) { ++Nearby->Reused; return EReferenceFold::Precision; }
                    }
                }
                else
                {
                    if (Best+Drift<Radius-Guard) { ++Nearby->Reused; return EReferenceFold::Accepted; }
                    if (Best+Drift>Radius+Guard) { ++Nearby->Reused; return EReferenceFold::Precision; }
                }
                ++Nearby->NearThreshold;
            }
        }
        ++Nearby->Searches;
    }
    const double U=Path(F[0],F[1],Center[0],Center[1],MaxScale+Drift,Cancelled);
    if (U==MAX_dbl) return EReferenceFold::NoPath;
    if (!Ambiguous && Radius>0. && U+Drift<=Radius)
    { R.PathUpper=U+Drift; return EReferenceFold::Accepted; }
    if (!Ambiguous && U-Drift>MaxScale) return EReferenceFold::NoPath;
    return Ambiguous?EReferenceFold::ShapeBoundary:EReferenceFold::Precision;
}

bool FReferenceFolds::Classify(const FFoldLine& Line,double Tol,TArray<FReferenceFoldInterval>& Out,TFunctionRef<bool()> Cancelled,FNearestPaths* Routes) const
{
    int F[2]; FVector Ends[2][2]; double Speed[2];
    double ValidFrom = 0., ValidTo = 1.;
    constexpr double CoordinateError = 1.e-7;
    auto KeepUnmapped = [&](double From, double To)
    {
        if (From >= To) return;
        auto& Segment = Out.AddDefaulted_GetRef();
        Segment.From = From;
        Segment.To = To;
        Segment.Reason = EReferenceFold::InvalidCoordinates;
    };

    for (int S=0;S<2;++S)
    {
        F[S]=RenderToCell.IsValidIndex(Line.Face[S])?RenderToCell[Line.Face[S]]-1:INDEX_NONE;
        if (!Cells.IsValidIndex(F[S]))
        {
            Out.AddDefaulted_GetRef().Reason=EReferenceFold::MissingFace;
            return true;
        }
        const auto& Cell=Cells[F[S]];
        for (int E=0;E<2;++E)
        {
            const auto& Bary=Line.Bary[S][E];
            if (Bary.ContainsNaN() || FMath::Abs(Bary.X + Bary.Y + Bary.Z - 1.) > CoordinateError)
            {
                KeepUnmapped(0., 1.);
                return true;
            }
            Ends[S][E]=FVector::ZeroVector;
            for (int K=0;K<3;++K) Ends[S][E]+=FVector(Rest[Cell.Vertices[K]])*Bary[K];
        }
        Speed[S]=FVector::Dist(Ends[S][0],Ends[S][1]);

        // Each barycentric coordinate varies linearly along the measured crossing.
        // A tolerated intersection can extend past an edge; retain that part as
        // unproven and only classify the segment covered by both render triangles.
        for (int K = 0; K < 3; ++K)
        {
            const double Begin = Line.Bary[S][0][K], End = Line.Bary[S][1][K];
            if (Begin >= -CoordinateError && End >= -CoordinateError) continue;
            if (Begin < 0. && End < 0.)
            {
                KeepUnmapped(0., 1.);
                return true;
            }
            const double EdgeAt = Begin / (Begin - End);
            if (Begin < 0.) ValidFrom = FMath::Max(ValidFrom, EdgeAt);
            else ValidTo = FMath::Min(ValidTo, EdgeAt);
        }
    }
    if (ValidFrom >= ValidTo)
    {
        KeepUnmapped(0., 1.);
        return true;
    }
    const double LineSpeed=FVector::Dist(Line.End[0],Line.End[1]);
    auto Add=[&](const FReferenceFoldInterval& Segment)
    {
        if (!Out.IsEmpty())
        {
            auto& Last=Out.Last();
            if (Last.Reason==Segment.Reason && Last.Shape[0]==Segment.Shape[0] && Last.Shape[1]==Segment.Shape[1])
            {
                Last.To=Segment.To; Last.PathUpper=FMath::Max(Last.PathUpper,Segment.PathUpper);
                for (int S=0;S<2;++S) Last.HalfThickness[S]=FMath::Min(Last.HalfThickness[S],Segment.HalfThickness[S]);
                return;
            }
        }
        Out.Add(Segment);
    };
    auto Visit=[&](auto&& Self,double From,double To)->bool
    {
        if (Cancelled()) return false;
        const double Mid=(From+To)*.5,Half=(To-From)*.5;
        const bool AtPrecision=FMath::Max(LineSpeed,Speed[0]+Speed[1])*(To-From)<=Tol || Mid==From || Mid==To;
        FReferenceFoldInterval R; R.From=From; R.To=To;
        FVector P[2][2],Center[2];
        double Motion[2];
        for (int S=0;S<2;++S)
        {
            P[S][0]=FMath::Lerp(Ends[S][0],Ends[S][1],From);
            P[S][1]=FMath::Lerp(Ends[S][0],Ends[S][1],To);
            Center[S]=(P[S][0]+P[S][1])*.5; Motion[S]=Half*Speed[S];
        }
        const TConstArrayView<FVector> Points[2]={P[0],P[1]};
        if (Routes) ++Routes->Intervals;
        R.Reason=BoundImpl(Line.Face,Points,Center,Motion,R,Cancelled,Routes,true);
        if (Cancelled()) return false;
        if (AtPrecision || (R.Reason!=EReferenceFold::Precision && R.Reason!=EReferenceFold::ShapeBoundary))
        { Add(R); return true; }
        return Self(Self,From,Mid) && Self(Self,Mid,To);
    };
    KeepUnmapped(0., ValidFrom);
    if (!Visit(Visit, ValidFrom, ValidTo)) return false;
    KeepUnmapped(ValidTo, 1.);
    return true;
}
}
