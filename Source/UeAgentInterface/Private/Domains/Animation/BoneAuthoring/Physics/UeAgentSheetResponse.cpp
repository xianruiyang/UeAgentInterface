#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
void FSheetTangent::Multiply(TConstArrayView<double> X,TArrayView<double> Y) const
{
	for (const auto& T:Terms)
	{
		double R=0.;
		for (int J=T.Begin;J<T.End;++J) R+=Entries[J].X*X[Entries[J].I];
		for (int J=T.Begin;J<T.End;++J) Y[Entries[J].I]+=R*Entries[J].X;
	}
}

// X arrives as B^-1 rhs (tree inertia plus transmission compliance).
// Solve in the B metric by CG applied to I+B^-1 G^T C G. Form neither
// a vertex-sized dense inverse nor one stored response per elastic row.
void FSheetTangent::Invert(const FModel& Model,const FStep& Step,TArray<double>& X) const
{
	if (Terms.IsEmpty()) return;
	if (Interface.Num())
	{
		double Point[144];
		for (int I=0;I<Interface.Num();++I) Point[I]=X[Interface[I].Axis];
		for (int I=0;I<Interface.Num();++I)
			if (Point[I]!=0.) for (const auto& E:Interface[I].Action) X[E.I]+=Point[I]*E.X;
		return;
	}
	const int N=X.Num();
	TArray<double> R,Z,P,AP,BP;
	auto ApplyBase=[&]()
	{
		Z=R;
		Step.InvertFreeMass(Model,Z);
		for (const auto& E:Step.Elastic) E.AddTo(Z,-E.Read(Z));
		double S=0.;
		for (int I=0;I<N;++I) S+=R[I]*Z[I];
		return S;
	};
	R.Init(0.,N);
	Multiply(X,R);
	double D=ApplyBase();
	if (D==0.) return;
	if (!(D>0.) || !FMath::IsFinite(D)) {Converged=false;return;}
	// Start with the free response. Residual is A X - rhs, hence
	// subtract the computed correction. BP = B P is updated in tandem.
	const double StartNorm=D,Stop=D*1.e-22;
	P=Z;BP=R;
	const int Ceiling=2*FMath::Min(N,Terms.Num())+8;
	for (int K=0;K<Ceiling;++K)
	{
		if ((K&15)==0 && Input::FNativePhase::Cancelled()) {Converged=false;return;}
		AP=BP;
		Multiply(P,AP);
		double PAP=0.;
		for (int I=0;I<N;++I) PAP+=P[I]*AP[I];
		if (!(PAP>0.) || !FMath::IsFinite(PAP)) break;
		const double Alpha=D/PAP;
		for (int I=0;I<N;++I)
		{
			X[I]-=Alpha*P[I];
			R[I]-=Alpha*AP[I];
		}
		++Iterations;
		const double Next=ApplyBase();
		if (!FMath::IsFinite(Next) || Next<0.) break;
		if (Next<=Stop)
		{
			WorstResidual=FMath::Max(WorstResidual,FMath::Sqrt(Next/StartNorm));
			return;
		}
		const double Beta=Next/D;
		for (int I=0;I<N;++I)
		{
			P[I]=Beta*P[I]+Z[I];
			BP[I]=Beta*BP[I]+R[I];
		}
		D=Next;
	}
	Converged=false;
}
}
