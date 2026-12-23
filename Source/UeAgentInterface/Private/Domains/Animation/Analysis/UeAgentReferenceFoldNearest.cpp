#include "UeAgentReferenceFolds.h"
#include "UeAgentAnimatedSurfaceGeometry.h"
#include <limits>

namespace UE::UAI::AnimationSurface
{
bool FReferenceFolds::CoincidentNearest(int32 RenderA,int32 RenderB,const FVector (&PosedA)[3],const FVector (&PosedB)[3],
    const FVector& Crossing,double Tolerance,FVector& OnA,FVector& OnB) const
{
    const auto Scale=CoincidentScale(RenderA,RenderB);
    if (!Scale) return false;
    FVector Material[2][3]; ReferenceTriangle(RenderA,Material[0]); ReferenceTriangle(RenderB,Material[1]);
    const FVector* Posed[2]={PosedA,PosedB};
    auto Weights=[](const FVector* T,const FVector& X){return FSurface::Barycentric(T[0],T[1],T[2],X);};
    auto Interpolate=[](const FVector* T,const FVector& W){return T[0]*W.X+T[1]*W.Y+T[2]*W.Z;};
    auto Map=[&](int S,const FVector& X){return Interpolate(Posed[S],Weights(Material[S],X));};
    const FVector N0=(PosedA[1]-PosedA[0]).Cross(PosedA[2]-PosedA[0]).GetSafeNormal();
    const FVector N1=(PosedB[1]-PosedB[0]).Cross(PosedB[2]-PosedB[0]).GetSafeNormal();
    const FVector Tangent=N0.Cross(N1).GetSafeNormal();
    const FVector Center=Interpolate(Material[0],Weights(PosedA,Crossing));
    const FVector Along=(Interpolate(Material[0],Weights(PosedA,Crossing+Tangent))-Center).GetSafeNormal();
    const auto RestNormal=(Material[0][1]-Material[0][0]).Cross(Material[0][2]-Material[0][0]).GetSafeNormal();
    const FVector Across=RestNormal.Cross(Along).GetSafeNormal();
    if (Along.IsNearlyZero() || Across.IsNearlyZero()) return false;

    // Compare the two actual affine maps with unit hinged panels. Their maximal deviations
    // are bounded by their three vertex residuals, by convexity on each triangle.
    const FVector HingeCenter=(Map(0,Center)+Map(1,Center))*.5;
    const FVector Parallel=(Map(0,Center+Along)+Map(1,Center+Along)-2.*HingeCenter).GetSafeNormal();
    if (Parallel.IsNearlyZero()) return false;
    FVector Span[2]; double Error=0.,Magnitude=1.+*Scale;
    for (int S=0;S<2;++S)
    {
        const FVector V=Map(S,Center+Across)-Map(S,Center);
        Span[S]=(V-Parallel*Parallel.Dot(V)).GetSafeNormal();
        if (Span[S].IsNearlyZero()) return false;
        double Residual=0.;
        for (int K=0;K<3;++K)
        {
            const FVector Delta=Material[S][K]-Center;
            const FVector Model=HingeCenter+Parallel*Along.Dot(Delta)+Span[S]*Across.Dot(Delta);
            Residual=FMath::Max(Residual,FVector::Dist(Posed[S][K],Model));
            Magnitude=FMath::Max3(Magnitude,Posed[S][K].GetAbsMax(),Material[S][K].GetAbsMax());
        }
        Error+=Residual;
    }
    // For ideal panels squared distance equals dt² + cos²(theta/2)(a-b)² + sin²(theta/2)(a+b)².
    // A reference chord outside the fixed radius therefore has posed distance at least this bound.
    Error+=256.*std::numeric_limits<double>::epsilon()*Magnitude;
    const double CosHalf=FMath::Sqrt(FMath::Clamp((1.+Span[0].Dot(Span[1]))*.5,0.,1.));
    const double Lower=FMath::Max(0.,CosHalf*Scale.GetValue()-Error);
    for (const double Sign:{-1.,1.})
    {
        const FVector Offset=(Sign*.5*(*Scale+.25*Tolerance))*Across;
        const FVector WA=Weights(Material[0],Center+Offset),WB=Weights(Material[1],Center-Offset);
        if (WA.ContainsNaN() || WB.ContainsNaN() || WA.GetMin()<0. || WB.GetMin()<0.) continue;
        if (FVector::Dist(Interpolate(Material[0],WA),Interpolate(Material[1],WB))<=Scale.GetValue()+256.*std::numeric_limits<double>::epsilon()*Magnitude) continue;
        const FVector P=Interpolate(PosedA,WA),Q=Interpolate(PosedB,WB);
        if (FVector::Dist(P,Q)<=Lower+Tolerance) { OnA=P; OnB=Q; return true; }
    }
    return false;
}
}
