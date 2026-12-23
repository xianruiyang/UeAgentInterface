#pragma once
#include "CoreMinimal.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// A failed pivot only invalidates a predictor. The caller retains the
// original coupled problem and can continue with the full row solve.
struct FPivotedSystem
{
	TArray<double> Matrix;
	TArray<int32> Pivots;

	bool Factor(int N)
	{
		if (Matrix.Num()!=N*N) return false;
		Pivots.SetNumUninitialized(N,EAllowShrinking::No);
		double* const A=Matrix.GetData();
		for (int I=0;I<N;++I)
		{
			int P=I;
			for (int J=I+1;J<N;++J) if (FMath::Abs(A[J*N+I])>FMath::Abs(A[P*N+I])) P=J;
			if (!(FMath::Abs(A[P*N+I])>1.e-10)) return false;
			Pivots[I]=P;
			if (P!=I) for (int K=0;K<N;++K) Swap(A[P*N+K],A[I*N+K]);
			for (int J=I+1;J<N;++J)
			{
				const double W=A[J*N+I]/=A[I*N+I];
				for (int K=I+1;K<N;++K) A[J*N+K]-=W*A[I*N+K];
			}
		}
		return true;
	}

	bool Solve(TArray<double>& B,bool Transpose=false) const
	{
		const int N=Pivots.Num();
		if (B.Num()!=N) return false;
		const double* const A=Matrix.GetData();
		if (!Transpose)
		{
			for (int I=0;I<N;++I) if (Pivots[I]!=I) B.Swap(I,Pivots[I]);
			for (int I=0;I<N;++I) for (int J=0;J<I;++J) B[I]-=A[I*N+J]*B[J];
			for (int I=N-1;I>=0;--I)
			{
				for (int J=I+1;J<N;++J) B[I]-=A[I*N+J]*B[J];
				B[I]/=A[I*N+I];
			}
		}
		else
		{
			for (int I=0;I<N;++I)
			{
				for (int J=0;J<I;++J) B[I]-=A[J*N+I]*B[J];
				B[I]/=A[I*N+I];
			}
			for (int I=N-1;I>=0;--I) for (int J=I+1;J<N;++J) B[I]-=A[J*N+I]*B[J];
			for (int I=N-1;I>=0;--I) if (Pivots[I]!=I) B.Swap(I,Pivots[I]);
		}
		for (double V:B) if (!FMath::IsFinite(V)) return false;
		return true;
	}
};
}
