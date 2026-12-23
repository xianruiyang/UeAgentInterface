#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentPivotedSystem.h"

namespace UE::UAI::BoneAuthoring::Dynamics::Projection
{
namespace
{
// For a large, soft contact patch do not form the (often singular)
// cell-by-cell Delassus matrix. If p' = p(v) is one local projected
// update, solve (I - Y p_v) dv = Y (p' - p) on the axes read by the
// rows. Y is the *full* constrained impulse response. Off-interface
// axes are back-substituted by Apply, including motion of remote limbs.
struct FCellIncrement
{
	double Delta[3]{},D[3][3]{};
	int Count=1;
	bool Moving=false;

	double Linearize(const FRow* N,double H,TConstArrayView<double> V,const double* Prev)
	{
		const double W=N->Effective;
		const double Speed=N->Dot(V);
		double Want=Prev[0]+(N->Target-Speed)/W;
		D[0][0]=1./W;
		if (N->Compliant())
		{
			const double Rate=Speed-N->BoundarySpeed;
			const auto Work=N->Pad.Evaluate(Rate,H);
			Want=Prev[0]+(N->Pad.StopRate(H)-Rate)/W;
			if (Work.Impulse>=Want)
			{
				Want=Work.Impulse;
				D[0][0]=Work.Stiffness;
			}
		}
		if (!N->Bilateral && Want<=N->Impact) { Want=N->Impact;D[0][0]=0.; }
		Delta[0]=Want-Prev[0];
		const double Normal=FMath::Abs(Delta[0])*W/(N->Compliant()?1.+W*D[0][0]:1.);
		if (!(N->MuStatic>0.) || N->Category!=FRow::ECategory::Contact) return Normal;

		Count=3;
		const FRow& X=N[1];
		const FRow& Y=N[2];
		const double Weight=FMath::Max(X.Effective,Y.Effective);
		if (!(Weight>0.)) return Normal;
		const double Rho=2./Weight;
		double U=Prev[1]+Rho*(X.Target-X.Dot(V)),T=Prev[2]+Rho*(Y.Target-Y.Dot(V));
		const double Len=FMath::Sqrt(U*U+T*T);
		if (Len<=Want*N->MuStatic)
		{
			D[1][1]=D[2][2]=Rho;
		}
		else
		{
			Moving=true;
			const double A=U/Len,B=T/Len;
			const double C=Want*N->Mu,Scale=C*Rho/Len;
			D[1][0]=A*N->Mu*D[0][0];D[2][0]=B*N->Mu*D[0][0];
			D[1][1]=Scale*B*B;D[2][2]=Scale*A*A;
			D[1][2]=D[2][1]=-Scale*A*B;
			U=C*A;T=C*B;
		}
		Delta[1]=U-Prev[1];Delta[2]=T-Prev[2];
		return FMath::Max(Normal,FMath::Max(FMath::Abs(Delta[1]),FMath::Abs(Delta[2]))/Rho);
	}

	void Predict(const FRow* N,TConstArrayView<double> DV)
	{
		// This derivative is a predictor only. Restore the true disk
		// including normal loss before testing the actual new residual.
		double Rate[3]{};
		for (int I=0;I<Count;++I) Rate[I]=N[I].Dot(DV);
		for (int I=0;I<Count;++I) for (int J=0;J<Count;++J) Delta[I]-=D[I][J]*Rate[J];
		if (!N->Bilateral) Delta[0]=FMath::Max(N->Impact-N->Impulse,Delta[0]);
		if (Count==3)
		{
			const double E=N[1].Impulse+Delta[1],F=N[2].Impulse+Delta[2];
			const double R=(N->Impulse+Delta[0])*(Moving?N->Mu:N->MuStatic);
			if (E*E+F*F>R*R)
			{
				const double Scale=R/FMath::Sqrt(E*E+F*F);
				Delta[1]=E*Scale-N[1].Impulse;Delta[2]=F*Scale-N[2].Impulse;
			}
		}
	}
};
}

bool PressureResponse(FStep& Step,const FState& State,double H,TArray<FRow>& Rows,TConstArrayView<int32> Set)
{
	const int M=Step.Predicted.Num();
	TArray<int32,TInlineAllocator<96>> Map,Axes,Index;
	Map.Init(INDEX_NONE,M);
	for (int I:Set)
	{
		const FRow* N=&Rows[I];
		if (N->Category==FRow::ECategory::Friction || N->Effective<=0. ||
			(!N->Bilateral && N->Impulse<=0. && !N->Compliant())) continue;
		const int Count=N->MuStatic>0. && N->Category==FRow::ECategory::Contact?3:1;
		if (Count==3 && (N[1].Effective<0. || N[2].Effective<0.)) continue;
		for (int J=0;J<Count;++J)
		{
			if (N[J].Response.Num()!=M) return false;
			for (const auto& E:N[J].J) if (Map[E.Column]==INDEX_NONE) Map[E.Column]=Axes.Add(E.Column);
			if (Axes.Num()>8) return false;
		}
		Index.Add(I);
	}
	const int K=Axes.Num();
	if (!K || K>Index.Num()*2) return false;
	++Step.PressureFronts;
	FPivotedSystem System;
	System.Matrix.Init(0.,K*K);
	TArray<double> B;
	B.Init(0.,K);
	for (int I=0;I<K;++I) System.Matrix[I*K+I]=1.;
	double Before=0.;
	TArray<FCellIncrement> Cell;
	Cell.SetNum(Index.Num());
	for (int L=0;L<Index.Num();++L)
	{
		const auto* N=&Rows[Index[L]];
		auto& C=Cell[L];
		double Old[3]{N->Impulse};
		if (N->MuStatic>0. && N->Category==FRow::ECategory::Contact)
		{
			Old[1]=N[1].Impulse;Old[2]=N[2].Impulse;
		}
		Before=FMath::Max(Before,C.Linearize(N,H,Step.Predicted,Old));
		for (int I=0;I<K;++I)
		{
			const int Axis=Axes[I];
			double Coeff[3]{};
			for (int A=0;A<C.Count;++A)
			{
				const double Y=N[A].Response[Axis];
				B[I]+=Y*C.Delta[A];
				for (int J=0;J<C.Count;++J) Coeff[J]+=Y*C.D[A][J];
			}
			double* Row=System.Matrix.GetData()+I*K;
			for (int A=0;A<C.Count;++A) if (Coeff[A]!=0.)
				for (const auto& E:N[A].J) Row[Map[E.Column]]+=Coeff[A]*E.Value;
		}
	}
	if (!(Before>1.e-12) || !System.Factor(K) || !System.Solve(B)) return false;
	TArray<double> DV;
	DV.Init(0.,M);
	for (int I=0;I<K;++I) DV[Axes[I]]=B[I];
	TArray<double> Trial=Step.Predicted;
	for (int L=0;L<Index.Num();++L)
	{
		const auto* N=&Rows[Index[L]];
		auto& C=Cell[L];
		C.Predict(N,DV);
		for (int A=0;A<C.Count;++A) if (C.Delta[A])
			for (int I=0;I<M;++I) Trial[I]+=N[A].Response[I]*C.Delta[A];
	}
	for (int L=0;L<Index.Num();++L)
	{
		const auto* N=&Rows[Index[L]];
		FCellIncrement Check;
		double New[3]{};
		for (int A=0;A<Cell[L].Count;++A) New[A]=N[A].Impulse+Cell[L].Delta[A];
		if (!(Check.Linearize(N,H,Trial,New)<.80*Before)) return false;
		if ((N->Region || N->Envelope) && FMath::Abs(N->Error(State,H,Trial))>Before) return false;
	}
	for (int L=0;L<Index.Num();++L)
	{
		auto* N=&Rows[Index[L]];
		for (int A=0;A<Cell[L].Count;++A) Apply(N[A],N[A].Impulse+Cell[L].Delta[A],Step.Predicted);
	}
	++Step.PressureFrontUpdates;
	return true;
}
}
