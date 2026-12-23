#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentActiveReactions.h"

namespace UE::UAI::BoneAuthoring::Dynamics::Projection
{
// Normal and shear see the same inverse mass. Eliminating the normal gives
// (D-bb'/a + l I)t=e-bc/a, n=(c-b't)/a. A slipping block has l>0
// and |t|=mu*n. Do not use an associated cone projection (it creates a
// normal speed during sliding). In a non-monotone, near-null block keep
// the outer unilateral iteration rather than amplifying a null load.
static bool ContactImpulse(double A,double B,double C,double Kx,double Ky,double W,
	double Rx,double Ry,double Required,double Floor,double Static,double Dynamic,
	double& N,double& X,double& Y,bool& Kinetic)
{
	if (!(W>0.) || !(Static>0.)) return false;
	const double Coupling=Kx*Kx+Ky*Ky;
	if (Coupling<=1.e-24*W*W || Static*Static*Coupling>=.81*W*W) return false;
	if (Floor>0.)
	{
		TangentImpulse(A,B,C,Rx-Kx*Floor,Ry-Ky*Floor,Static*Floor,Dynamic*Floor,X,Y,Kinetic);
		if (W*Floor+Kx*X+Ky*Y>=Required) { N=Floor; return true; }
	}
	if (Required<=0.) { N=X=Y=0.; Kinetic=false; return true; }
	const double Inv=1./W;
	A-=Kx*Kx*Inv;
	B-=Ky*Ky*Inv;
	C-=Kx*Ky*Inv;
	Rx-=Kx*Required*Inv;
	Ry-=Ky*Required*Inv;
	const double Trace=A+B,Det=A*B-C*C;
	if (!(Trace>0.) || !(Det>1.e-9*Trace*Trace)) return false;
	const double U=B*Rx-C*Ry,V=A*Ry-C*Rx;
	const double Base=(Required*Det-Kx*U-Ky*V)*Inv;
	if (Base>=Floor*Det && U*U+V*V<=Static*Static*Base*Base)
	{
		N=Base/Det; X=U/Det; Y=V/Det; Kinetic=false;
		return true;
	}
	if (Base>=0. && U*U+V*V<=Static*Static*Base*Base) return false;
	Kinetic=true;
	if (Dynamic<=0.) { N=Required*Inv; X=Y=0.; return N>=Floor; }
	// |adj(E+lI)r| = mu/a * (c det(E+lI)-b'adj(E+lI)r).
	// The numerator is affine in l, the denominator quadratic. Both
	// spectral bounds include the worst change of normal pressure.
	const double Len=FMath::Sqrt(Rx*Rx+Ry*Ry);
	const double Span=FMath::Sqrt(Coupling);
	const double Disc=FMath::Sqrt((A-B)*(A-B)+4.*C*C);
	double Lo=FMath::Max(0.,Len*(W/Dynamic-Span)/Required-.5*(Trace+Disc));
	double Hi=Len*(W/Dynamic+Span)/Required-.5*(Trace-Disc);
	if (!(Hi>0.) || !FMath::IsFinite(Hi)) return false;
	const double Linear=(Required*Trace-Kx*Rx-Ky*Ry)*Inv;
	const double Quadratic=Required*Inv;
	double L=Hi;
	for (int Iter=0;Iter<36;++Iter)
	{
		const double Px=U+L*Rx,Py=V+L*Ry;
		const double Norm=FMath::Sqrt(Px*Px+Py*Py);
		const double Residue=Dynamic*(Base+L*(Linear+L*Quadratic))-Norm;
		if (Norm>0. && FMath::Abs(Residue)<=Norm*1.e-12)
		{
			const double Scale=1./(Det+L*(Trace+L));
			X=Px*Scale; Y=Py*Scale;
			N=(Required-Kx*X-Ky*Y)*Inv;
			if (!(N>=Floor)) return false;
			if (Norm*Scale>Dynamic*N) { X=Px*(Dynamic*N/Norm); Y=Py*(Dynamic*N/Norm); }
			return true;
		}
		if (Residue<0.) Lo=L;
		else Hi=L;
		const double Slope=Norm>0. ? Dynamic*(Linear+2.*L*Quadratic)-(Px*Rx+Py*Ry)/Norm : 0.;
		const double Next=Slope>0.?L-Residue/Slope:Lo;
		L=(Next>Lo && Next<Hi && Iter<10)?Next:.5*(Hi+Lo);
	}
	return false;
}
// Factor the active hard rows first. The inverse mass of a contact
// direction can be quite different once a stop is carrying load.
// D = diag(W_hh)^(-1/2), L L^T = D W_hh D, C = L^-1 D W_hc.
// Contact sweeps then see W_cc - C^T C. Hard reactions follow from
// the same factor. No joint is frozen outside this predictor.
bool Condense(FStep& Step,TArray<FRow>& Rows,TConstArrayView<int32> Set)
{
	constexpr int MaxStops=128,MaxLoads=96;
	int Hard[MaxStops],Load[MaxLoads];
	double D[MaxStops],Q[MaxStops],New[MaxLoads],Miss[MaxLoads];
	int Count=0,M=0;
	for (int I:Set)
	{
		const auto& R=Rows[I];
		if (R.Compliant() || R.Effective<=0. || (!R.Bilateral && R.Impulse<=0.)) continue;
		if (R.Category==FRow::ECategory::Contact)
		{
			const int Width=R.MuStatic>0.?3:1;
			if (M+Width>MaxLoads) return false;
			for (int K=0;K<Width;++K)
			{
				if (Rows[I+K].Effective<0.) return false;
				Load[M++]=I+K;
			}
		}
		else if (R.Category!=FRow::ECategory::Friction)
		{
			if (Count==MaxStops) return false;
			Hard[Count++]=I;
		}
	}
	if (!Count || !M) return false;
	++Step.ReducedTrials;
	Step.BlockWork.SetNumUninitialized((Count+M)*Count+M*M,EAllowShrinking::No);
	double* L[MaxStops],*C[MaxLoads],*W[MaxLoads];
	auto Inner=[](const double* RESTRICT X,const double* RESTRICT Y,int N)
	{
		double Value=0.;
		for (int K=0;K<N;++K) Value+=X[K]*Y[K];
		return Value;
	};
	int Rank=0;
	for (int Row=0;Row<Count;++Row)
	{
		const int K=Hard[Row];
		const auto& R=Rows[K];
		double* T=Step.BlockWork.GetData()+Rank*Count;
		const double Scale=1./FMath::Sqrt(R.Effective);
		double Pivot=1.,Rhs=Scale*(R.Target-R.Dot(Step.Predicted));
		for (int J=0;J<Rank;++J)
		{
			const double Value=(Step.Mobility(R,Rows[Hard[J]])*Scale*D[J]-Inner(T,L[J],J))*L[J][J];
			T[J]=Value;
			Pivot-=Value*Value;
			Rhs-=Value*Q[J];
		}
		// Omitted dependent rows are checked by the uncondensed solver.
		if (Pivot<1.e-6) continue;
		Hard[Rank]=K;
		D[Rank]=Scale;
		L[Rank]=T;
		T[Rank]=1./FMath::Sqrt(Pivot);
		Q[Rank]=Rhs*T[Rank];
		++Rank;
	}
	if (!Rank) return false;
	for (int I=0;I<M;++I)
	{
		const auto& R=Rows[Load[I]];
		C[I]=Step.BlockWork.GetData()+(Count+I)*Count;
		W[I]=Step.BlockWork.GetData()+(Count+M)*Count+I*M;
		New[I]=R.Impulse;
		double Error=R.Target-R.Dot(Step.Predicted);
		for (int J=0;J<Rank;++J)
		{
			C[I][J]=(Step.Mobility(R,Rows[Hard[J]])*D[J]-Inner(C[I],L[J],J))*L[J][J];
			Error-=C[I][J]*Q[J];
		}
		Miss[I]=Error;
		for (int J=0;J<=I;++J)
			W[I][J]=W[J][I]=Step.Mobility(R,Rows[Load[J]])-Inner(C[I],C[J],Rank);
	}
	// Guard near-null directions of this predictor only. The final
	// uncondensed equations use the original mass and friction disks.
	auto Shift=[&](int I,double Value)
	{
		const double Delta=Value-New[I];
		if (!Delta) return;
		for (int J=0;J<M;++J) Miss[J]-=Delta*W[I][J];
		New[I]=Value;
	};
	for (int Pass=0;Pass<6;++Pass)
	{
		double Change=0.;
		for (int I=0;I<M;++I)
		{
			const auto& R=Rows[Load[I]];
			const double A=FMath::Max(W[I][I],R.Effective/2048.);
			const double Next=FMath::Max(R.Impact,New[I]+Miss[I]/A);
			Change=FMath::Max(Change,FMath::Abs(Next-New[I])*A);
			Shift(I,Next);
			if (R.MuStatic<=0.) continue;
			const int X=I+1,Y=I+2;
			const double U=W[X][X]+Rows[Load[X]].Effective/4096.;
			const double V=W[Y][Y]+Rows[Load[Y]].Effective/4096.;
			const double B=W[X][Y];
			double Px,Py;
			bool Slip;
			const double Rx=Miss[X]+U*New[X]+B*New[Y],Ry=Miss[Y]+V*New[Y]+B*New[X];
			const double Kx=W[I][X],Ky=W[I][Y];
			const double Required=Miss[I]+A*Next+Kx*New[X]+Ky*New[Y];
			double Pressure;
			if (ContactImpulse(U,V,B,Kx,Ky,A,Rx+Kx*Next,Ry+Ky*Next,Required,R.Impact,
				R.MuStatic,R.Mu,Pressure,Px,Py,Slip))
			{
				Change=FMath::Max(Change,FMath::Abs(Pressure-Next)*A);
				Shift(I,Pressure);
			}
			else TangentImpulse(U,V,B,Rx,Ry,R.MuStatic*Next,R.Mu*Next,Px,Py,Slip);
			Change=FMath::Max3(Change,U*FMath::Abs(Px-New[X]),V*FMath::Abs(Py-New[Y]));
			Shift(X,Px);Shift(Y,Py);
			I+=2;
		}
		if (Change<=1.e-11) break;
	}
	double Independent=0.,Work=0.,Alpha=1.;
	bool Pressurizing=false;
	auto Energy=[&](const FRow& R,double Delta)
	{
		Independent+=R.Effective*Delta*Delta;
		Work+=Delta*(R.Target-R.Dot(Step.Predicted));
	};
	for (int I=0;I<M;++I)
	{
		const auto& R=Rows[Load[I]];
		const double Delta=New[I]-R.Impulse;
		Pressurizing|=Delta>0. && R.Category==FRow::ECategory::Contact;
		Energy(R,Delta);
		Work-=Delta*Miss[I];
		for (int J=0;J<Rank;++J) Q[J]-=C[I][J]*Delta;
	}
	for (int I=Rank-1;I>=0;--I)
	{
		const auto& R=Rows[Hard[I]];
		Q[I]*=L[I][I];
		for (int J=0;J<I;++J) Q[J]-=Q[I]*L[I][J];
		Q[I]*=D[I];
		Energy(R,Q[I]);
		if (!R.Bilateral && Q[I]<0.) Alpha=FMath::Min(Alpha,-R.Impulse/Q[I]);
	}
	const double MinEnergy=(Pressurizing?1./2048.:1.e-5)*Independent;
	if (!(Work>MinEnergy) || !FMath::IsFinite(Work)) return false;
	ReleaseBounds(Rank,Step.Predicted,D,Work,MinEnergy,Alpha,
		[&](int I)->const FRow& {return Rows[Hard[I]];},
		[&](int I)->double& {return Q[I];},
		[&](int I,int J){return I==J?1./L[I][I]:L[I][J];});
	if (Alpha<1.e-7) return false;
	for (int I=0;I<M;++I)
	{
		auto& R=Rows[Load[I]];
		const double Value=R.Impulse+Alpha*(New[I]-R.Impulse);
		Step.Reaction(FStep::ViaCondensed,Load[I],R,Value);
		Apply(R,Value,Step.Predicted);
	}
	for (int I=0;I<Rank;++I)
	{
		auto& R=Rows[Hard[I]];
		const double Total=R.Impulse+Alpha*Q[I];
		Apply(R,R.Bilateral?Total:FMath::Max(0.,Total),Step.Predicted);
	}
	++Step.ReducedSteps;
	return true;
}
}
