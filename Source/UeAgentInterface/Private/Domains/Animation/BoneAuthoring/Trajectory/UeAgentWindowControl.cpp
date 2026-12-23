#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentWindowDynamics.h"
#include "Algo/BinarySearch.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
void FCommandWindow::Partition(TArray<double> Events,int32 Motors)
{
	Width=Motors;
	Nodes.Reset();Nodes.Add(Begin);
	Events.Sort();Events.Add(End);
	for (double E:Events)
	{
		const double From=Nodes.Last();
		if (E>End || E-From<=1.e-10) continue;
		const int K=FMath::Max(1,FMath::CeilToInt((E-From)/.1-1.e-10));
		for (int I=1;I<K;++I) Nodes.Add(From+(E-From)*(double(I)/K));
		Nodes.Add(E);
	}
	if (Nodes.Num()==2) Nodes.Insert(.5*(Begin+End),1);
	Values.Init(0.,Width*Nodes.Num());
}

void FCommandWindow::Extend(double Earlier,const TArray<double>& Events)
{
	if (Earlier>=Begin) return;
	// Only the new left interval gets a basis. The old left cap used
	// to be implicit. It is now an interior knot, explicitly zero,
	// so the inherited hats and the guide have identical support.
	FCommandWindow Prefix;
	Prefix.Begin=Earlier;
	Prefix.End=Begin;
	Prefix.Partition(Events,Width);
	Prefix.Nodes.Pop(EAllowShrinking::No);
	if (Values.Num()>=Width)
		for (int J=0;J<Width;++J) Values[J]=0.;
	Nodes.Insert(Prefix.Nodes,0);
	Values.InsertZeroed(0,Width*Prefix.Nodes.Num());
	Begin=Earlier;
}

void FCommandWindow::Allocate(FCoupledControl& Drive,double Time,FCommandMap& Map) const
{
	Map.Columns.Reset();Map.Rank=0;
	const int M=Drive.All.Num();
	if (!M || Width!=M || Time<=Begin || Time>=End || Nodes.Num()<2) return;
	const int L=Algo::UpperBound(Nodes,Time)-1;
	if (L<0 || L+1>=Nodes.Num()) return;
	Map.Left=L*M;Map.Right=(L+1)*M;
	Map.SupportSpan=Nodes[L+1]-Nodes[L];
	const double B=(Time-Nodes[L])/Map.SupportSpan;
	const double A=1.-B;
	// The end caps vanish on a numerical window boundary. Source
	// activation comes from the actual signal at this time, never from
	// a missing target extrapolated from a neighbouring interval.
	const double Left=L==0?0.:A, Right=L+2==Nodes.Num()?0.:B;
	TArray<double> Basis,Unit,Envelope;
	Envelope.Init(0.,M);
	TBitArray<> Enabled(false,M);
	for (int I=0;I<M;++I)
	{
		const auto& P=Drive.All[I];
		if (!(P.Low<P.High) || P.Owner->Fractions.ContainsByPredicate([&](const auto& T){return T.Motor==P.Index;})) continue;
		if (Restricted && !P.Owner->Motors[P.Index].Gears.ContainsByPredicate([&](const auto& G){return Axes.Contains(G.Coordinate);})) continue;
		Enabled[I]=true;
	}
	for (const auto& C:Drive.Channels)
	{
		const auto& S=*C.Signal;
		if (S.Secondary || S.EffortOnly || S.Weight<=0. ||
			(S.Error.IsNearlyZero(1.e-14) && S.Rate.IsNearlyZero(1.e-14) && S.Speed.IsNearlyZero(1.e-14))) continue;
		for (int K=0;K<3;++K)
		{
			Unit.Init(0.,M);
			double Max=0.;
			const auto& Port=C.Owner->Ports[S.Port];
			for (int I=S.First;I<S.Last;++I)
			{
				const auto& O=C.Owner->Observations[I];
				if (!O.Authorized || O.J[K]==0.) continue;
				for (const auto& P:Port.Projection[O.Axis])
				{
					const int Offset=Drive.Returns[C.First].Motor;
					const int J=Offset-Drive.All[Offset].Index+P.Motor;
					if (!Enabled[J]) continue;
					Unit[J]+=P.Factor*O.J[K];
					Max=FMath::Max(Max,FMath::Abs(Unit[J]));
				}
			}
			if (!(Max>0.)) continue;
			for (int I=0;I<M;++I) if (Unit[I]!=0.)
			{
				Unit[I]/=Max;
				Envelope[I]=FMath::Max(Envelope[I],FMath::Min(1.,S.Weight));
			}
			Allocation::Protect(Basis,Unit);
		}
	}
	Map.Rank=Basis.Num()/M;
	if (!Map.Rank) return;
	TArray<double> Adjust;
	Adjust.Init(0.,M);
	for (int J=0;J<M;++J) if (Envelope[J]>0.)
	{
		auto& Col=Map.Columns.AddDefaulted_GetRef();
		Col.Motor=J;Col.A=Left;Col.B=Right;
		Col.Direction.Init(0.,M);
		for (int K=0;K<Basis.Num();K+=M)
		{
			const double X=Basis[K+J]*Envelope[J];
			if (X!=0.) for (int I=0;I<M;++I) Col.Direction[I]+=Basis[K+I]*X;
		}
		const double U=Left*Values[Map.Left+J]+Right*Values[Map.Right+J];
		if (U!=0.) for (int I=0;I<M;++I) Adjust[I]+=U*Col.Direction[I];
	}
	// A one-sided transmission is still unilateral. The bounded primary
	// solve below includes the new RHS, its guards and the hold layer.
	for (int I=0;I<M;++I) if (Adjust[I]!=0.)
	{
		const auto& P=Drive.All[I];
		if ((P.High<=0. && Adjust[I]>0.) || (P.Low>=0. && Adjust[I]<0.))
		{
			for (auto& Col:Map.Columns) Col.Direction[I]=0.;
			continue;
		}
		Drive.Input[I]+=Adjust[I];
	}
}

double FCommandWindow::Penalty(TConstArrayView<double> U,TArrayView<double> Gradient) const
{
	double Cost=0.;
	const double T=FMath::Max(1.e-8,End-Begin);
	for (int I=1;I<Nodes.Num();++I)
	{
		const double W=(Nodes[I]-Nodes[I-1])/T;
		for (int J=0;J<Width;++J)
		{
			const int R=Width*I+J,L=R-Width;
			const double D=U[R]-U[L], Hold=5.e-4*W, Smooth=1.e-4/W;
			Cost+=Hold*(U[L]*U[L]+U[R]*U[R])+Smooth*D*D;
			if (Gradient.Num())
			{
				if (I>1) Gradient[L]+=Hold*U[L]-Smooth*D;
				if (I+1<Nodes.Num()) Gradient[R]+=Hold*U[R]+Smooth*D;
			}
		}
	}
	return Cost;
}
}
