#include "Domains/Animation/BoneAuthoring/Physics/UeAgentIntervalResponse.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
void FFlowRows::From(TConstArrayView<double> A,int32 N)
{
	Width=N;
	Start.Reset();Column.Reset();Value.Reset();
	Start.Add(0);
	if (N<=0 || A.Num()%N) return;
	int Count=0;
	for (const double V:A) Count+=V!=0.;
	if (3ll*Count>2ll*A.Num())
	{
		Start.Reset();
		Value.Append(A.GetData(),A.Num());
		return;
	}
	Value.Reserve(Count);Column.Reserve(Count);
	Start.Reserve(1+A.Num()/N);
	for (int I=0;I<A.Num();I+=N)
	{
		for (int J=0;J<N;++J)
			if (A[I+J]!=0.) { Column.Add(J);Value.Add(A[I+J]); }
		Start.Add(Value.Num());
	}
}

void FFlowRows::Add(TConstArrayView<double> X,TArrayView<double> Y,bool Reverse) const
{
	if (!Start.Num() && Width>0)
	{
		for (int I=0,P=0;P<Value.Num();++I,P+=Width)
		{
			if (Reverse)
			{
				if (X[I]!=0.) for (int J=0;J<Width;++J) Y[J]+=X[I]*Value[P+J];
			}
			else
			{
				double D=0.;
				for (int J=0;J<Width;++J) D+=Value[P+J]*X[J];
				Y[I]+=D;
			}
		}
		return;
	}
	for (int I=0;I+1<Start.Num();++I)
	{
		if (Reverse)
		{
			if (X[I]!=0.) for (int J=Start[I];J<Start[I+1];++J) Y[Column[J]]+=X[I]*Value[J];
		}
		else
		{
			double D=0.;
			for (int J=Start[I];J<Start[I+1];++J) D+=Value[J]*X[Column[J]];
			Y[I]+=D;
		}
	}
}

bool FIntervalResponse::Prepare(TArray<double>&& A,TConstArrayView<int32> Retained,int32 Applications)
{
	if (N<=0 || int64(N)*N!=A.Num()) return false;
	Slow.Reset();Fast.Reset();InverseDiagonal.Reset();Block={};Edge={};
	auto Whole=[&]()
	{
		Slow.Reset();Fast.Reset();InverseDiagonal.Reset();Coupling={};Response={};Edge={};
		Block.Matrix=MoveTemp(A);
		return Block.Factor(N);
	};
	if (Retained.IsEmpty() || Applications<2 || 3*Retained.Num()>=2*N) return Whole();
	TBitArray<> Boundary(false,N);
	for (int I:Retained) if (I>=0 && I<N) Boundary[I]=true;
	// Promote singular or mutually coupled slow columns. This leaves an
	// exact diagonal remainder. No regularization changes a hard row.
	for (int I=0;I<N;++I)
	{
		if (Boundary[I]) continue;
		if (!(FMath::Abs(A[I*N+I])>1.e-10)) {Boundary[I]=true;continue;}
		for (int J=0;J<I;++J)
			if (!Boundary[J] && (A[I*N+J]!=0. || A[J*N+I]!=0.)) {Boundary[I]=true;break;}
	}
	for (int I=0;I<N;++I) (Boundary[I]?Fast:Slow).Add(I);
	const int S=Slow.Num(), F=Fast.Num();
	if (!F || S<4 || 3*F>=2*N) return Whole();
	TArray<double> C,W;
	C.SetNumUninitialized(F*S);
	W.SetNumUninitialized(S*F);
	Edge.Matrix.Reserve(F*F);
	for (int I:Slow) InverseDiagonal.Add(1./A[I*N+I]);
	for (int J:Fast) for (int K:Fast) Edge.Matrix.Add(A[J*N+K]);
	for (int I=0;I<S;++I) for (int J=0;J<F;++J)
	{
		W[I*F+J]=-A[Slow[I]*N+Fast[J]]*InverseDiagonal[I];
		C[J*S+I]=-A[Fast[J]*N+Slow[I]];
	}
	for (int I=0;I<F;++I)
		for (int K=0;K<S;++K)
			if (C[I*S+K]!=0.) for (int J=0;J<F;++J) Edge.Matrix[I*F+J]-=C[I*S+K]*W[K*F+J];
	if (!Edge.Factor(F)) return Whole();
	Coupling.From(C,S);Response.From(W,F);
	return true;
}

bool FIntervalResponse::Solve(TArray<double>& X,bool Reverse) const
{
	if (X.Num()!=N) return false;
	if (!Fast.Num()) return Block.Pivots.IsEmpty() || Block.Solve(X,Reverse);
	TArray<double> A,B;
	A.SetNumUninitialized(Slow.Num());B.SetNumUninitialized(Fast.Num());
	for (int I=0;I<Slow.Num();++I) A[I]=Reverse?X[Slow[I]]:X[Slow[I]]*InverseDiagonal[I];
	for (int I=0;I<Fast.Num();++I) B[I]=X[Fast[I]];
	(Reverse?Response:Coupling).Add(A,B,Reverse);
	if (!Edge.Solve(B,Reverse)) return false;
	(Reverse?Coupling:Response).Add(B,A,Reverse);
	for (int I=0;I<Slow.Num();++I) X[Slow[I]]=Reverse?A[I]*InverseDiagonal[I]:A[I];
	for (int I=0;I<Fast.Num();++I) X[Fast[I]]=B[I];
	return true;
}

bool FIntervalResponse::Event(double Crossing,TConstArrayView<double> DState,TConstArrayView<double> DInput,
	TConstArrayView<double> Jump,double Scale)
{
	Timing.Reset();Normal.Reset();Source.Reset();
	// The jump multiplies dt. It includes both the pre-event drift
	// through the reset AND the change in remaining integration time.
	if (Jump.Num()!=N || DState.Num()!=N || DInput.Num()!=Command.Num() ||
		!(FMath::Abs(Crossing)>FMath::Max(1.e-15,Scale*1.e-8))) return false;
	Timing.Append(Jump.GetData(),N);
	for (double V:DState) Normal.Add(-V/Crossing);
	for (double V:DInput) Source.Add(-V/Crossing);
	return true;
}

bool FIntervalResponse::Action(TConstArrayView<double> Before,TConstArrayView<double> U,
	TArray<double>& Next,bool IncludeDefect) const
{
	if (Before.Num()!=N) return false;
	TArray<double,TInlineAllocator<32>> Controls;
	for (int J=0;J<Command.Num();++J)
	{
		if (!U.IsValidIndex(Command[J])) return false;
		if (Blend.IsEmpty()) Controls.Add(U[Command[J]]);
		else
		{
			if (!Blend.IsValidIndex(J) || !U.IsValidIndex(Blend[J].Right)) return false;
			Controls.Add(Blend[J].A*U[Command[J]]+Blend[J].B*U[Blend[J].Right]);
		}
	}
	if (IncludeDefect && Defect.Num()==N) Next=Defect;
	else Next.Init(0.,N);
	Carry.Add(Before,Next,false);
	Input.Add(Controls,Next,false);
	if (!Solve(Next,false)) return false;
	if (Timing.Num())
	{
		double DT=0.;
		for (int I=0;I<N;++I) DT+=Normal[I]*Before[I];
		for (int I=0;I<Command.Num();++I) DT+=Source[I]*Controls[I];
		for (int I=0;I<N;++I) Next[I]+=Timing[I]*DT;
	}
	return true;
}

bool FIntervalResponse::Pullback(TConstArrayView<double> Next,TArray<double>& Before,TArrayView<double> DU) const
{
	TArray<double> Y(Next);
	if (!Solve(Y,true)) return false;
	Before.Init(0.,N);
	TArray<double,TInlineAllocator<32>> Z;
	Z.Init(0.,Command.Num());
	Carry.Add(Y,Before,true);Input.Add(Y,Z,true);
	if (Timing.Num())
	{
		double DT=0.;
		for (int I=0;I<N;++I) DT+=Timing[I]*Next[I];
		for (int I=0;I<N;++I) Before[I]+=Normal[I]*DT;
		for (int I=0;I<Z.Num();++I) Z[I]+=Source[I]*DT;
	}
	for (int I=0;I<Z.Num();++I)
	{
		if (!DU.IsValidIndex(Command[I])) return false;
		if (Blend.IsEmpty()) DU[Command[I]]+=Z[I];
		else
		{
			if (!Blend.IsValidIndex(I) || !DU.IsValidIndex(Blend[I].Right)) return false;
			DU[Command[I]]+=Blend[I].A*Z[I];
			DU[Blend[I].Right]+=Blend[I].B*Z[I];
		}
	}
	return true;
}

int64 FIntervalResponse::Bytes() const
{
	auto Table=[](const FFlowRows& T){return T.Start.GetAllocatedSize()+T.Column.GetAllocatedSize()+T.Value.GetAllocatedSize();};
	auto Factor=[](const FPivotedSystem& F){return F.Matrix.GetAllocatedSize()+F.Pivots.GetAllocatedSize();};
	return sizeof(*this)+Table(Carry)+Table(Input)+Table(Coupling)+Table(Response)+Factor(Block)+Factor(Edge)+
		Slow.GetAllocatedSize()+Fast.GetAllocatedSize()+InverseDiagonal.GetAllocatedSize()+Command.GetAllocatedSize()+Blend.GetAllocatedSize()+
		Defect.GetAllocatedSize()+Timing.GetAllocatedSize()+Normal.GetAllocatedSize()+Source.GetAllocatedSize();
}
}
