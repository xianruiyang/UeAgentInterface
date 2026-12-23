#include "Domains/Animation/BoneAuthoring/Physics/UeAgentDurationResponse.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
double FDurationResponse::Material(const FPressureColumn& Pad,double Speed,double H)
{
	// p=h A(delta) P(delta) b(speed), delta=-g-h*speed.
	const double D=-Pad.Gap-H*Speed;
	if (!(D>0. && D<Pad.Law.Stroke)) return 0.;
	const auto Tip=Pad.Law.Sample(D);
	const double A=Pad.Area+Pad.AreaSlope*D;
	const double Gain=FMath::Max(0.,1.-Pad.Law.Damping*Speed);
	// At fixed closing speed the loaded duration is H minus the
	// arrival time. Its derivative w.r.t. H remains one.
	return H*Gain*(A*Tip.Pressure-H*Pad.LoadedFraction(D)*Speed*(A*Tip.Slope+Pad.AreaSlope*Tip.Pressure));
}

bool FDurationResponse::Before(FReactionBranch& Branch,const FRow& Stop,TConstArrayView<double> Off,TArray<double>& Drift) const
{
	const int N=Model.Axes.Num();
	if (Off.Num()!=N || Tau.Num()!=N || (!Extra.IsEmpty() && Extra.Num()!=N) ||
		!Step.DrivenAxes.IsEmpty() || !Step.Anchors.IsEmpty() || !Branch.Factor()) return false;
	const int Skip=Branch.Block.IndexOfByPredicate([&](const FReactionRows::FItem& A){return A.Row==&Stop;});
	if (Skip<0) return false;
	TArray<double> V;
	V.SetNumUninitialized(N);
	Drift.SetNumUninitialized(N);
	for (int I=0;I<N;++I)
	{
		const auto& A=Model.Axes[I];
		V[I]=Branch.Rates[I]+Off[I];
		// H = M + h D + h^2 K, b = h f - h^2 K v0 + pulse.
		Drift[I]=Step.Net[I]+H*Tau[I]+(Extra.IsEmpty()?0.:Extra[I])
			-H*(H*A.K*From.V[I]+(A.D+2.*H*A.K)*(V[I]-From.V[I]));
	}
	for (const auto& A:Model.Elements)
	{
		double DV=0.;
		for (const auto& G:A.Gears)
			DV+=G.Ratio*(H*A.K*From.V[G.Coordinate]+(A.D+2.*H*A.K)*(V[G.Coordinate]-From.V[G.Coordinate]));
		for (const auto& G:A.Gears) Drift[G.Coordinate]-=H*G.Ratio*DV;
	}
	for (const auto& T:Step.Sheet.Terms)
	{
		double R=0.;
		for (int K=T.Begin;K<T.End;++K)
		{
			const auto A=Step.Sheet.Entries[K];
			R+=A.X*(V[A.I]-From.V[A.I]);
		}
		R=R*(1.+T.Beta)+T.Bias;
		for (int K=T.Begin;K<T.End;++K)
		{
			const auto A=Step.Sheet.Entries[K];
			Drift[A.I]-=A.X*R;
		}
	}
	Step.Solve(Model,Drift);
	TArray<double> X,Unit,Load;
	Branch.Evaluate(Drift,{},X);
	for (int I=0;I<X.Num();++I)
	{
		const auto& B=Branch.Block[I];
		const FRow& R=*B.Row;
		X[I]=-X[I];
		if (I==Skip || R.Category==FRow::ECategory::Friction) continue;
		// For an active geometric row the end lies on phi(q+h*v)=0.
		// Its tangent condition is J*(v+h*dv/dh)=0. Freeze the
		// converged normal here; actual trials re-evaluate the complete
		// ellipsoid and choose the correct side of a piecewise knot.
		if (R.Region || R.Envelope)
		{
			X[I]-=B.Scale*R.Dot(V);
			continue;
		}
		if (R.Compliant() && R.SoftSlope>0.)
			X[I]+=B.Scale*R.SoftSlope*Material(R.Pad,R.Dot(V)-R.BoundarySpeed,H);
		else X[I]+=B.Scale*(R.Compliant()?R.Pad.StopTangent(H):R.BoundarySpeed-R.Target);
	}
	// Delete precisely the new reaction from the bordered system.
	// Other active constraints remain in the response.
	Unit.Init(0.,X.Num()); Unit[Skip]=1.;
	if (!Branch.Solve(X) || !Branch.Solve(Unit) || !(Unit[Skip]>1.e-12)) return false;
	const double Eta=X[Skip]/Unit[Skip];
	for (int I=0;I<X.Num();++I) X[I]-=Eta*Unit[I];
	Branch.Apply(X,Load);
	for (int I=0;I<N;++I) Drift[I]+=V[I]+Load[I];
	return true;
}

double FDurationResponse::Guarded(double Estimate,double Initial,double StartRate,double Exit,double EndRate,double H,bool& Used)
{
	Used=false;
	if (!(Initial>0. && Exit<0. && EndRate<0. && Estimate>0. && Estimate<1.)) return Estimate;
	// Hermite in trial duration. Insist on a single descending crossing.
	// A fold or another root invalidates this acceleration, never the sweep.
	const double C=StartRate+EndRate-2.*(Exit-Initial);
	const double B=Exit-Initial-StartRate-C;
	auto Rate=[&](double U){return StartRate+U*(2.*B+3.*C*U);};
	if (C<0.)
	{
		const double Top=-B/(3.*C);
		if (Top>0. && Top<1. && Rate(Top)>0.) return Estimate;
	}
	double U=Estimate,L=0.,R=1.;
	for (int I=0;I<6;++I)
	{
		const double G=Initial+U*(StartRate+U*(B+C*U));
		if (FMath::Abs(G)<1.e-13*(Initial-Exit)) break;
		if (G>0.) L=U;else R=U;
		const double D=Rate(U);
		const double Next=D<0.?U-G/D:0.;
		U=Next>L && Next<R ? Next :.5*(L+R);
	}
	if (!(U>0. && U<1. && (1.-U)*H>1.e-9 && FMath::Abs(U-Estimate)<.35*FMath::Min(Estimate,1.-Estimate)))
		return Estimate;
	Used=true;
	return U;
}
}
