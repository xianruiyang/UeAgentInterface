#pragma once
#include "CoreMinimal.h"

namespace UE::UAI::BoneAuthoring::Dynamics::Control
{
struct FMobility
{
	// Symmetric 3x3 output metric for like dimensioned measurements.
	double Matrix[3][3]={};
	FVector Axis[3]={FVector::XAxisVector,FVector::YAxisVector,FVector::ZAxisVector};
	double Inertia[3]={};
	void Invert(double Floor)
	{
		for (int Sweep=0;Sweep<12;++Sweep)
		{
			bool Changed=false;
			for (int I=0;I<3;++I) for (int J=I+1;J<3;++J)
			{
				const double XY=Matrix[I][J];
				if (FMath::Abs(XY)<=1.e-15*(FMath::Abs(Matrix[I][I])+FMath::Abs(Matrix[J][J]))) continue;
				const double Z=.5*(Matrix[J][J]-Matrix[I][I])/XY;
				const double T=(Z<0.?-1.:1.)/(FMath::Abs(Z)+FMath::Sqrt(1.+Z*Z));
				const double C=1./FMath::Sqrt(1.+T*T),S=T*C;
				Matrix[I][I]-=T*XY;
				Matrix[J][J]+=T*XY;
				Matrix[I][J]=Matrix[J][I]=0.;
				const int K=3-I-J;
				const double U=Matrix[K][I],V=Matrix[K][J];
				Matrix[K][I]=Matrix[I][K]=C*U-S*V;
				Matrix[K][J]=Matrix[J][K]=S*U+C*V;
				const FVector Previous=Axis[I];
				Axis[I]=C*Previous-S*Axis[J];
				Axis[J]=S*Previous+C*Axis[J];
				Changed=true;
			}
			if (!Changed) break;
		}
		const double Rank=64.*2.220446049250313e-16*3.*FMath::Max3(Matrix[0][0],Matrix[1][1],Matrix[2][2]);
		for (int I=0;I<3;++I)
			if (Matrix[I][I]>FMath::Max(0.,Rank)) Inertia[I]=1./FMath::Max(Matrix[I][I],Floor);
	}
	FVector Apply(FVector X) const
	{
		FVector R(0.);
		for (int I=0;I<3;++I) R+=Axis[I]*(Inertia[I]*(Axis[I]|X));
		return R;
	}
};
}
