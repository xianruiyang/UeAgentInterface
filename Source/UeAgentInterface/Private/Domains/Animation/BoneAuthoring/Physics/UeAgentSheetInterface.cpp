#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentPivotedSystem.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// W=B^-1 S^T, K=G^T C G on actual support S. Factor I+S W K after
// diagonal equilibration. The transform for any already mass-solved
// column is I-W K (I+S W K)^-1 S. This is not a stiffness estimate.
// Neither a contact row nor an entire skeleton enters the square block.
void FSheetTangent::Condense(const FModel& Model,const FStep& Step)
{
	const int N=Model.Axes.Num();
	TArray<int> Slot,Axes;
	Slot.Init(INDEX_NONE,N);
	for (const auto& E:Entries)
	{
		if (Slot[E.I]!=INDEX_NONE) continue;
		if (Axes.Num()>=144) return;
		Slot[E.I]=Axes.Add(E.I);
	}
	const int M=Axes.Num();
	if (!M || int64(N)*M>500000) return;
	TArray<double> K,Scale;
	K.Init(0.,M*M);
	TArray<TArray<double>> Base;
	for (const auto& T:Terms)
		for (int I=T.Begin;I<T.End;++I)
		{
			double* D=K.GetData()+Slot[Entries[I].I]*M;
			for (int J=T.Begin;J<T.End;++J) D[Slot[Entries[J].I]]+=Entries[I].X*Entries[J].X;
		}
	for (int I=0;I<M;++I)
	{
		auto& V=Base.AddDefaulted_GetRef();
		V.Init(0.,N);V[Axes[I]]=1.;
		Step.InvertFreeMass(Model,V);
		for (const auto& E:Step.Elastic) E.AddTo(V,-E.Read(V));
		const double D=V[Axes[I]];
		if (!(D>0.) || !FMath::IsFinite(D)) return;
		Scale.Add(FMath::Sqrt(D));
	}
	FPivotedSystem A;
	A.Matrix.Init(0.,M*M);
	for (int I=0;I<M;++I)
	{
		double* Row=A.Matrix.GetData()+I*M;
		Row[I]=1.;
		for (int J=0;J<M;++J)
		{
			const double D=Base[J][Axes[I]];
			if (D!=0.) for (int L=0;L<M;++L) Row[L]+=D*K[J*M+L];
		}
		for (int J=0;J<M;++J) Row[J]*=Scale[J]/Scale[I];
	}
	if (!A.Factor(M)) return;
	TArray<FColumn> Built;
	TArray<double> X,V;
	for (int I=0;I<M;++I)
	{
		if ((I&15)==0 && Input::FNativePhase::Cancelled()) return;
		X.Init(0.,M);X[I]=1./Scale[I];
		if (!A.Solve(X)) return;
		for (int J=0;J<M;++J) X[J]*=Scale[J];
		V.Init(0.,N);
		for (int J=0;J<M;++J)
		{
			const auto* Row=K.GetData()+M*J;
			double P=0.;
			for (int L=0;L<M;++L) P+=Row[L]*X[L];
			if (!P) continue;
			const auto* W=Base[J].GetData();
			for (int L=0;L<N;++L) V[L]-=P*W[L];
		}
		// A pivot or finite precision loss changes only the choice
		// of inverse. Verify the recovered columns before reusing them.
		for (int J=0;J<M;++J)
		{
			const double Q=X[J]-double(J==I);
			if (!(FMath::Abs(Q-V[Axes[J]])<=1.e-10*Scale[J]/Scale[I])) return;
			V[Axes[J]]=Q;
		}
		auto& C=Built.AddDefaulted_GetRef();
		C.Axis=Axes[I];
		for (int J=0;J<N;++J) if (V[J]!=0.) C.Action.Add({J,V[J]});
	}
	Interface=MoveTemp(Built);
}
}
