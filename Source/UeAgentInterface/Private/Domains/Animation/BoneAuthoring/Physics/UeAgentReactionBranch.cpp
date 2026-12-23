#include "Domains/Animation/BoneAuthoring/Physics/UeAgentReactionBranch.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
void FReactionRows::Collect(TConstArrayView<FRow> Rows,TConstArrayView<double> V)
{
	Block.Reset();
	for (int I=0;I<Rows.Num();++I)
	{
		const FRow& R=Rows[I];
		if (R.Category!=FRow::ECategory::Limit && R.Category!=FRow::ECategory::Contact) continue;
		if (R.Arrival || R.Impact>0. || !(R.Effective>0.) || !(R.Impulse>0.)) continue;
		const int Start=Block.Add({&R,1./FMath::Sqrt(R.Effective)});
		if (R.Category!=FRow::ECategory::Contact || I+2>=Rows.Num() ||
			Rows[I+1].Category!=FRow::ECategory::Friction || Rows[I+2].Category!=FRow::ECategory::Friction) continue;
		const auto& A=Rows[I+1];
		const auto& B=Rows[I+2];
		if (!(A.Effective>0. && B.Effective>0.)) continue;
		const double X=A.Dot(V)-A.Target,Y=B.Dot(V)-B.Target;
		const double Speed=FMath::Sqrt(X*X+Y*Y);
		for (int K=0;K<2;++K)
		{
			const auto& T=K?B:A;
			auto& Item=Block.Add_GetRef({&T,1./FMath::Sqrt(T.Effective)});
			if (!R.Kinetic || Speed<=1.e-10) continue;
			Item.Parent=Start;
			Item.Other=Start+2-K;
			Item.U=(K?Y:X)/Speed;
			Item.W=(K?X:Y)/Speed;
			Item.Slip=R.Mu*R.Impulse/Speed;
		}
	}
}

double FReactionRows::Residual(int I,TConstArrayView<double> V,double Force,double NormalChange) const
{
	const auto& A=Block[I];
	const auto& R=*A.Row;
	const double Speed=R.Dot(V);
	if (A.Parent<0) return A.Scale*(Speed+R.SoftSlope*Force);
	const double Dot=A.U*Speed+A.W*Block[A.Other].Row->Dot(V);
	return (Force+Block[A.Parent].Row->Mu*A.U*NormalChange+A.Slip*(Speed-A.U*Dot)) /
		(A.Scale*(1.+A.Slip*R.Effective));
}

void FReactionRows::Evaluate(TConstArrayView<double> V,TConstArrayView<double> X,TArray<double>& Out) const
{
	Out.SetNumUninitialized(Block.Num());
	for (int I=0;I<Block.Num();++I)
	{
		const auto& A=Block[I];
		Out[I]=Residual(I,V,X.IsEmpty()?0.:A.Scale*X[I],
			X.IsEmpty() || A.Parent<0?0.:Block[A.Parent].Scale*X[A.Parent]);
	}
}

bool FReactionBranch::Factor()
{
	if (Tried) return Ready;
	Tried=true;
	Collect(Rows,Rates);
	const int N=Block.Num();
	// Only the optional predictor has a dense budget. Large or dependent
	// systems retain the original row predictor and a true branch retry.
	if (N>96) return false;
	for (const auto& E:Block) if (E.Row->Response.Num()!=Rates.Num()) return false;
	System.Matrix.SetNumUninitialized(N*N);
	for (int I=0;I<N;++I) for (int J=0;J<N;++J)
		System.Matrix[I*N+J]=Block[J].Scale*Residual(I,Block[J].Row->Response,I==J?1.:0.,Block[I].Parent==J?1.:0.);
	return Ready=System.Factor(N);
}

bool FReactionBranch::Solve(TArray<double>& B,bool Transpose) const
{
	return Ready && System.Solve(B,Transpose);
}

bool FReactionBranch::Transfer(TConstArrayView<double> Input,TArray<double>& Correction)
{
	if (Input.Num()!=Rates.Num() || !Factor() || Block.IsEmpty()) return false;
	TArray<double> X;
	Evaluate(Input,{},X);
	for (double& V:X) V=-V;
	if (!Solve(X) || !OnBranch(X)) return false;
	Apply(X,Correction);
	for (double V:Correction) if (!FMath::IsFinite(V)) return false;
	return true;
}

void FReactionBranch::Apply(TConstArrayView<double> X,TArray<double>& Change) const
{
	Change.Init(0.,Rates.Num());
	for (int I=0;I<Block.Num();++I)
	{
		const double Scale=Block[I].Scale*X[I];
		const auto& Y=Block[I].Row->Response;
		if (Scale!=0.) for (int J=0;J<Change.Num();++J) Change[J]+=Scale*Y[J];
	}
}

bool FReactionBranch::OnBranch(TConstArrayView<double> X,int Skip) const
{
	auto P=[&](int I){return Block[I].Row->Impulse+X[I]*Block[I].Scale;};
	for (int I=0;I<Block.Num();++I)
	{
		const auto& R=*Block[I].Row;
		if (I==Skip || R.Category==FRow::ECategory::Friction) continue;
		if (P(I)<-1.e-11) return false;
		if (R.Category==FRow::ECategory::Contact && !R.Kinetic && I+2<Block.Num() &&
			Block[I+1].Row==&R+1 && Block[I+1].Row->Category==FRow::ECategory::Friction &&
			FMath::Square(P(I+1))+FMath::Square(P(I+2))>FMath::Square(R.MuStatic*P(I)+1.e-10)) return false;
	}
	return true;
}

bool FReactionBranch::Without(const FRow& Stop,TArray<double>& Change)
{
	++Probes;
	if (!Factor()) return false;
	const int K=Block.IndexOfByPredicate([&](const FItem& I){return I.Row==&Stop;});
	if (K<0) return false;
	TArray<double> X;
	X.Init(0.,Block.Num());
	X[K]=1.;
	if (!Solve(X) || !(X[K]>1.e-12)) return false;
	const double Weight=Stop.Impulse/(X[K]*Block[K].Scale);
	for (double& V:X) V*=-Weight;
	if (!OnBranch(X,K)) return false;
	Apply(X,Change);
	++Resolved;
	return true;
}

bool FReactionBranch::Mobility(const FRow& R,double& Out)
{
	++Probes;
	if (R.Response.Num()!=Rates.Num() || !Factor()) return false;
	TArray<double> X;
	Evaluate(R.Response,{},X);
	if (!Solve(X)) return false;
	double W=R.Effective;
	for (int I=0;I<Block.Num();++I) W-=X[I]*Block[I].Scale*R.Dot(Block[I].Row->Response);
	if (!(W>1.e-10*R.Effective)) return false;
	const double P=(R.Target-R.Dot(Rates))/W;
	for (double& V:X) V*=-P;
	if (!OnBranch(X)) return false;
	Out=W;
	++Resolved;
	return true;
}

bool FReactionBranch::StaticMargin(const FRow& R,double& Out)
{
	++Probes;
	if (!Factor()) return false;
	const int K=Block.IndexOfByPredicate([&](const FItem& I){return I.Row==&R;});
	if (K<0 || K+2>=Block.Num() || Block[K+1].Row!=&R+1 || Block[K+2].Row!=&R+2) return false;
	const FRow& A=*Block[K+1].Row;
	const FRow& B=*Block[K+2].Row;
	// Replace only the two kinetic equations by v_t=0. The other
	// reactions remain coupled (a two-column bordered solve).
	TArray<double> X,Y,U,V;
	X.Init(0.,Block.Num()); X[K+1]=1.;
	Y.Init(0.,Block.Num()); Y[K+2]=1.;
	if (!Solve(X) || !Solve(Y)) return false;
	Apply(X,U); Apply(Y,V);
	const double A0=A.Dot(U),B0=B.Dot(U),A1=A.Dot(V),B1=B.Dot(V);
	const double Det=A0*B1-A1*B0;
	if (!(FMath::Abs(Det)>1.e-12*(FMath::Abs(A0*B1)+FMath::Abs(A1*B0)))) return false;
	const double Dx=A.Target-A.Dot(Rates),Dy=B.Target-B.Dot(Rates);
	const double L=(Dx*B1-Dy*A1)/Det,M=(Dy*A0-Dx*B0)/Det;
	for (int I=0;I<Block.Num();++I) X[I]=L*X[I]+M*Y[I];
	if (!OnBranch(X,K)) return false;
	const double N=R.Impulse+Block[K].Scale*X[K];
	if (N<0.) return false;
	Out=R.MuStatic*N-FMath::Sqrt(FMath::Square(A.Impulse+Block[K+1].Scale*X[K+1])+
		FMath::Square(B.Impulse+Block[K+2].Scale*X[K+2]));
	++Resolved;
	return FMath::IsFinite(Out);
}
}
