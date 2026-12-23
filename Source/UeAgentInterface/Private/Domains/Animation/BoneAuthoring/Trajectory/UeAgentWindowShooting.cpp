#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentWindowDynamics.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Static condensation of the block-bidiagonal state rows. Each interval
// is linearized at the replayed left state, so its shooting defect is
// zero. Forward substitution eliminates states; reverse substitution
// eliminates the multipliers, without J^T J or a horizon-sized inverse.
bool FWindowTape::Gradient(TConstArrayView<double> U,TArray<double>& Out,bool Baseline,bool Restoring,double& Energy) const
{
	if (Compact) return Valid && Restoring && Compact->Multiply(U,Out,Baseline,Energy);
	if (!Valid || Samples.IsEmpty()) return false;
	const int N=Samples[0].Flow.N;
	Out.Init(0.,U.Num());Energy=0.;
	TArray<double> X,Y,Seed,Adjoint,FromDrift;
	TArray<TArray<double>> Adj;
	X.Init(0.,N);
	// The unactuated tail can turn a small velocity mismatch into a
	// large next-period phase error. Precondition the direction only.
	double Tail=0.;
	if (!Terminal.IsEmpty()) for (int I=Samples.Num()-1;I>=0 && !Samples[I].Rank;--I) Tail+=Samples[I].H;
	auto Observe=[&](const auto& Rows,TArray<double>& To,bool End=false)
	{
		for (const auto& R:Rows)
		{
			const double Z=R.Dot(X)+(Baseline?R.Value:0.);
			const double W=End && !R.J.IsEmpty() && R.J[0].Column<N/2?
				FMath::Max(R.Weight,FMath::Min(.25,Tail*Tail)):R.Weight;
			Energy+=W*Z*Z;
			for (const auto& J:R.J) To[J.Column]+=J.Value*W*Z;
		}
	};
	Adj.Reserve(Samples.Num());
	for (const auto& S:Samples)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		auto& Z=Adj.AddDefaulted_GetRef();Z.Init(0.,N);
		Observe(Restoring?S.Anchor:S.Tracking,Z);
		if (!S.Flow.Action(X,U,Y,Baseline)) return false;
		S.Drift(X,Y);Swap(X,Y);
	}
	Seed.Init(0.,N);
	if (Restoring) Observe(ArrivalEnd,Seed);
	else Observe(Terminal,Seed,true);
	if (!FMath::IsFinite(Energy)) return false;
	for (int I=Samples.Num()-1;I>=0;--I)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		const auto& S=Samples[I];
		FromDrift.Init(0.,N);
		S.Transpose(Seed,FromDrift);
		if (!S.Flow.Pullback(Seed,Adjoint,Out)) return false;
		for (int J=0;J<N;++J) Seed[J]=Adjoint[J]+FromDrift[J]+Adj[I][J];
	}
	for (double G:Out) if (!FMath::IsFinite(G)) return false;
	return true;
}

// Exact reverse substitution for a thin collection of prescribed arrivals.
// With a few hard rows, columns of C*Phi are much cheaper than normal
// equations on all the authorized commands of the motion.
bool FWindowTape::Incoming(int Width,TArray<double>& Values,TArray<double>& Jacobian) const
{
	if (Compact)
	{
		Values=Compact->Value;
		return Valid && Compact->Expand(Width,Jacobian);
	}
	if (!Valid || Samples.IsEmpty() || Width<=0) return false;
	const int N=Samples[0].Flow.N;
	Values.Reset();Jacobian.Reset();
	TArray<double> X,Y,D;
	for (int I=0;I<=Samples.Num();++I)
	for (const auto& R:I==Samples.Num()?ArrivalEnd:Samples[I].Anchor)
	{
		Values.Add(R.Value);
		const int Slot=Jacobian.AddZeroed(Width);
		auto J=MakeArrayView(Jacobian).Slice(Slot,Width);
		X.Init(0.,N);
		for (auto E:R.J) X[E.Column]+=E.Value;
		for (int K=I-1;K>=0;--K)
		{
			if (Input::FNativePhase::Cancelled()) return false;
			D.Init(0.,N);
			Samples[K].Transpose(X,D);
			if (!Samples[K].Flow.Pullback(X,Y,J)) return false;
			for (int L=0;L<N;++L) X[L]=Y[L]+D[L];
		}
		for (double V:J) if (!FMath::IsFinite(V)) return false;
	}
	return !Values.IsEmpty();
}
}
