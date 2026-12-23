#pragma once
#include "CoreMinimal.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// For a densely loaded patch, the intrinsic dimension of the feedback
// problem is bounded by the number of authorised motors. Use differences
// of the true coupled map instead of expanding thousands of dual rows.
// Each column stores (orthogonal residual, matching change in allocation).
class FResponseSpace
{
	struct FColumn { TArray<double> Residual,Map; };
	TArray<FColumn,TInlineAllocator<4>> Basis;
	TArray<double> Last,Value;
	static double Dot(TConstArrayView<double> A,TConstArrayView<double> B)
	{
		double S=0.;
		for (int I=0;I<A.Num();++I) S+=A[I]*B[I];
		return S;
	}
public:
	bool Predict(TConstArrayView<double> Applied,const TArray<double>& Allocation,TArray<double>& Next)
	{
		const int N=Applied.Num();
		TArray<double> R;
		R.SetNumUninitialized(N);
		for (int I=0;I<N;++I) R[I]=Allocation[I]-Applied[I];
		if (Last.Num())
		{
			for (int I=0;I<N;++I)
			{
				Last[I]-=R[I];
				Value[I]-=Allocation[I];
			}
			if (Basis.Num()==5) Basis.Reset();
			const double Original=Dot(Last,Last);
			for (int Pass=0;Pass<2;++Pass) for (const auto& C:Basis)
			{
				const double S=Dot(C.Residual,Last);
				for (int I=0;I<N;++I)
				{
					Last[I]-=S*C.Residual[I];
					Value[I]-=S*C.Map[I];
				}
			}
			const double Length=Dot(Last,Last);
			if (Length>FMath::Max(1.e-24,1.e-10*Original))
			{
				const double Scale=1./FMath::Sqrt(Length);
				for (int I=0;I<N;++I) {Last[I]*=Scale;Value[I]*=Scale;}
				Basis.Add({MoveTemp(Last),MoveTemp(Value)});
			}
		}
		Last=MoveTemp(R);Value=Allocation;
		if (Basis.IsEmpty()) return false;
		Next=Allocation;
		for (const auto& C:Basis)
		{
			const double S=Dot(C.Residual,Last);
			for (int I=0;I<N;++I) Next[I]-=S*C.Map[I];
		}
		double Scale=0.;
		for (int I=0;I<N;++I) Scale+=FMath::Square(Next[I]-Applied[I]);
		return Scale>1.e-22 && Scale<16.*Dot(Last,Last);
	}
};
}
