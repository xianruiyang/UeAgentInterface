#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentEffortWindow.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace Shooting
{
static double Dot(TConstArrayView<double> A,TConstArrayView<double> B)
{
	double S=0.;
	for (int I=0;I<A.Num();++I) S+=A[I]*B[I];
	return S;
}

// Response of the complete integration (including changes in activation,
// inertia, timing and memory). Each column is a real, bounded perturbation
// along a direction selected by the tangent, never a sweep over all DOFs.
struct FSecants
{
	struct FPair
	{
		TArray<double> U,Change;
		double Squared=0.;
	};
	TArray<FPair> Pairs;
	double Scale=0.;
	int Uses=0,Start=0;
	void Add(TConstArrayView<double> Direction,double Alpha,const FWindowMeasure& A,const FWindowMeasure& B)
	{
		const auto& V=A.Incoming;
		Scale=0.;
		if (V.IsEmpty() || V.Num()!=B.Incoming.Num() || V.Num()>32) return;
		const double Size=Dot(Direction,Direction);
		if (!(Size*Alpha*Alpha>1.e-32)) return;
		FPair P;
		P.U.Append(Direction.GetData(),Direction.Num());
		for (auto& X:P.U) X*=Alpha;
		P.Squared=Size*Alpha*Alpha;
		for (int I=0;I<V.Num();++I) P.Change.Add(B.Incoming[I]-V[I]);
		const double Response=Dot(P.Change,P.Change);
		if (!(Response>1.e-30) || !FMath::IsFinite(Response)) return;
		Scale=-Alpha*Dot(P.Change,V)/Response;
		if (Pairs.Num()==5) Pairs.RemoveAt(0,1,EAllowShrinking::No);
		Pairs.Add(MoveTemp(P));
	}
	// Successful directional observations also supply multi-row updates
	// to the small border system. The final update interpolates exactly
	// along the most recent direction, preserving orthogonal directions.
	void Correct(TArray<double>& J,int N,int M) const
	{
		for (const auto& P:Pairs)
		{
			if (P.Change.Num()!=M || P.U.Num()!=N) continue;
			for (int I=0;I<M;++I)
			{
				auto A=MakeArrayView(J).Slice(I*N,N);
				const double D=(P.Change[I]-Dot(A,P.U))/P.Squared;
				for (int L=0;L<N;++L) A[L]+=D*P.U[L];
			}
		}
	}
	bool Predict(TConstArrayView<double> U,const FWindowMeasure& A,double Radius,TArray<double>& Step,double& Expected)
	{
		if (Pairs.IsEmpty() || A.Incoming.IsEmpty()) return false;
		const auto& P=Pairs.Last();
		if (P.U.Num()!=U.Num() || P.Change.Num()!=A.Incoming.Num()) return false;
		const double Sq=Dot(P.Change,P.Change), Cross=Dot(P.Change,A.Incoming);
		if (Cross*Cross<.8*Sq*A.EntryNorm) return false;
		double S=FMath::Clamp(-Cross/Sq,-4.,4.);
		for (int I=0;I<U.Num();++I) if (P.U[I]!=0.)
		{
			const double Max=S*P.U[I]>0.?FMath::Min(Radius,1.-U[I]):FMath::Min(Radius,1.+U[I]);
			if (FMath::Abs(S*P.U[I])>Max)
				S=FMath::Sign(S)*(Max/FMath::Abs(P.U[I]));
		}
		Expected=-S*(2.*Cross+S*Sq);
		if (!(Expected>1.e-4*A.EntryNorm) || !FMath::IsFinite(Expected)) return false;
		Step=P.U;
		for (auto& X:Step) X*=S;
		++Uses;
		return true;
	}
};
// Bound-constrained minimum change for a small set of anchor rows.
// Dual solution of (J_F J_F^T + lambda I) y = -(c + J_B du_B).
// Fix the first variable to hit a bound; release active bounds with
// the wrong multiplier. A small rank is never an infeasibility proof.
// Try a causal suffix only when its independently propagated response
// can correct every outstanding component together, within the current
// motor and trust bounds. Failure of this cheap test uses the full span.
static int LocalStart(const FWindowFit& Fit,TConstArrayView<double> J,TConstArrayView<double> C,double Radius)
{
	const auto& Tape=*Fit.Best.Tape;
	if (!Tape.Compact || !Tape.Compact->Basis) return 0;
	const int P=Tape.Compact->Basis->Tail;
	const auto& U=Fit.BestControl.Values;
	const int N=U.Num(),M=C.Num();
	if (!P || P>=N || !M || J.Num()!=M*N) return 0;
	FPivotedSystem System;
	System.Matrix.SetNumUninitialized(M*M);
	TArray<double> Y;
	Y.SetNumUninitialized(M);
	double Scale=0.;
	for (int R=0;R<M;++R)
	{
		Y[R]=-C[R];
		for (int S=0;S<=R;++S)
		{
			const double D=Dot(J.Slice(R*N+P,N-P),J.Slice(S*N+P,N-P));
			System.Matrix[R*M+S]=System.Matrix[S*M+R]=D;
		}
		Scale=FMath::Max(Scale,System.Matrix[R*M+R]);
	}
	if (!(Scale>0.)) return 0;
	for (int R=0;R<M;++R) System.Matrix[R*M+R]+=Scale*1.e-10;
	if (!System.Factor(M) || !System.Solve(Y)) return 0;
	for (int I=P;I<N;++I)
	{
		double V=0.;
		for (int R=0;R<M;++R) V+=Y[R]*J[R*N+I];
		if (!FMath::IsFinite(V) || FMath::Abs(V)>Radius || FMath::Abs(U[I]+V)>1.) return 0;
	}
	for (int R=0;R<M;++R)
		if (!FMath::IsFinite(Y[R]) || FMath::Abs(Y[R])*Scale*1.e-10>FMath::Max(1.e-10,.025*FMath::Abs(C[R]))) return 0;
	return P;
}

static bool Arrival(FWindowFit& Fit,FSecants& History,TArray<double>& Change,double Lambda,double Radius,double& Expected)
{
	const auto& U=Fit.BestControl.Values;
	const int N=U.Num(), M=Fit.Best.Entries;
	if (!M || M>32 || N<=0 || int64(M)*N>4*1024*1024) return false;
	TArray<double> J,C;
	if (!Fit.Best.Tape->Incoming(N,C,J) || C.Num()!=M)
	{
		UE_LOG(LogTemp,Display,TEXT("Incoming linearization unavailable controls=%d roots=%d/%d"),N,C.Num(),M);
		return false;
	}
	// Finish a near acquisition from the latest interval that can supply
	// enough motion at the actual torque bounds. Continuations that move
	// an earlier event or re-time the complete approach lose precision.
	// Restrict entire motor columns (never individual rows), so previously
	// satisfied rows retain their real coupling to the outstanding rows.
	const int Width=Fit.BestControl.Width;
	int Prefix=LocalStart(Fit,J,C,Radius);
	if (Fit.Best.PeakEntry<=.00625 && Width>0 && Fit.Best.Tape->ArrivalOnly && !Fit.Best.Tape->Compact)
	{
		Prefix=N;
		for (int K=0;K<M;++K)
		{
			if (FMath::Abs(C[K])<=.5*FMotionResolution::EntryPosition) continue;
			double Reach=0.;
			int I=N;
			while (I>=Width && Reach<2.5*FMath::Abs(C[K]))
			{
				for (int G=I-Width;G<I;++G)
				{
					const double Slope=J[K*N+G];
					const double Limit=Slope*C[K]>0.?1.+U[G]:1.-U[G];
					Reach+=FMath::Abs(Slope)*FMath::Min(Limit,Radius);
				}
				I-=Width;
			}
			Prefix=FMath::Min(Prefix,I);
		}
		if (Prefix==N) Prefix=0;
	}
	if (History.Start!=Prefix)
	{
		History.Pairs.Reset();
		History.Start=Prefix;
	}
	if (History.Predict(U,Fit.Best,Radius,Change,Expected)) return true;
	History.Correct(J,N,M);
	if (Prefix>0)
	{
		double Largest=0.;
		for (int K=0;K<M;++K)
		{
			for (int L=0;L<Prefix;++L) J[K*N+L]=0.;
			double Energy=0.;
			for (int L=Prefix;L<N;++L) Energy+=FMath::Square(J[K*N+L]);
			Largest=FMath::Max(Largest,Energy);
		}
		Lambda=FMath::Clamp(Lambda,1.e-16,1.e-4*Largest+1.e-16);
	}
	Fit.Products+=M;
	Change.Init(0.,N);
	TArray<double> V,Y;
	TArray<double,TInlineAllocator<32>> Normalize;
	Normalize.SetNumUninitialized(M);
	TArray<int8> Side;Side.Init(0,N);
	FPivotedSystem System;
	auto DotColumn=[&](int I)
	{
		double R=0.;
		for (int K=0;K<M;++K) R+=J[K*N+I]*Y[K];
		return R;
	};
	for (int Attempt=0;Attempt<2*N+1;++Attempt)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		System.Matrix.Init(0.,M*M);
		Y.SetNumUninitialized(M);
		for (int K=0;K<M;++K)
		{
			Y[K]=-C[K];
			const double* A=J.GetData()+K*N;
			for (int I=0;I<N;++I) if (Side[I]) Y[K]-=A[I]*Change[I];
			for (int L=0;L<=K;++L)
			{
				const double* B=J.GetData()+L*N;
				double Entry=L==K?Lambda:0.;
				for (int I=0;I<N;++I) if (!Side[I]) Entry+=A[I]*B[I];
				System.Matrix[K*M+L]=System.Matrix[L*M+K]=Entry;
			}
		}
		// Equilibrate both sides before testing the pivots. A short
		// available interval can have a small but full-rank response.
		// This scales the linear solve, never the actual lock test.
		for (int K=0;K<M;++K) Normalize[K]=1./FMath::Sqrt(System.Matrix[K*M+K]);
		if (!Attempt && Fit.Predictions<4)
			UE_LOG(LogTemp,Display,TEXT("Incoming response variables=%d active_from=%d residual=%d row_norms=%s"),
				N,Prefix,M,*FString::JoinBy(Normalize,TEXT(","),[](double D){return FString::Printf(TEXT("%.6g"),1./D);}));
		for (int K=0;K<M;++K)
		{
			Y[K]*=Normalize[K];
			for (int L=0;L<M;++L) System.Matrix[K*M+L]*=Normalize[K]*Normalize[L];
			System.Matrix[K*M+K]+=1.e-9;
		}
		if (!System.Factor(M) || !System.Solve(Y)) break;
		for (int K=0;K<M;++K) Y[K]*=Normalize[K];
		double Alpha=1.;
		int Pin=-1;
		int8 Sign=0;
		V=Change;
		for (int I=0;I<N;++I) if (!Side[I])
		{
			V[I]=DotColumn(I);
			const double Delta=V[I]-Change[I];
			if (!Delta) continue;
			const double Limit=Delta>0.?FMath::Min(1.-U[I],Radius):FMath::Max(-1.-U[I],-Radius);
			const double Fraction=(Limit-Change[I])/Delta;
			if (Fraction<Alpha) {Alpha=FMath::Max(0.,Fraction);Pin=I;Sign=Delta>0.?1:-1;}
		}
		for (int I=0;I<N;++I) Change[I]+=Alpha*(V[I]-Change[I]);
		if (Pin>=0) {Side[Pin]=Sign;continue;}
		double Worst=1.e-11;
		for (int I=0;I<N;++I) if (Side[I])
		{
			const double Wrong=Side[I]*(Change[I]-DotColumn(I));
			if (Wrong>Worst) {Worst=Wrong;Pin=I;}
		}
		if (Pin>=0) { Side[Pin]=0;continue; }
		break;
	}
	Expected=0.;
	for (int I=0;I<M;++I)
	{
		double Delta=0.;
		for (int K=0;K<N;++K) Delta+=J[I*N+K]*Change[K];
		Expected-=Delta*(2.*C[I]+Delta);
	}
	if (Fit.Predictions<4)
		UE_LOG(LogTemp,Display,TEXT("Incoming correction expected=%.8g rms=%.8g damping=%.6g"),
			Expected,FMath::Sqrt(Dot(Change,Change)/N),Lambda);
	return Expected>0. && FMath::IsFinite(Expected);
}


static bool Direction(FWindowFit& Fit,FSecants& History,TArray<double>& Change,double Lambda,double Radius,double& Expected)
{
	const auto& Control=Fit.BestControl;
	const auto& U=Control.Values;
	const auto& Tape=*Fit.Best.Tape;
	const bool Restore=!Fit.Best.Acquired();
	if (Restore && Arrival(Fit,History,Change,Lambda,Radius,Expected)) return true;
	TArray<double> R,P,Q;
	Change.Init(0.,U.Num());
	double Cost=0.;
	if (!Tape.Gradient(Change,R,true,Restore,Cost)) return false;
	if (!Restore) Control.Penalty(U,R);
	for (auto& V:R) V=-V;
	P=R;
	double RR=Dot(R,R),Stop=RR*1.e-12;
	if (!(RR>0.)) return false;
	Expected=0.;
	for (int I=0;I<FMath::Min(U.Num(),Restore?48:16);++I)
	{
		double Curvature=0.;
		++Fit.Products;
		if (!Tape.Gradient(P,Q,false,Restore,Curvature)) return false;
		if (!Restore) Control.Penalty(P,Q);
		for (int K=0;K<Q.Num();++K) Q[K]+=Lambda*P[K];
		const double PQ=Dot(P,Q);
		if (!(PQ>0.)) break;
		double Step=RR/PQ,Bound=Step;
		for (int K=0;K<U.Num();++K) if (P[K]!=0.)
		{
			const double Remain=P[K]>0.?FMath::Min(1.-U[K],Radius):FMath::Max(-1.-U[K],-Radius);
			Bound=FMath::Min(Bound,(Remain-Change[K])/P[K]);
		}
		if (!(Bound>0.)) break;
		Expected+=Bound*(2.*Dot(R,P)-Bound*PQ);
		for (int J=0;J<P.Num();++J) {Change[J]+=Bound*P[J];R[J]-=Bound*Q[J];}
		const double Next=Dot(R,R);
		if (Next<=Stop || Bound<Step) break;
		for (int J=0;J<P.Num();++J) P[J]=R[J]+(Next/RR)*P[J];
		RR=Next;
	}
	return Expected>0. && FMath::IsFinite(Expected);
}
}

void FWindowFit::Improve(FReplay Replay,TFunctionRef<void()> Keep)
{
	Best=Before;
	if (!Before.Tape || !Before.Tape->Valid || BestControl.Begin>=BestControl.End)
	{
		Reason=TEXT("no_local_response");return;
	}
	BuildMS+=1000.*Before.Tape->Elapsed;
	double Lambda=1.e-4,Radius=.1;
	const bool Entry=!Before.Acquired();
	Shooting::FSecants Secants;
	int Stalled=0;

	for (int Iter=0;Iter<(Entry?24:3) && !Input::FNativePhase::Cancelled();++Iter)
	{
		if (!Best.Tape || !Best.Tape->MaxRank || !Best.Tape->Valid) break;
		if (Entry && Best.Acquired()) break;
		const auto& Original=BestControl;
		TArray<double> Delta;
		double Expected=0.;
		const double Begin=FPlatformTime::Seconds();
		const bool Predicted=Shooting::Direction(*this,Secants,Delta,Lambda,Radius,Expected);
		SolveMS+=1000.*(FPlatformTime::Seconds()-Begin);
		if (!Predicted) break;
		++Predictions;
		bool Better=false;
		// An event-order change invalidates the smooth prediction. The
		// old feasible replay is untouched until a true trajectory wins.
		// If an uncertain branch only admitted a shortened step, use
		// that trial length first on the next traversal. All other trial
		// lengths remain available and every winner is really replayed.
		double Scales[6]={1.,.5,.25,.125,.0625,.03125};
		if (!Entry && !AcceptedScales.IsEmpty() && (Best.Tape->OneSided>0 || !Best.Tape->Terminal.IsEmpty()))
		{
			for (int I=1;I<6;++I)
				if (AcceptedScales.Last()==Scales[I]) { Swap(Scales[0],Scales[I]); break; }
		}
		for (int Line=0;Line<(!Entry && Best.Tape->Terminal.Num()?6:3);++Line)
		{
			const double Scale=Scales[Line];
			if (Input::FNativePhase::Cancelled()) break;
			FCommandWindow Trial=Original;
			for (int I=0;I<Trial.Values.Num();++I) Trial.Values[I]+=Scale*Delta[I];
			FWindowMeasure Checked;
			++Probes;
			const double T=FPlatformTime::Seconds();
			const bool OK=Replay(Trial,Checked);
			ReplayMS+=1000.*(FPlatformTime::Seconds()-T);
			if (Checked.Tape) BuildMS+=1000.*Checked.Tape->Elapsed;
			if (!OK || !FMath::IsFinite(Checked.Total) || !FMath::IsFinite(Checked.EntryNorm) ||
				Checked.Entries!=Before.Entries) {++Failed;continue;}
			if (Entry)
			{
				Secants.Add(Delta,Scale,Best,Checked);
				const double A=Secants.Scale;
				if (Line<2 && A>1.e-7 && A<.98*Scale && FMath::IsFinite(A))
					Scales[Line+1]=A;
				if (Line && Line<2 && Scales[Line+1]>=Scale) Scales[Line+1]=.5*Scale;
				// The one-sided tangent can have the wrong sign after an
				// intervening switch. Test the observed opposite slope once
				// within the original box, then remeasure at the new point.
				if (Line==1 && A<0. && FMath::IsFinite(A))
				{
					double Back=FMath::Min(1.,-A);
					for (int I=0;I<Delta.Num();++I)
						if (Delta[I]!=0.) Back=FMath::Min(Back,
							(1.+FMath::Sign(Delta[I])*Original.Values[I])/FMath::Abs(Delta[I]));
					if (Back>1.e-7) Scales[2]=-Back;
				}
				if (RootHistory.Num()<48) RootHistory.Add(Checked.PeakEntry);
				if (RootHistory.Num()<=30)
					UE_LOG(LogTemp,Verbose,TEXT("Incoming first variable %d; accepted steps %d -> %d, change %.5g, peak %.8g"),
						Secants.Start,Best.Steps,Checked.Steps,Scale*FMath::Sqrt(Shooting::Dot(Delta,Delta)),Checked.PeakEntry);
			}
			const bool IsNew=Checked.Branch!=Best.Branch;
			Switched+=IsNew;
			OneSided+=IsNew || Best.Tape->OneSided>0;
			const double Improvement=Entry?Best.EntryNorm-Checked.EntryNorm:Best.Total-Checked.Total;
			const double Ratio=Improvement/(FMath::Abs(Scale)*Expected);
			const bool Acquired=Entry && Checked.FirstMiss>Best.FirstMiss;
			if (Entry && Checked.FirstMiss<Best.FirstMiss) continue;
			if (!Acquired && !(Improvement>0.)) continue;
			if (Entry && !Acquired && Checked.EntryRatio()>Best.EntryRatio() && !Checked.Acquired()) continue;
			if (Acquired) Secants.Pairs.Reset();
			if (!Entry && (!Checked.Acquired() ||
				Checked.Tracking>Before.Tracking*1.005+1.e-14 || Checked.PeakOverlap>Before.PeakOverlap+FMotionResolution::Distance ||
				Checked.PeakSegment>Before.PeakSegment+FMotionResolution::Distance || Checked.PeakShortfall>Before.PeakShortfall+FMotionResolution::Distance ||
				Checked.Seam.Changed>Before.Seam.Changed)) continue;
			if (!Entry && (Before.Seam.FirstStep>0. || Before.Seam.LastStep>0.) &&
				(Checked.Seam.Rotation>Before.Seam.Rotation+FMotionResolution::Angle ||
				 Checked.Seam.Position>Before.Seam.Position+FMotionResolution::Distance ||
				 Checked.Seam.Angular>Before.Seam.Angular+.001 ||
				 Checked.Seam.Linear>Before.Seam.Linear+.001)) continue;
			if (!Entry && Trial.Restricted && (Checked.Overlap+Checked.Clearance+Checked.Crossing>=
				Best.Overlap+Best.Clearance+Best.Crossing || Checked.Tracking>Before.Tracking+1.e-14)) continue;
			Best=MoveTemp(Checked);
			BestControl=MoveTemp(Trial);
			++Kept;
			AcceptedScales.Add(Scale);
			Keep();
			Stalled=0;
			Better=true;
			if (Ratio>.75 && Scale==1.) Radius=FMath::Min(1.,Radius*2.);
			if (Ratio<.1) Radius*=.5;
			Lambda=FMath::Max(1.e-14,Lambda*(Ratio<.1?4.:Entry?.1:.5));
			break;
		}
		if (!Better)
		{
			Radius*=.5;
			Lambda*=4.;
			if (!Entry || ++Stalled>=2) break;
		}

	}
	SecantUpdates+=Secants.Uses;
	Reason=Entry?(Best.Acquired()?TEXT("anchor_reached"):TEXT("approach_residual")):
		Kept?TEXT("replayed_improvement"):TEXT("original_retained");
}
}
