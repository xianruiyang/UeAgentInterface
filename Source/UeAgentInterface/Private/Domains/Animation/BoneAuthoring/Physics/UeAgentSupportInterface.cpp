#include "Domains/Animation/BoneAuthoring/Physics/UeAgentReactionBranch.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Exact Schur re-solve after a release. Nonlinear surface refits, impacts
// and frictional branch changes use the full solver. In particular an
// arriving row cannot be omitted just because its old multiplier was zero.
bool FSupportInterface::Build(TConstArrayView<FRow> Constraints,int Width)
{
	Active.Reset();
	for (int I=0;I<Constraints.Num();++I)
	{
		const auto& R=Constraints[I];
		if (R.Category==FRow::ECategory::Retained || R.Category==FRow::ECategory::Lock) continue;
		if (R.Region || R.Envelope || R.Arrival || R.Impact>0. || R.Compliant() ||
			R.Category==FRow::ECategory::Friction || R.MuStatic>0. || R.Mu>0.) return false;
		if (!(R.Impulse>0.) && !R.Bilateral) continue;
		if (!(R.Effective>0.) || R.Response.Num()!=Width || R.J.IsEmpty()) return false;
		Active.Add(I);
	}
	const int K=Active.Num();
	if (!K || K>32 || 3*K>Width) return false;
	W.SetNumUninitialized(K*K);
	for (int I=0;I<K;++I)
		for (int J=0;J<K;++J)
			W[I*K+J]=Constraints[Active[I]].Dot(Constraints[Active[J]].Response);
	return true;
}

bool FSupportInterface::Predict(TConstArrayView<FRow> Constraints,TConstArrayView<double> Speed,
	TConstArrayView<double> Change,const FState& Start,double Duration,
	TArray<double>& Correction,FCosts& Cost)
{
	if (Speed.Num()!=Change.Num()) return false;
	if (!W.Num())
	{
		const double Begin=FPlatformTime::Seconds();
		const bool Built=Build(Constraints,Speed.Num());
		Cost.SetupTime+=FPlatformTime::Seconds()-Begin;
		++Cost.Builds;
		if (!Built) return false;
	}
	const double Time=FPlatformTime::Seconds();
	const int K=Active.Num();
	Cost.Rows+=K;
	Values.SetNumUninitialized(K);
	Loads.SetNumUninitialized(K);
	uint32 Released=0;
	for (int I=0;I<K;++I)
	{
		const auto& R=Constraints[Active[I]];
		double B=R.Target-R.Dot(Speed)-R.Dot(Change);
		for (int J=0;J<K;++J) B+=W[I*K+J]*Constraints[Active[J]].Impulse;
		Values[I]=B;
	}
	for (int Pass=0;Pass<=K;++Pass)
	{
		if (!Ready || Released!=Mask)
		{
			Rows.Reset();
			for (int I=0;I<K;++I) if (!(Released&(1u<<I))) Rows.Add(I);
			const int N=Rows.Num();
			Factor.Matrix.SetNumUninitialized(N*N);
			for (int I=0;I<N;++I) for (int J=0;J<N;++J) Factor.Matrix[I*N+J]=W[Rows[I]*K+Rows[J]];
			Mask=Released;
			Ready=!N || Factor.Factor(N);
			if (!Ready) {++Cost.Rejected;return false;}
		}
		Rhs.Reset(Rows.Num());
		for (int I:Rows) Rhs.Add(Values[I]);
		if (!Rows.IsEmpty() && !Factor.Solve(Rhs,false)) {++Cost.Rejected;return false;}
		Cost.Products+=Rows.Num()*Rows.Num();
		Loads.Init(0.,K);
		uint32 Before=Released;
		for (int I=0;I<Rows.Num();++I)
		{
			const int Slot=Rows[I];
			Loads[Slot]=Rhs[I];
			if (!Constraints[Active[Slot]].Bilateral && Rhs[I]<0.) Released|=1u<<Slot;
		}
		if (Before==Released) break;
	}
	const double Back=FPlatformTime::Seconds();
	Cost.SolveTime+=Back-Time;
	Correction.Init(0.,Speed.Num());
	for (int I=0;I<K;++I)
	{
		const auto& R=Constraints[Active[I]];
		const double D=Loads[I]-R.Impulse;
		if (D!=0.) for (int J=0;J<Speed.Num();++J) Correction[J]+=D*R.Response[J];
	}
	++Cost.BackSolves;
	Values.SetNumUninitialized(Speed.Num());
	bool Valid=true;
	for (int J=0;J<Speed.Num();++J)
	{
		Values[J]=Speed[J]+Change[J]+Correction[J];
		Valid&=FMath::IsFinite(Values[J]);
	}
	int Cursor=0;
	for (int I=0;I<Constraints.Num() && Valid;++I)
	{
		const auto& R=Constraints[I];
		if (R.Category==FRow::ECategory::Retained || R.Category==FRow::ECategory::Lock) continue;
		const double Load=Cursor<K && Active[Cursor]==I?Loads[Cursor++]:0.;
		const double E=R.Error(Start,Duration,Values);
		Valid=FMath::IsFinite(E) && (R.Bilateral || Load>0.?FMath::Abs(E):E)<=1.e-10;
	}
	Cost.ReturnTime+=FPlatformTime::Seconds()-Back;
	if (Valid) ++Cost.Used; else ++Cost.Rejected;
	return Valid;
}
}
