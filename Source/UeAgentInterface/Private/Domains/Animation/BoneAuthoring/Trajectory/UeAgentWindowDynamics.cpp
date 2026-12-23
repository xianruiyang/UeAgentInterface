#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentWindowDynamics.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentReactionBranch.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace Window
{
static FVector JLeft(FVector W,FVector V)
{
	const double A=W.SizeSquared(),S=FMath::Sqrt(A);
	const double B=A<1.e-8?.5-A/24.:(1.-FMath::Cos(S))/A;
	const double C=A<1.e-8?1./6.-A/120.:(S-FMath::Sin(S))/(A*S);
	return V+B*(W^V)+C*(W^(W^V));
}

static FVector ErrorColumn(const FCoupledControl::FChannel& C,FVector V)
{
	if (!C.Signal->Log) return V;
	const auto& E=C.Signal->Error;
	return V+.5*(E^V)+C.Coefficient*(E^(E^V));
}

// The support equation sees the velocity including the response of
// BOTH bounded drive stages to a change in the reaction. Its factors
// are shared by all state and actuator columns of this accepted sample.
struct FLocal
{
	FCoupledControl& S;
	double ResponseTime;
	FLocal(FCoupledControl& Value,double Span):S(Value),ResponseTime(FMath::Max(Value.H,Span)){}
	FReactionRows Branch;
	TArray<TArray<double>> Influence;
	FPivotedSystem Schur;
	TArray<double> Motor,Change,Active,Hold,Free,Rhs;
	bool MotorStep(TArray<double>& V,TConstArrayView<double> A={},TConstArrayView<double> B={})
	{
		if (!S.All.Num()) return true;
		if (!S.Differential(V,Motor,false,A,B)) return false;
		S.Response(Motor,Change);
		for (int I=0;I<V.Num();++I) V[I]+=S.H*Change[I];
		return true;
	}

	bool Prepare(TConstArrayView<FRow> Rows)
	{
		Branch.Collect(Rows,S.Step->Predicted);
		const int K=Branch.Block.Num();
		if (!K) return true;
		if (K>96) return false;
		Schur.Matrix.SetNumUninitialized(K*K);
		for (int J=0;J<K;++J)
		{
			const auto& A=Branch.Block[J];
			auto& V=Influence.AddDefaulted_GetRef();
			V.Init(0.,S.State->V.Num());
			for (auto E:A.Row->J) V[E.Column]+=A.Scale*E.Value;
			S.Step->Solve(*S.Model,V);
			if (!MotorStep(V)) return false;
			for (int I=0;I<K;++I)
				Schur.Matrix[I*K+J]=Branch.Residual(I,V,I==J?A.Scale:0.,Branch.Block[I].Parent==J?A.Scale:0.);
		}
		// Accidental dependent normals at a support change can have
		// unlimited changes of impulse for a finite motion. Regularize
		// only the scaled *search* columns when the knot spans several
		// physical steps. The forward complementarity solve is unaltered.
		if (ResponseTime>S.H)
			for (int I=0;I<K;++I) Schur.Matrix[I*K+I]+=1.e-5*(1.-S.H/ResponseTime);
		return Schur.Factor(K);
	}

	void Support(TArray<double>& V,int Axis,TConstArrayView<double> Q={})
	{
		if (!Influence.Num()) return;
		Branch.Evaluate(V,{},Rhs);
		for (int I=0;I<Rhs.Num();++I)
		{
			const auto& A=Branch.Block[I];
			// A displaced seam can change its impact time. Requiring its
			// entire positional differential to disappear inside a single
			// CCD microstep cascades spurious 1/h sensitivities. Let the
			// perturbation close over the actual support of this command.
			if (A.Row->Category==FRow::ECategory::Friction) continue;
			if (!Q.IsEmpty()) Rhs[I]+=A.Scale*A.Row->Dot(Q)/ResponseTime;
			else if (Axis>=0)
				for (const auto E:A.Row->J) if (E.Column==Axis) Rhs[I]+=A.Scale*E.Value/ResponseTime;
		}
		if (!Schur.Solve(Rhs,false)) return;
		for (int I=0;I<Rhs.Num();++I)
			if (Rhs[I]!=0.) for (int K=0;K<V.Num();++K) V[K]-=Influence[I][K]*Rhs[I];
	}

	// M+hD+h^2 K already includes the passive elements, prescribed
	// coordinates and fixed anchors. Differentiate their RHS as well.
	bool Column(int Axis,bool Position,TConstArrayView<double> Request)
	{
		const int N=S.State->V.Num(), M=S.All.Num();
		const auto& Model=*S.Model;
		const auto& Step=*S.Step;
		Free.Init(0.,N);
		Active.Init(0.,M);Hold.Init(0.,M);
		if (Axis<0) Active=TArray<double>(Request);
		else
		{
			const auto& A=Model.Axes[Axis];
			const double H=S.H;
			Free[Axis]-=H*(Position?A.K:A.D+Step.CatchGain(Axis)+H*A.K);
			for (const auto& E:Model.Elements)
			{
				double Slope=0.;
				for (const auto& G:E.Gears) if (G.Coordinate==Axis) Slope+=G.Ratio;
				if (Slope!=0.) for (const auto& G:E.Gears)
					Free[G.Coordinate]-=G.Ratio*Slope*H*(Position?E.K:E.D+H*E.K);
			}
			for (const auto& T:Step.Sheet.Terms)
			{
				double Slope=0.;
				for (int K=T.Begin;K<T.End;++K) if (Step.Sheet.Entries[K].I==Axis) Slope+=Step.Sheet.Entries[K].X;
				if (Slope==0.) continue;
				for (int K=T.Begin;K<T.End;++K)
				{
					const auto& E=Step.Sheet.Entries[K];
					Free[E.I]-=Slope*E.X*(Position?T.Beta/H:1.);
				}
			}
			Step.Solve(Model,Free);
			if (!Position && !Step.Prescribed[Axis])
			{
				Free[Axis]+=1.;
				for (const auto& Anchor:Step.Anchors) Anchor.AddTo(Free,-Anchor.Read(Free));
			}
			if (Position) for (const auto& C:S.Channels)
			{
				const auto& T=*C.Signal;
				if (T.EffortOnly || T.RateOnly) continue;
				FVector J(0.);
				for (int I=T.First;I<T.Last;++I)
				{
					const auto& O=C.Owner->Observations[I];
					if (O.Axis==Axis) J+=O.J;
				}
				if (J.IsZero()) continue;
				const auto V=ErrorColumn(C,J);
				auto& D=T.Secondary?Hold:Active;
				for (int I=C.First;I<C.Last;++I)
				{
					const auto& R=S.Returns[I];
					D[R.Motor]-=R.Stiffness|V;
				}
			}
		}
		if (!MotorStep(Free,Active,Hold)) return false;
		Support(Free,Position?Axis:-1);
		for (double V:Free) if (!FMath::IsFinite(V)) return false;
		return true;
	}

	// Batched forward substitution uses the same passive RHS, anchors,
	// bounded motors and support factor as the individual state columns.
	// Each vector includes velocity followed by position in the chart.
	bool Advance(TConstArrayView<double> X,TConstArrayView<double> Request)
	{
		const int N=S.State->V.Num();
		const auto& Model=*S.Model;
		const auto& Step=*S.Step;
		const double H=S.H;
		const auto Q=X.Slice(N,N);
		Free.SetNumUninitialized(N);
		for (int I=0;I<N;++I)
		{
			const auto& A=Model.Axes[I];
			Free[I]=-H*(A.K*Q[I]+(A.D+Step.CatchGain(I)+H*A.K)*X[I]);
		}
		for (const auto& E:Model.Elements)
		{
			double Slope=0.;
			for (const auto& G:E.Gears)
				Slope+=G.Ratio*(E.K*Q[G.Coordinate]+(E.D+H*E.K)*X[G.Coordinate]);
			for (const auto& G:E.Gears) Free[G.Coordinate]-=G.Ratio*Slope*H;
		}
		for (const auto& T:Step.Sheet.Terms)
		{
			double Slope=0.;
			for (int K=T.Begin;K<T.End;++K)
			{
				const auto& E=Step.Sheet.Entries[K];
				Slope+=E.X*(X[E.I]+T.Beta*Q[E.I]/H);
			}
			for (int K=T.Begin;K<T.End;++K)
			{
				const auto& E=Step.Sheet.Entries[K];
				Free[E.I]-=Slope*E.X;
			}
		}
		Step.Solve(Model,Free);
		for (int I=0;I<N;++I) if (!Step.Prescribed[I]) Free[I]+=X[I];
		for (const auto& Anchor:Step.Anchors) Anchor.AddTo(Free,-Anchor.Read(Free));
		Active.Reset();Active.Append(Request.GetData(),Request.Num());
		Hold.Init(0.,S.All.Num());
		for (const auto& C:S.Channels)
		{
			const auto& T=*C.Signal;
			if (T.EffortOnly || T.RateOnly) continue;
			FVector J(0.);
			for (int I=T.First;I<T.Last;++I)
			{
				const auto& O=C.Owner->Observations[I];
				J+=O.J*Q[O.Axis];
			}
			if (J.IsZero()) continue;
			const auto V=ErrorColumn(C,J);
			auto& D=T.Secondary?Hold:Active;
			for (int I=C.First;I<C.Last;++I)
			{
				const auto& R=S.Returns[I];
				D[R.Motor]-=R.Stiffness|V;
			}
		}
		if (!MotorStep(Free,Active,Hold)) return false;
		Support(Free,-1,Q);
		return true;
	}
};
}

void FWindowSlice::Drift(TConstArrayView<double> Old,TArrayView<double> X) const
{
	const int N=Flow.N/2;
	for (int I=0;I<N;++I) X[N+I]+=Old[N+I]+H*X[I];
	for (const auto& P:Spins)
	{
		FVector Q(0.),V(0.);
		for (int K=0;K<3;++K) if (P.Axis[K]>=0) {Q[K]=Old[N+P.Axis[K]];V[K]=X[P.Axis[K]];}
		const auto E=ExpRotation(P.Turn).RotateVector(Q)-Q+H*(Window::JLeft(P.Turn,V)-V);
		for (int K=0;K<3;++K) if (P.Axis[K]>=0) X[N+P.Axis[K]]+=E[K];
	}
}

void FWindowSlice::Transpose(TArrayView<double> Next,TArrayView<double> Carry) const
{
	const int N=Flow.N/2;
	for (int I=0;I<N;++I) {Carry[N+I]+=Next[N+I];Next[I]+=H*Next[N+I];}
	for (const auto& P:Spins)
	{
		FVector V(0.);
		for (int K=0;K<3;++K) if (P.Axis[K]>=0) V[K]=Next[N+P.Axis[K]];
		const auto Q=ExpRotation(P.Turn).UnrotateVector(V)-V,W=H*(Window::JLeft(-P.Turn,V)-V);
		for (int K=0;K<3;++K) if (P.Axis[K]>=0) {Carry[N+P.Axis[K]]+=Q[K];Next[P.Axis[K]]+=W[K];}
	}
}

bool FWindowSlice::Build(FCoupledControl& Drive,TConstArrayView<FRow> Rows,const FCommandMap& Map,double At,bool NeedTracking,FArrivalSweep* Advance)
{
	const auto& Model=*Drive.Model;
	const auto& Step=*Drive.Step;
	const int N=Model.Axes.Num();
	if (!N || Step.Predicted.Num()!=N || Step.Prescribed.Num()!=N) return false;
	Time=At;H=Drive.H;Rank=Map.Rank;Flow.N=N*2;
	for (const auto& L:Model.Links) if (L.Tangent)
	{
		auto& Spin=Spins.AddDefaulted_GetRef();
		for (int J:L.Axes) if (!Model.Axes[J].Slide)
		{
			const int K=Model.Axes[J].Dimension;
			Spin.Axis[K]=J;
			Spin.Turn[K]=H*Step.Predicted[J];
		}
	}
	if (NeedTracking) for (const auto& C:Drive.Channels)
	{
		const auto& S=*C.Signal;
		if (S.Secondary || S.EffortOnly || S.Weight<=0.) continue;
		for (int K=0;K<3;++K) for (int D=0;D<=1;++D)
		{
			if (!D && S.RateOnly) continue;
			FObservationRow R;
			R.Value=(D?S.Rate:S.Error)[K];
			R.Weight=H*S.Weight*(D?.000625:1.);
			for (int I=S.First;I<S.Last;++I)
			{
				const auto& O=C.Owner->Observations[I];
				const double Coeff=-(D?O.J:Window::ErrorColumn(C,O.J))[K];
				if (Coeff!=0.) R.J.Add({O.Axis+(D?0:N),Coeff});
			}
			if (R.J.Num()) Tracking.Add(MoveTemp(R));
		}
	}
	Window::FLocal Local(Drive,NeedTracking?0.:Map.SupportSpan);
	if (!Local.Prepare(Rows))
	{
		// A dependent branch cannot supply an exact derivative. Keep
		// the free direction as a trial aid, and require one-sided replay.
		BranchProbe=true;
		Local.Influence.Reset();
	}
	Supports=Local.Influence.Num();
	const FRow* Hit=nullptr;
	for (const auto& R:Rows)
	{
		// A deliberately slowed arrival is an end-of-step inequality.
		// It has no restitution reset. Use a one-sided real replay.
		if (R.Arrival && R.Impulse>0.) BranchProbe=true;
		if (R.Impact<=0.) continue;
		Hit=&R;
		++Impacts;
	}
	// A single transverse impact transports the adjacent time bands.
	// The measured normal response includes the restitution coefficient.
	// A simultaneous friction event has no unique isolated derivative.
	double Relative=0.,Ratio=0.;
	if (Hit && Impacts==1 && Hit->Response.Num()==N && Hit->Effective>0.)
	{
		Relative=Hit->Dot(Drive.State->V)-Hit->BoundarySpeed;
		if (Relative< -1.e-8) Ratio=Hit->Impact/(-Relative);
		if (Hit->Mu>0. || Hit->MuStatic>0.) BranchProbe=true;
	}
	if (Hit && !(Ratio>0.)) BranchProbe=true;
	if (Advance)
	{
		auto& Border=*Advance;
		Border.Rank=FMath::Max(Border.Rank,int64(Rank));
		Border.Supports+=Supports;
		Border.Events+=Ratio>0.;
		Border.Uncertain+=BranchProbe;
		++Border.Stages;
		TArray<double> Request,New;
		for (int D=0;D<Border.State.Num();++D)
		{
			if (At+Drive.H<=Border.Basis->Starts[D]) continue;
			if (Input::FNativePhase::Cancelled()) return false;
			auto& X=Border.State[D];
			const auto& U=Border.Basis->Q[D];
			Request.Init(0.,Drive.All.Num());
			for (const auto& C:Map.Columns)
			{
				const double Value=C.A*U[Map.Left+C.Motor]+C.B*U[Map.Right+C.Motor];
				if (Value==0.) continue;
				for (int J=0;J<Request.Num();++J) Request[J]+=Value*C.Direction[J];
			}
			if (!Local.Advance(X,Request)) return false;
			New.Init(0.,2*N);
			for (int J=0;J<N;++J) New[J]=Local.Free[J];
			if (Ratio>0.)
			{
				// Match the velocity reset and event-time contribution of
				// the materialized flow for a single transverse crossing.
				// The dense map applies the restitution reset only to
				// incoming velocity columns, not to the change in position
				// or the commanded force during this interval.
				TArray<double> Rate;
				Rate.Init(0.,2*N);
				for (int J=0;J<N;++J) Rate[J]=X[J];
				Request.Init(0.,Drive.All.Num());
				if (!Local.Advance(Rate,Request)) return false;
				const double Kick=-Ratio*Hit->Dot(Local.Free);
				double Normal=0.;
				for (auto J:Hit->J) Normal+=J.Value*X[N+J.Column];
				for (int J=0;J<N;++J)
				{
					New[J]+=Kick*Hit->Response[J];
					New[N+J]=-Ratio*Normal*Hit->Response[J];
				}
			}
			Drift(X,New);
			for (double V:New) if (!FMath::IsFinite(V)) return false;
			Swap(X,New);
		}
		return true;
	}
	TArray<double> Carry,Force;
	Carry.Init(0.,N*Flow.N);
	for (int J=0;J<Flow.N;++J)
	{
		if ((J%8)==0 && Input::FNativePhase::Cancelled()) return false;
		if (!Local.Column(J%N,J>=N,{})) return false;
		const double Kick=Ratio>0. && J<N?-Ratio*Hit->Dot(Local.Free):0.;
		for (int I=0;I<N;++I)
			Carry[I*Flow.N+J]=Local.Free[I]+(Kick==0.?0.:Kick*Hit->Response[I]);
	}
	Flow.Carry.From(Carry,Flow.N);
	for (const auto& Q:Map.Columns)
	{
		Flow.Command.Add(Map.Left+Q.Motor);
		Flow.Blend.Add({Map.Right+Q.Motor,Q.A,Q.B});
	}
	const int K=Flow.Command.Num();
	if (K)
	{
		Force.SetNumUninitialized(N*K);
		int AtColumn=0;
		for (const auto& Q:Map.Columns)
		{
			if (!Local.Column(-1,false,Q.Direction)) return false;
			for (int I=0;I<N;++I) Force[I*K+AtColumn]=Local.Free[I];
			++AtColumn;
		}
		Flow.Input.From(Force,K);
	}
	if (Ratio>0.)
	{
		TArray<double> Normal,Command,Jump;
		Normal.Init(0.,Flow.N);Command.Init(0.,K);Jump.Init(0.,Flow.N);
		for (auto J:Hit->J) Normal[N+J.Column]+=J.Value;
		for (int I=0;I<N;++I) Jump[N+I]=-Hit->Impact*Hit->Response[I];
		if (!Flow.Event(Relative,Normal,Command,Jump,1.)) BranchProbe=true;
	}
	return true;
}

int64 FWindowSlice::Bytes() const
{
	int64 Size=Flow.Bytes()+Tracking.GetAllocatedSize()+Anchor.GetAllocatedSize()+Spins.GetAllocatedSize();
	for (const auto& R:Tracking) Size+=R.J.GetAllocatedSize();
	for (const auto& R:Anchor) Size+=R.J.GetAllocatedSize();
	return Size;
}

void FWindowTape::Record(int Index,FCoupledControl& Drive,TConstArrayView<FRow> Rows,
	const FCommandMap& Map,double At,TConstArrayView<FObservationRow> Targets)
{
	if (!Valid) return;
	const double Start=FPlatformTime::Seconds();
	// A restored step-doubling checkpoint discards all provisional
	// samples to its right, including their event derivatives.
	if (Index>Samples.Num()) { Valid=false;return; }
	if (Index<Samples.Num()) Samples.SetNum(Index,EAllowShrinking::No);
	auto& X=Samples.AddDefaulted_GetRef();
	Valid=X.Build(Drive,Rows,Map,At,!ArrivalOnly);
	if (!Valid && ArrivalOnly && !Input::FNativePhase::Cancelled())
		UE_LOG(LogTemp,Display,TEXT("Incoming differential not available at %.9g index=%d rank=%d"),At,Index,Map.Rank);
	X.Anchor.Append(Targets.GetData(),Targets.Num());
	Elapsed+=FPlatformTime::Seconds()-Start;
}

void FWindowTape::Seal(int Size)
{
	if (Compact)
	{
		MaxRank=Compact->Rank;Support=Compact->Supports;
		Timing=Compact->Events;OneSided=Compact->Uncertain;
		Recorded=Compact->Bytes();
		Valid=Valid && Compact->Stages==Size;
		return;
	}
	if (Size>Samples.Num()) { Valid=false;return; }
	Samples.SetNum(Size,EAllowShrinking::No);
	for (const auto& X:Samples)
	{
		Recorded+=X.Bytes();
		MaxRank=FMath::Max(MaxRank,int64(X.Rank));
		Timing+=!X.Flow.Timing.IsEmpty();
		OneSided+=X.BranchProbe;
		Support+=X.Supports;
	}
}
}
