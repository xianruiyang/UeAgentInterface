#pragma once
#include "CoreMinimal.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Conservative support for ONE moving triangle versus a sphere. A closed
// facet is not a frozen material point. Neither the pressure integrator nor
// the search for new contacts on other facets consumes a cached reaction.
struct FMaterialInterval
{
	double MinimumDepth=0.,MaximumDepth=0.;
	double NormalArc=0.,SurfaceExcursion=0.,ProjectionExcursion=0.;
	bool SameInterior=false;

	bool Closed(const FVector (&P)[3],const FVector (&Q)[3],FVector Weights,
		FVector Start,FVector End,double Radius,double Stroke,double Sag,double Eps,double Spin)
	{
		if (!(Stroke>0. && Radius>0. && Sag>=0. && Weights.GetMin()>=0.)) return false;
		const double Total=Weights.X+Weights.Y+Weights.Z;
		if (!(Total>0.)) return false;
		Weights/=Total;
		FVector A[3],B[3];
		for (int I=0;I<3;++I) { A[I]=P[I]-Start;B[I]=Q[I]-End; }
		const FVector X=A[0]*Weights.X+A[1]*Weights.Y+A[2]*Weights.Z;
		const FVector Y=B[0]*Weights.X+B[1]*Weights.Y+B[2]*Weights.Z;
		const double C=FMath::Max(X.Size(),Y.Size())+Sag;
		if (!(C<Radius-Eps)) return false;
		const FVector N=X.GetSafeNormal();
		double L=DBL_MAX;
		for (int I=0;I<3;++I) L=FMath::Min3(L,A[I]|N,B[I]|N);
		L-=Sag;
		// One fixed convex witness yields the upper distance by convexity.
		// A supporting plane bounds ALL barycentrics on the opposite side.
		if (!(L>FMath::Max(Eps,Radius-Stroke+Eps))) return false;
		MinimumDepth=Radius-C;
		MaximumDepth=Radius-L;
		NormalArc=FMath::Acos(FMath::Clamp(L/C,0.,1.));
		SurfaceExcursion=Radius*(FMath::Abs(Spin)+NormalArc);

		// M^T (a + M b) = 0, evaluated at the previous material
		// witness. Use singular-value perturbation to bound the change in
		// unconstrained projection. If an edge can be reached the contact
		// can remain closed, but its chart must be refreshed.
		SameInterior=false;
		ProjectionExcursion=DBL_MAX;
		const FVector E=A[1]-A[0],F=A[2]-A[0];
		const double Norm=FMath::Sqrt(E.SizeSquared()+F.SizeSquared());
		if (!(Norm>Eps)) return true;
		const double D1=(B[1]-B[0]-E).Size()+2.*Sag,D2=(B[2]-B[0]-F).Size()+2.*Sag;
		const double Delta=FMath::Sqrt(D1*D1+D2*D2);
		const double Sigma=(E^F).Size()/Norm-Delta;
		if (!(Sigma>Eps)) return true;
		const double Offset=FMath::Sqrt(FMath::Square(E|X)+FMath::Square(F|X));
		const double Gap=((Y-X).Size()+Sag)/Sigma+(Offset+Delta*X.Size())/(Sigma*Sigma);
		ProjectionExcursion=Gap*(Norm+Delta);
		SameInterior=Gap<FMath::Min3(Weights.X/FMath::Sqrt(2.),Weights.Y,Weights.Z);
		return true;
	}
};
}
