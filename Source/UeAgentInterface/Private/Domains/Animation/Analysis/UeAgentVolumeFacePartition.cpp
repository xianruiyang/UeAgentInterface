#include "Domains/Animation/Analysis/UeAgentVolumeFacePartition.h"

#include "CompGeom/ExactPredicates.h"

namespace UE::UAI::AnimationSurface
{
using namespace UE::Geometry;
namespace
{
    using FPolygon=TArray<FIntPoint>;
    constexpr int32 MaxRegionsPerFace=64;
    constexpr double Eps=2.2204460492503131e-16;
    int64 Turn(FIntPoint A,FIntPoint B,FIntPoint C)
    {
        return int64(B.X-A.X)*(C.Y-A.Y)-int64(B.Y-A.Y)*(C.X-A.X);
    }
    bool Inside(const FPolygon& Poly,FIntPoint P,bool Strict)
    {
        for (int32 I=0; I<Poly.Num(); ++I)
        {
            const int64 H=Turn(Poly[I],Poly[(I+1)%Poly.Num()],P);
            if (H<0 || (Strict && H==0)) return false;
        }
        return true;
    }
    FPolygon Hull(FPolygon Points)
    {
        Points.Sort([](FIntPoint A,FIntPoint B){return A.X==B.X ? A.Y<B.Y : A.X<B.X;});
        FPolygon Sorted;
        for (FIntPoint P : Points) if (Sorted.IsEmpty() || Sorted.Last()!=P) Sorted.Add(P);
        if (Sorted.Num()<3) return {};
        FPolygon H;
        auto Append=[&](FIntPoint P,int32 Min)
        {
            while (H.Num()>=Min && Turn(H[H.Num()-2],H.Last(),P)<=0) H.Pop(EAllowShrinking::No);
            H.Add(P);
        };
        for (FIntPoint P : Sorted) Append(P,2);
        const int32 Min=H.Num()+1;
        for (int32 I=Sorted.Num()-2; I>=0; --I) Append(Sorted[I],Min);
        H.Pop(EAllowShrinking::No);
        return H;
    }
    // Original positions are binary32. Products with <=26-bit integers are
    // exactly representable in binary64; check the two sums before ray casting.
    bool LatticePoint(const FTriangle3d& Base,FIntPoint UV,int32 N,FVector3d& Point)
    {
        const FVector3d A=Base.V[0]*double(N-UV.X-UV.Y), B=Base.V[1]*double(UV.X), C=Base.V[2]*double(UV.Y);
        const FVector3d S=A+B, T=S+C;
        if (S-A!=B || S-B!=A || T-C!=S || T-S!=C) return false;
        Point=T/double(N);
        return true;
    }
    struct FLine
    {
        const FTriangle3d& Base;
        const FTriangle3d& Other;
        int32 Edge, Axis;
        double Coeff[3], Error[3];
        FVector2d Project(const FVector3d& P) const {return {P[(Axis+1)%3],P[(Axis+2)%3]};}
        double Exact(const FVector3d& P) const
        {
            if (Edge<0) return ExactPredicates::Orient3(Other.V[0],Other.V[1],Other.V[2],P);
            return ExactPredicates::Orient2(Project(Other.V[Edge]),Project(Other.V[(Edge+1)%3]),Project(P));
        }
        FLine(const FTriangle3d& F,const FTriangle3d& G,int32 E,int32 Projection)
            :Base(F),Other(G),Edge(E),Axis(Projection)
        {
            for (int32 I=0; I<3; ++I)
            {
                const auto P=F.V[I];
                if (Exact(P)==0) {Coeff[I]=0; Error[I]=0; continue;}
                if (Edge<0)
                {
                    const auto A=G.V[0]-P, B=G.V[1]-P, C=G.V[2]-P;
                    Coeff[I]=FVector3d::DotProduct(A,FVector3d::CrossProduct(B,C));
                    const auto X=A.GetAbs(), Y=B.GetAbs(), Z=C.GetAbs();
                    Error[I]=64*Eps*(X.X*(Y.Y*Z.Z+Y.Z*Z.Y)+X.Y*(Y.X*Z.Z+Y.Z*Z.X)+X.Z*(Y.X*Z.Y+Y.Y*Z.X));
                }
                else
                {
                    const auto X=Project(G.V[Edge])-Project(P), Y=Project(G.V[(Edge+1)%3])-Project(P);
                    Coeff[I]=X.X*Y.Y-X.Y*Y.X;
                    Error[I]=16*Eps*(FMath::Abs(X.X*Y.Y)+FMath::Abs(X.Y*Y.X));
                }
            }
        }
        int32 Side(FIntPoint UV,int32 N,double& Value) const
        {
            const double U=UV.X,V=UV.Y,W=N-UV.X-UV.Y;
            const double A=Coeff[0]*W,B=Coeff[1]*U,C=Coeff[2]*V;
            Value=A+B+C;
            const double Band=Error[0]*W+Error[1]*U+Error[2]*V+16*Eps*(FMath::Abs(A)+FMath::Abs(B)+FMath::Abs(C));
            if (Value>Band) return 1;
            if (Value< -Band) return -1;
            if (Band==0) return 0;
            FVector3d P;
            if (!LatticePoint(Base,UV,N,P)) return 2; // unknown, never admitted to a side
            const double Sign=Exact(P);
            return (Sign>0)-(Sign<0);
        }
    };
    void Split(const FPolygon& Poly,const FLine& Line,int32 N,TArray<FPolygon>& Out)
    {
        TArray<int32,TInlineAllocator<16>> Sides;
        TArray<double,TInlineAllocator<16>> Values;
        bool Pos=false,Neg=false,Unknown=false;
        FPolygon Plus,Minus;
        for (FIntPoint P : Poly)
        {
            double Value;
            const int32 S=Line.Side(P,N,Value);
            Sides.Add(S); Values.Add(Value);
            Pos|=S==1; Neg|=S==-1; Unknown|=S==2;
            if (S==1 || S==0) Plus.Add(P);
            if (S==-1 || S==0) Minus.Add(P);
        }
        if ((!Pos || !Neg) && !Unknown) { Out.Add(Poly); return; }
        for (int32 I=0; I<Poly.Num(); ++I)
        {
            const int32 J=(I+1)%Poly.Num();
            if (Sides[I]==0 || Sides[J]==0 || (Sides[I]==Sides[J] && Sides[I]!=2)) continue;
            const double A=Values[I], B=Values[J];
            const double T=A!=B ? FMath::Clamp(A/(A-B),0.,1.) : 0.5;
            const double X=Poly[I].X+(Poly[J].X-Poly[I].X)*T, Y=Poly[I].Y+(Poly[J].Y-Poly[I].Y)*T;
            const FIntPoint Near(FMath::RoundToInt(X),FMath::RoundToInt(Y));
            double BestPlus=MAX_dbl,BestMinus=MAX_dbl;
            FIntPoint PP,PM;
            // Seek a lattice point on each side, proven inside the parent. A
            // missing sliver is charged by its exact integer barycentric area.
            for (int32 DX=-2; DX<=2; ++DX) for (int32 DY=-2; DY<=2; ++DY)
            {
                const FIntPoint Q(Near.X+DX,Near.Y+DY);
                if (!Inside(Poly,Q,false)) continue;
                double Value;
                const int32 S=Line.Side(Q,N,Value);
                const double Dist=FMath::Square(X-Q.X)+FMath::Square(Y-Q.Y);
                if ((S==1 || S==0) && Dist<BestPlus) {PP=Q; BestPlus=Dist;}
                if ((S==-1 || S==0) && Dist<BestMinus) {PM=Q; BestMinus=Dist;}
            }
            if (BestPlus<MAX_dbl) Plus.Add(PP);
            if (BestMinus<MAX_dbl) Minus.Add(PM);
        }
        auto P=Hull(MoveTemp(Plus)),M=Hull(MoveTemp(Minus));
        if (P.Num()>=3) Out.Add(MoveTemp(P));
        if (M.Num()>=3) Out.Add(MoveTemp(M));
    }
}

bool PartitionVolumeFace(const FTriangle3d& Base,const TArray<FTriangle3d>& Cutters,int32 Bits,
    TFunctionRef<bool(const FVector3d&,double,const FVector3d&,uint8)> Classify,FVolumeFacePartition& Out)
{
    const int32 N=1<<Bits;
    const int64 Full=int64(N)*N;
    TArray<FPolygon> Regions;
    Regions.Add(FPolygon{FIntPoint(0,0),FIntPoint(N,0),FIntPoint(0,N)});
    const auto Normal=FVector3d::CrossProduct(Base.V[1]-Base.V[0],Base.V[2]-Base.V[0]).GetAbs();
    const int32 Axis=Normal.X>=Normal.Y && Normal.X>=Normal.Z ? 0 : Normal.Y>=Normal.Z ? 1 : 2;
    for (const auto& T : Cutters)
    {
        bool Flat=true;
        for (const auto& Q : T.V) Flat &= ExactPredicates::Orient3(Base.V[0],Base.V[1],Base.V[2],Q)==0;
        for (int32 E=Flat ? 0 : -1; E<(Flat ? 3 : 0); ++E)
        {
            const FLine Line(Base,T,E,Axis);
            TArray<FPolygon> Next;
            for (const auto& R : Regions)
            {
                Split(R,Line,N,Next);
                if (Next.Num()>MaxRegionsPerFace) return false;
            }
            Regions=MoveTemp(Next);
        }
    }
    int64 Resolved=0;
    for (const auto& R : Regions)
    {
        int64 Area=0;
        double CX=0,CY=0;
        for (int32 I=1; I+1<R.Num(); ++I)
        {
            const int64 A=Turn(R[0],R[I],R[I+1]);
            Area+=A; CX+=double(A)*(R[0].X+R[I].X+R[I+1].X); CY+=double(A)*(R[0].Y+R[I].Y+R[I+1].Y);
        }
        if (Area<=0) continue;
        CX/=3.*double(Area); CY/=3.*double(Area);
        const FVector3d Bary(1.-(CX+CY)/N,CX/N,CY/N);
        uint8 Edges=0;
        for (int32 I=0; I<R.Num(); ++I)
        {
            const auto A=R[I], B=R[(I+1)%R.Num()];
            if (A.Y==0 && B.Y==0) Edges|=1;
            if (A.X+A.Y==N && B.X+B.Y==N) Edges|=2;
            if (A.X==0 && B.X==0) Edges|=4;
        }
        ++Out.Regions;
        bool Accepted=false;
        for (int32 Step=N/4; Step>=1 && !Accepted; Step/=2)
        {
            const FIntPoint Q(FMath::RoundToInt(CX/Step)*Step,FMath::RoundToInt(CY/Step)*Step);
            if (!Inside(R,Q,true)) continue;
            FVector3d Point;
            if (LatticePoint(Base,Q,N,Point) && Classify(Point,double(Area)/double(Full),Bary,Edges)) Accepted=true;
        }
        if (Accepted) Resolved+=Area;
        else ++Out.UnclassifiedRegions;
    }
    Out.ResolvedFraction=double(Resolved)/double(Full);
    return true;
}
}
