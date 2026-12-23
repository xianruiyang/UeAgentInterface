#include "Domains/Animation/Analysis/UeAgentAnimatedSurfaceGeometry.h"
#include "CompGeom/ExactPredicates.h"

namespace UE::UAI::AnimationSurface
{
namespace
{
    constexpr int32 AmbiguousSide=-2;
    FIntPoint FacePair(int32 A,int32 B) { return {FMath::Min(A,B),FMath::Max(A,B)}; }
    void AddOwner(int32& Owner,int32 New)
    {
        if (Owner==INDEX_NONE) Owner=New;
        else if (Owner!=New) Owner=AmbiguousSide;
    }
    struct FContourEnd
    {
        int32 Other=INDEX_NONE;
        bool Swap=false;
        void Meet(int32 Candidate,bool Reverse)
        {
            if (Other==INDEX_NONE) { Other=Candidate; Swap=Reverse; }
            else if (Other!=Candidate || Swap!=Reverse) Other=AmbiguousSide;
        }
    };
    struct FMaterialEnd
    {
        uint64 First,Second;
        int32 Slot=INDEX_NONE;
        bool operator==(const FMaterialEnd& Other) const {return First==Other.First && Second==Other.Second;}
        friend uint32 GetTypeHash(const FMaterialEnd& End) {return HashCombine(::GetTypeHash(End.First),::GetTypeHash(End.Second));}
    };
    uint64 VertexFeature(int32 Shell,int32 V) {return (uint64(2)<<62)|(uint64(Shell)<<31)|uint32(V);}
    uint64 FaceFeature(int32 F) {return (uint64(1)<<62)|uint32(F);}
    uint64 EdgeFeature(int32 A,int32 B) {return uint64(FMath::Min(A,B))<<31|uint32(FMath::Max(A,B));}
    // For a noncoplanar positive segment, each endpoint is a vertex of a
    // triangle or a strict edge/plane crossing. Exact signs identify its
    // minimal material features; no intersection coordinates are constructed.
    bool MaterialEnds(const FLocalSegment& S,const TArray<FFace>& Faces,const TArray<int32>& Topology,const TArray<int32>& Shell,
        const TArray<FVector3f>& P,bool NeedSlot,TArray<FMaterialEnd,TInlineAllocator<4>>& Result)
    {
        using UE::Geometry::ExactPredicates::Orient2;
        using UE::Geometry::ExactPredicates::Orient3;
        FVector3d T[2][3];
        int32 Id[2][3];
        for (int32 Side=0; Side<2; ++Side) for (int32 I=0; I<3; ++I)
        {
            const int32 V=Faces[S.Face[Side]].Vertices[I];
            T[Side][I]=FVector3d(P[V]); Id[Side][I]=Topology[V];
        }
        const FVector3d Span=(S.End[0]-S.End[1]).GetAbs();
        const int32 Along=Span.X>=Span.Y && Span.X>=Span.Z ? 0 : Span.Y>=Span.Z ? 1 : 2;
        const double Split=.5*S.End[0][Along]+.5*S.End[1][Along];
        const int32 LowSlot=S.End[0][Along]<S.End[1][Along] ? 0 : 1;
        auto SlotBetween=[&](double A,double B)
        {
            if (FMath::Max(A,B)<Split) return LowSlot;
            if (FMath::Min(A,B)>Split) return 1-LowSlot;
            return int32(INDEX_NONE);
        };
        auto Record=[&](int32 Side,uint64 Feature,const double (&H)[3],int32 Slot)
        {
            int32 Pos=0,Neg=0,Zero=0;
            for (int32 K=0; K<3; ++K) {Pos+=H[K]>0; Neg+=H[K]<0; if (H[K]==0.) Zero=K;}
            if ((Pos && Neg) || !(Pos || Neg)) return;
            const int32 Other=1-Side;
            uint64 Opposite=FaceFeature(S.Face[Other]);
            if (Pos+Neg==2) Opposite=EdgeFeature(Id[Other][Zero],Id[Other][(Zero+1)%3]);
            if (Pos+Neg==1)
                for (int32 K=0; K<3; ++K) if (H[K]!=0.) Opposite=VertexFeature(Shell[S.Face[Other]],Id[Other][(K+2)%3]);
            const FMaterialEnd End=Side==0 ? FMaterialEnd{Feature,Opposite,Slot} : FMaterialEnd{Opposite,Feature,Slot};
            const int32 Prior=Result.IndexOfByKey(End);
            if (Prior==INDEX_NONE) Result.Add(End);
            else if (Result[Prior].Slot==INDEX_NONE) Result[Prior].Slot=Slot;
            else if (Slot>=0 && Result[Prior].Slot!=Slot) Result[Prior].Slot=AmbiguousSide;
        };
        for (int32 Side=0; Side<2; ++Side)
        {
            const auto& A=T[Side]; const auto& B=T[1-Side];
            const FVector3d N=FVector3d::CrossProduct(B[1]-B[0],B[2]-B[0]).GetAbs();
            const int32 Axis=N.X>=N.Y && N.X>=N.Z ? 0 : N.Y>=N.Z ? 1 : 2;
            auto Q=[&](const FVector3d& V){return FVector2d(V[(Axis+1)%3],V[(Axis+2)%3]);};
            if (Orient2(Q(B[0]),Q(B[1]),Q(B[2]))==0.) return false;
            double Height[3];
            for (int32 K=0; K<3; ++K) Height[K]=Orient3(B[0],B[1],B[2],A[K]);
            if (Height[0]==0. && Height[1]==0. && Height[2]==0.) return false;
            for (int32 I=0; I<3; ++I)
            {
                const int32 J=(I+1)%3;
                double H[3];
                if (Height[I]==0.)
                {
                    for (int32 K=0; K<3; ++K) H[K]=Orient2(Q(B[K]),Q(B[(K+1)%3]),Q(A[I]));
                    Record(Side,VertexFeature(Shell[S.Face[Side]],Id[Side][I]),H,
                        NeedSlot ? SlotBetween(A[I][Along],A[I][Along]) : int32(INDEX_NONE));
                }
                else if ((Height[I]>0 && Height[J]<0) || (Height[I]<0 && Height[J]>0))
                {
                    for (int32 K=0; K<3; ++K) H[K]=Orient3(A[I],A[J],B[K],B[(K+1)%3]);
                    int32 Slot=INDEX_NONE;
                    if (NeedSlot)
                    {
                        // Bracket the exact edge/plane intersection until it is
                        // strictly on one side of the measured segment midpoint.
                        FVector3d L=A[I],R=A[J];
                        for (int32 Step=0; Step<32; ++Step)
                        {
                            Slot=SlotBetween(L[Along],R[Along]);
                            if (Slot>=0) break;
                            const FVector3d HalfL=L*.5,HalfR=R*.5,M=HalfL+HalfR;
                            if (M-HalfL!=HalfR || M-HalfR!=HalfL) break;
                            const double Value=Orient3(B[0],B[1],B[2],M);
                            if (!Value) {Slot=SlotBetween(M[Along],M[Along]); break;}
                            if ((Value>0)==(Height[I]>0)) L=M; else R=M;
                        }
                    }
                    Record(Side,EdgeFeature(Id[Side][I],Id[Side][J]),H,Slot);
                }
            }
        }
        return Result.Num()==2;
    }
    double WeightedArea(const FBoneScores& Q,const FBoneScores& Area)
    {
        double Sum=0,Weight=0;
        for (const auto& It : Q) { Sum+=It.Value*Area.FindRef(It.Key); Weight+=It.Value; }
        return Weight>0 ? Sum/Weight : 0.;
    }
}

bool FSurface::LocalFootprints(const TArray<FVector3f>& P,const TBitArray<>& Eligible,
    const FLocalGeometry& Local,double Tol,TFunctionRef<bool()> Cancelled,TArray<FLocalPoseEvent>& Out) const
{
    const auto& Seg=Local.Segments;
    TMap<FIntPoint,int32> ByPair;
    TMap<FIntPoint,int32> SecondPiece;
    for (int32 I=0; I<Seg.Num(); ++I)
    {
        const auto Key=FacePair(Seg[I].Face[0],Seg[I].Face[1]);
        if (ByPair.Contains(Key)) SecondPiece.Add(Key,I); else ByPair.Add(Key,I);
    }
    TArray<FContourEnd> Ends;
    Ends.SetNum(2*Seg.Num());
    TBitArray<> Exact(false,Seg.Num());
    struct FIncidentEnd {int32 End; bool Reverse;};
    TMap<FMaterialEnd,TArray<FIncidentEnd,TInlineAllocator<2>>> Material;
    const double Tol2=Tol*Tol;
    auto OnCommonEdge=[&](int32 Face,int32 Other,const FVector3d& Point)
    {
        if (Face==Other) return true;
        for (int32 K=0; K<3; ++K) if (Neighbor[Face][K]==Other)
            return FMath::PointDistToSegmentSquared(Point,FVector3d(P[Faces[Face].Vertices[K]]),
                FVector3d(P[Faces[Face].Vertices[(K+1)%3]]))<=Tol2;
        return false;
    };
    // A continuation must meet on the same material feature on both sheets.
    // Ambiguous endpoints terminate a contour instead of welding nearby skin.
    for (int32 I=0; I<Seg.Num(); ++I)
    {
        if ((I&511)==0 && Cancelled()) return false;
        const auto& S=Seg[I];
        for (int32 A=-1; A<3; ++A) for (int32 B=-1; B<3; ++B)
        {
            const int32 X=A<0 ? S.Face[0] : Neighbor[S.Face[0]][A], Y=B<0 ? S.Face[1] : Neighbor[S.Face[1]][B];
            if (X<0 || Y<0 || X==Y) continue;
            const auto Key=FacePair(X,Y);
            const int32* Matches[]={ByPair.Find(Key),SecondPiece.IsEmpty()?nullptr:SecondPiece.Find(Key)};
            for (const int32* Found:Matches)
            {
            if (!Found || *Found<=I) continue;
            const int32 J=*Found;
            for (int32 U=0; U<2; ++U) for (int32 V=0; V<2; ++V)
            {
                const auto& Point=S.End[U];
                if ((S.ClippedEnds & (1<<U)) || (Seg[J].ClippedEnds & (1<<V)) ||
                    FVector3d::DistSquared(Point,Seg[J].End[V])>Tol2 ||
                    !OnCommonEdge(S.Face[0],X,Point) || !OnCommonEdge(S.Face[1],Y,Point)) continue;
                const bool Swap=Seg[J].Face[0]!=X;
                Ends[2*I+U].Meet(2*J+V,Swap); Ends[2*J+V].Meet(2*I+U,Swap);
            }
            }
        }
    }
    // Preserve every primary material-adjacency decision, including ambiguity.
    // Supplement only two originally empty endpoint slots that a unique exact
    // feature pair identifies. Other incident segments still veto uniqueness.
    for (int32 I=0; I<Seg.Num(); ++I)
    {
        if ((I&511)==0 && Cancelled()) return false;
        const auto& S=Seg[I];
        if (S.ClippedEnds || !Eligible[Shell[S.Face[0]]] || !Eligible[Shell[S.Face[1]]]) continue;
        TArray<FMaterialEnd,TInlineAllocator<4>> Features;
        const bool NeedSlot=Ends[2*I].Other==INDEX_NONE || Ends[2*I+1].Other==INDEX_NONE;
        const bool Both=MaterialEnds(S,Faces,Topology,Shell,P,NeedSlot,Features);
        Exact[I]=Both;
        const bool Distinct=Both && Features[0].Slot>=0 && Features[1].Slot==1-Features[0].Slot;
        for (auto F : Features)
        {
            if (F.First==F.Second) continue;
            const bool Reverse=F.First>F.Second;
            if (Reverse) Swap(F.First,F.Second);
            const int32 End=Distinct && Ends[2*I+F.Slot].Other==INDEX_NONE ? 2*I+F.Slot : int32(INDEX_NONE);
            Material.FindOrAdd(F).Add({End,Reverse});
        }
    }
    for (const auto& Pair : Material)
    {
        const auto& List=Pair.Value;
        if (List.Num()!=2) continue;
        const int32 A=List[0].End,B=List[1].End;
        if (A<0 || B<0 || A/2==B/2 || Ends[A].Other!=INDEX_NONE || Ends[B].Other!=INDEX_NONE) continue;
        const bool Reverse=List[0].Reverse!=List[1].Reverse;
        Ends[A].Meet(B,Reverse); Ends[B].Meet(A,Reverse);
    }
    TArray<int32> SegmentSide,FaceSide,Stack;
    TArray<uint8> CrossingEdges;
    CrossingEdges.SetNumZeroed(Faces.Num());
    SegmentSide.Init(INDEX_NONE,Seg.Num()); FaceSide.Init(INDEX_NONE,Faces.Num());
    for (int32 Start=0; Start<Seg.Num(); ++Start)
    {
        if (SegmentSide[Start]!=INDEX_NONE) continue;
        const int32 Id=Out.AddDefaulted(), BaseSide=2*Id;
        auto& Event=Out[Id];
        auto& E=Event.Footprint;
        E.CompleteContour=true;
        SegmentSide[Start]=BaseSide; Stack.Add(Start);
        while (!Stack.IsEmpty())
        {
            const int32 I=Stack.Pop(EAllowShrinking::No), Parity=SegmentSide[I]&1;
            const auto& S=Seg[I];
            const FVector3d Center=(S.End[0]+S.End[1])*.5;
            const double Length=FVector3d::Dist(S.End[0],S.End[1]);
            E.Length+=Length; ++E.SegmentCount;
            E.ExactSegments+=int32(Exact[I]);
            Event.FacePairs.Add(FacePair(S.Face[0],S.Face[1]));
            for (int32 K=0; K<2; ++K)
            {
                const int32 Face=S.Face[K], Side=K^Parity;
                AddOwner(FaceSide[Face],BaseSide+Side);
                const auto V=Faces[Face].Vertices;
                for (int32 Edge=0; Edge<3; ++Edge)
                {
                    const FVector3d A(P[V[Edge]]), B(P[V[(Edge+1)%3]]);
                    if (FMath::PointDistToSegmentSquared(S.End[0],A,B)<=Tol2 &&
                        FMath::PointDistToSegmentSquared(S.End[1],A,B)<=Tol2)
                    {
                        CrossingEdges[Face]|=1<<Edge;
                        const int32 Adj=Neighbor[Face][Edge];
                        if (Adj>=0) for (int32 J=0; J<3; ++J) if (Neighbor[Adj][J]==Face) CrossingEdges[Adj]|=1<<J;
                    }
                }
                AddBoneScores(Face,Barycentric(FVector3d(P[V.X]),FVector3d(P[V.Y]),FVector3d(P[V.Z]),Center),
                    Length,E.Side[Side].LineBones);
                if (Length>E.WitnessLength) E.WitnessFace[Side]=Face;
                const auto& End=Ends[2*I+K];
                if (End.Other<0 || Ends[End.Other].Other!=2*I+K)
                {
                    E.CompleteContour=false;
                    if (End.Other==INDEX_NONE) ++E.UnmatchedEnds; else ++E.AmbiguousEnds;
                    continue;
                }
                const int32 Next=End.Other/2, NextSide=BaseSide+(Parity^int32(End.Swap));
                if (SegmentSide[Next]==INDEX_NONE) { SegmentSide[Next]=NextSide; Stack.Add(Next); }
                else if (SegmentSide[Next]!=NextSide) { E.CompleteContour=false; E.ConsistentSides=false; }
            }
            if (Length>E.WitnessLength) { E.WitnessLength=Length; E.Witness=Center; }
        }
    }
    if (Local.Measures.IsEmpty()) return true;
    const auto& M=Local.Measures;
    // Every interior-changing cutter of a seed face must belong to the same
    // actual oriented contour. A cut plane extension alone cannot seed area.
    TArray<int32> CutOwner,Owner;
    CutOwner.Init(INDEX_NONE,Faces.Num()); Owner.Init(INDEX_NONE,Faces.Num());
    for (const FIntPoint& C : Local.InteriorCuts)
    {
        if (Local.FoldCuts.Contains(FacePair(C.X,C.Y))) { AddOwner(CutOwner[C.X],AmbiguousSide); continue; }
        const int32* S=ByPair.Find(FacePair(C.X,C.Y));
        if (!S)
        {
            // Exact triangle tests also include isolated boundary points. A
            // supporting plane through a source edge excludes its open face.
            FVector3d A[3],B[3];
            for (int32 K=0; K<3; ++K)
            { A[K]=FVector3d(P[Faces[C.X].Vertices[K]]); B[K]=FVector3d(P[Faces[C.Y].Vertices[K]]); }
            using UE::Geometry::ExactPredicates::Orient3;
            int32 Pos=0,Neg=0;
            double Height[3];
            for (int32 K=0; K<3; ++K)
            { Height[K]=Orient3(A[0],A[1],A[2],B[K]); Pos+=Height[K]>0; Neg+=Height[K]<0; }
            if ((Pos==2 && Neg==0) || (Neg==2 && Pos==0)) continue;
            bool Outside=false;
            for (int32 E=0; E<3 && !Outside; ++E) for (int32 K=0; K<3 && !Outside; ++K)
            {
                auto Side=[&](const FVector3d& V){return Orient3(A[E],A[(E+1)%3],B[K],V);};
                const double Interior=Side(A[(E+2)%3]);
                if (Interior>0.) Outside=Side(B[(K+1)%3])<=0. && Side(B[(K+2)%3])<=0.;
                if (Interior<0.) Outside=Side(B[(K+1)%3])>=0. && Side(B[(K+2)%3])>=0.;
            }
            if (Outside) continue;
            if (Pos+Neg==1) for (int32 K=0; K<3; ++K)
                if (Height[K]==0. && Height[(K+1)%3]==0. && Neighbor[C.Y][K]>=0)
                    S=ByPair.Find(FacePair(C.X,Neighbor[C.Y][K]));
        }
        AddOwner(CutOwner[C.X],S ? SegmentSide[*S]^(Seg[*S].Face[0]==C.X ? 0 : 1) : AmbiguousSide);
    }
    for (int32 I=0; I<M.Num(); ++I)
        if (FaceSide[I]>=0 && Out[FaceSide[I]/2].Footprint.ConsistentSides && FaceSide[I]==CutOwner[I] &&
            M[I].ActiveFraction>0. && M[I].InactiveFraction>0.)
            Owner[I]=FaceSide[I];
    // Connected whole active faces have one owner only if a proven positive
    // interval on an adjacent seed reaches them, and no other possible boundary
    // claims them. Partial faces are never used as bridges to another seed.
    TBitArray<> Visited(false,Faces.Num());
    TArray<int32> Component;
    TSet<int32> Reached,PossibleOwners;
    auto WholeActive=[&](int32 F)
    {
        // A partition following only supporting lines can cover the entire
        // face with active polygons. Exact dyadic area fractions sum to one;
        // no real contour or interior-changing cutter may cross this bridge.
        return M[F].WholeActive || (M[F].PartitionAllActive && FaceSide[F]==INDEX_NONE && CutOwner[F]==INDEX_NONE);
    };
    for (int32 I=0; I<M.Num(); ++I)
    {
        if ((I&2047)==0 && Cancelled()) return false;
        if (!WholeActive(I) || Visited[I]) continue;
        Component.Reset(); Reached.Reset(); PossibleOwners.Reset(); Stack.Add(I); Visited[I]=true;
        int32 Claim=INDEX_NONE;
        bool HasSeed=false;
        auto ClaimSide=[&](int32 Side)
        {
            if (Side>=0) PossibleOwners.Add(Side);
            AddOwner(Claim,Side);
        };
        while (!Stack.IsEmpty())
        {
            const int32 F=Stack.Pop(EAllowShrinking::No);
            Component.Add(F);
            if (FaceSide[F]!=INDEX_NONE) ClaimSide(FaceSide[F]);
            for (int32 K=0; K<3; ++K)
            {
                const int32 N=Neighbor[F][K];
                if (N<0) { Claim=AmbiguousSide; continue; }
                if (CrossingEdges[F] & (1<<K))
                {
                    const int32 Border=FaceSide[F]>=0 ? FaceSide[F] : FaceSide[N];
                    ClaimSide(Border>=0 ? Border : AmbiguousSide);
                    continue;
                }
                if (WholeActive(N))
                {
                    if (!Visited[N]) { Visited[N]=true; Stack.Add(N); }
                    continue;
                }
                if (Owner[N]>=0)
                {
                    ClaimSide(Owner[N]);
                    for (int32 J=0; J<3; ++J)
                        if (Neighbor[N][J]==F && (M[N].PositiveEdges & (1<<J))) { HasSeed=true; Reached.Add(Owner[N]); }
                }
                else if (M[N].InactiveFraction!=1.) Claim=AmbiguousSide;
                else if (FaceSide[F]<0 && FaceSide[N]<0) Claim=AmbiguousSide;
                else ClaimSide(FaceSide[F]>=0 ? FaceSide[F] : FaceSide[N]);
            }
        }
        if (HasSeed && Claim>=0) for (int32 F : Component) Owner[F]=Claim;
        else if (HasSeed)
        {
            // Diagnostic only. A competing contour may reach this same
            // component; none of this area is added to a lower bound.
            FBoneScores Withheld;
            for (int32 F : Component) AddBoneScores(F,FVector3d(1./3.),M[F].Area,Withheld);
            for (int32 Side : Reached)
            {
                auto& Evidence=Out[Side/2].Footprint.Side[Side%2];
                const double Area=WeightedArea(Evidence.LineBones,Withheld);
                if (PossibleOwners.Num()>1) Evidence.WithheldCompetingArea+=Area;
                else Evidence.WithheldUncertainArea+=Area;
            }
        }
    }
    TMap<int32,FBoneScores> Support,Unknown;
    TArray<FBoneScores> Direct,Extended;
    Direct.SetNum(2*Out.Num()); Extended.SetNum(2*Out.Num());
    const FVector3d Third(1./3.);
    auto AddMoment=[&](int32 F,const FVector3d& Moment,FBoneScores& Scores)
    {
        const auto B=Moment.ComponentMax(FVector3d::ZeroVector);
        const double Fraction=B.X+B.Y+B.Z;
        if (Fraction>0) AddBoneScores(F,B,M[F].Area*Fraction,Scores);
    };
    for (int32 F=0; F<M.Num(); ++F)
    {
        if (!Eligible[Shell[F]]) continue;
        AddBoneScores(F,Third,M[F].Area,Support.FindOrAdd(Shell[F]));
        auto& Possible=Unknown.FindOrAdd(Shell[F]);
        AddMoment(F,Third-M[F].KnownMoment,Possible);
        if (M[F].ActiveFraction>0.)
        {
            if (Owner[F]<0) AddMoment(F,M[F].ActiveMoment,Possible);
            else AddMoment(F,M[F].ActiveMoment,WholeActive(F) ? Extended[Owner[F]] : Direct[Owner[F]]);
        }
    }
    const double PercentSlack=FMath::Max(1.e-7,256.*2.2204460492503131e-16*100.*
        (1.+double(Faces.Num())+Seg.Num()+Local.ClassifiedPatches));
    for (int32 I=0; I<Out.Num(); ++I)
    {
        auto& E=Out[I].Footprint;
        if (!E.ConsistentSides) continue;
        E.Measured=true;
        for (int32 K=0; K<2; ++K)
        {
            const int32 S=Shell[E.WitnessFace[K]];
            auto& Side=E.Side[K];
            if (!Eligible[S]) { E.Measured=false; continue; }
            Side.SupportArea=WeightedArea(Side.LineBones,Support[S]);
            if (Side.SupportArea<=0.) { E.Measured=false; continue; }
            Side.DirectArea=WeightedArea(Side.LineBones,Direct[2*I+K]);
            Side.ExtendedArea=WeightedArea(Side.LineBones,Extended[2*I+K]);
            Side.LowerArea=Side.DirectArea+Side.ExtendedArea;
            Side.UpperArea=E.CompleteContour ? FMath::Min(Side.SupportArea,Side.LowerArea+WeightedArea(Side.LineBones,Unknown[S])) : Side.SupportArea;
            // Round outwards with room for positive floating-point accumulations.
            const double Upper=100.*Side.UpperArea/Side.SupportArea, Lower=100.*Side.LowerArea/Side.SupportArea;
            Side.LowerPercent=FMath::Max(0.,FMath::FloorToDouble((Lower-PercentSlack)*1.e5)/1.e5);
            Side.UpperPercent=FMath::Min(100.,FMath::CeilToDouble((Upper+PercentSlack)*1.e5)/1.e5);
        }
        if (!E.Measured) continue;
        const double Lower=FMath::Max(E.Side[0].LowerPercent,E.Side[1].LowerPercent);
        const double Upper=FMath::Max(E.Side[0].UpperPercent,E.Side[1].UpperPercent);
        if (Out.Num()==1 && E.CompleteContour && Local.EmbeddedVolumeLower.Num()==2 &&
            Shell[E.WitnessFace[0]]!=Shell[E.WitnessFace[1]])
        {
            E.ThinByVolume=true;
            for (int32 K=0; K<2; ++K)
            {
                const double MinVolume=Local.EmbeddedVolumeLower.FindRef(Shell[E.WitnessFace[K]]);
                if (MinVolume<=0.) { E.ThinByVolume=false; continue; }
                const double UpperVol=100.*Local.PairOverlapUpper/MinVolume;
                E.Side[K].ShellVolumeUpperPercent=FMath::Min(100.,FMath::CeilToDouble((UpperVol+PercentSlack)*1.e5)/1.e5);
                E.ThinByVolume&=E.Side[K].ShellVolumeUpperPercent<=ObserveThinVolumePercent;
            }
        }
        if (E.ThinByVolume) E.Priority=ELocalPriority::Observe;
        else if (Lower>=PrioritySurfacePercent) E.Priority=ELocalPriority::PriorityReview;
        else if (Upper<=ObserveSurfacePercent) E.Priority=ELocalPriority::Observe;
        else if (Lower>ObserveSurfacePercent)
            E.Priority=Upper<PrioritySurfacePercent ? ELocalPriority::RegularReview : ELocalPriority::AboveLightUnresolved;
    }
    return true;
}
}
