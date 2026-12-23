#include "Domains/Animation/BoneAuthoring/Drive/UeAgentJointEffort.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMotionPacket.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace Allocation
{

// One-sided Jacobi SVD. Do not invert normal equations: equal/opposed gears
// are a common, intentionally rank deficient authoring case. Column major.
void Pseudo(TConstArrayView<double> Matrix,int R,int C,TArray<double>& Out)
{
	TArray<double> A,V;
	A.Append(Matrix.GetData(),Matrix.Num());
	V.Init(0.,C*C);
	for (int I=0;I<C;++I) V[I*C+I]=1.;
	for (int Sweep=0;Sweep<32;++Sweep)
	{
		bool Changed=false;
		for (int I=0;I<C;++I)
			for (int J=I+1;J<C;++J)
			{
				double AA=0.,BB=0.,AB=0.;
				for (int K=0;K<R;++K)
				{
					const double X=A[I*R+K],Y=A[J*R+K];
					AA+=X*X;
					BB+=Y*Y;
					AB+=X*Y;
				}
				if (FMath::Abs(AB)<=1.e-14*FMath::Sqrt(AA*BB) || FMath::Min(AA,BB)<1.e-30) continue;
				const double Z=(BB-AA)*.5/AB;
				const double T=(Z<0. ? -1. : 1.)/(FMath::Abs(Z)+FMath::Sqrt(1.+Z*Z));
				const double Cos=1./FMath::Sqrt(1.+T*T),Sin=T*Cos;
				auto SweepPair=[&](double& X,double& Y)
				{
					const double Old=X;
					X=Cos*Old-Sin*Y;
					Y=Sin*Old+Cos*Y;
				};
				for (int K=0;K<R;++K) SweepPair(A[I*R+K],A[J*R+K]);
				for (int K=0;K<C;++K) SweepPair(V[I*C+K],V[J*C+K]);
				Changed=true;
			}
		if (!Changed) break;
	}
	Out.Init(0.,C*R);
	double Largest=0.;
	for (int I=0;I<C;++I)
	{
		double D=0.;
		for (int K=0;K<R;++K) D+=A[I*R+K]*A[I*R+K];
		Largest=FMath::Max(Largest,D);
	}
	const double RankFloor=FMath::Square(64.*2.2204460492503131e-16*FMath::Max(R,C))*Largest;
	for (int I=0;I<C;++I)
	{
		double D=0.;
		for (int K=0;K<R;++K) D+=A[I*R+K]*A[I*R+K];
		if (D<=RankFloor) continue;
		for (int J=0;J<C;++J)
			for (int K=0;K<R;++K) Out[J*R+K]+=V[I*C+J]*A[I*R+K]/D;
	}
}
}
void FPermission::Prepare(TConstArrayView<int32> Indices,const TArray<FActuator>& Motors,int32 Size)
{
	GainSource.Init(INDEX_NONE,Size);
	Request.Init(0.,Size);
	TArray<int32> Parent;
	Parent.Init(INDEX_NONE,Motors.Num());
	auto Root=[&](int I)
	{
		while (I!=Parent[I]) I=Parent[I];
		return I;
	};
	for (int I:Indices)
	{
		Parent[I]=I;
		for (auto G:Motors[I].Gears)
		{
			auto& Source=GainSource[G.Coordinate];
			if (Source==INDEX_NONE) Source=I;
			else Parent[Root(I)]=Root(Source);
		}
	}
	TMap<int32,int32> ByRoot;
	for (int I:Indices)
	{
		int& Slot=ByRoot.FindOrAdd(Root(I),INDEX_NONE);
		if (Slot==INDEX_NONE) Slot=Links.AddDefaulted();
		Links[Slot].Motors.Add(I);
	}
	Links.RemoveAll([&](FTransmission& Link)
	{
		if (Link.Motors.Num()==1 && Motors[Link.Motors[0]].Gears.Num()==1)
		{
			Direct.Add(Link.Motors[0]);
			return true;
		}
		Link.Prepare(Motors);
		return false;
	});
	Projection.SetNum(Size);
	for (const int M:Direct)
	{
		const auto& A=Motors[M];
		const auto& G=A.Gears[0];
		const double S=FMath::Max(A.Profile.Negative,A.Profile.Positive);
		if (S>0. && G.Ratio!=0.) Projection[G.Coordinate].Add({M,1./(G.Ratio*S)});
	}
	for (const auto& Link:Links)
		for (int I=0;I<Link.Motors.Num();++I)
			for (int K=0;K<Link.Axes.Num();++K)
			{
				const double P=Link.Inverse[I*Link.Axes.Num()+K];
				if (P!=0. && Link.Scale[K]>0.) Projection[Link.Axes[K]].Add({Link.Motors[I],P/Link.Scale[K]});
			}
}
void FTransmission::Prepare(const TArray<FActuator>& Source)
{
	for (int M:Motors)
	{
		const auto& Motor=Source[M];
		Capacity.Add(FMath::Max(Motor.Profile.Positive,Motor.Profile.Negative));
		for (auto Gear:Motor.Gears) Axes.AddUnique(Gear.Coordinate);
	}
	const int R=Axes.Num(),C=Motors.Num();
	Forward.Init(0.,R*C);
	Scale.Init(0.,R);
	for (int I=0;I<C;++I)
		for (auto G:Source[Motors[I]].Gears)
		{
			const int K=Axes.IndexOfByKey(G.Coordinate);
			const double A=G.Ratio*Capacity[I];
			Forward[I*R+K]=A;
			Scale[K]+=FMath::Abs(A);
		}
	for (int J=0;J<Forward.Num();++J) if (Scale[J%R]>0.) Forward[J]/=Scale[J%R];
	Allocation::Pseudo(Forward,R,C,Inverse);
}

namespace Allocation
{
static constexpr double UnitRound=64.*2.2204460492503131e-16;
static double Dot(const double* A,const double* B,int N)
{
	double D=0.;
	for (int I=0;I<N;++I) D+=A[I]*B[I];
	return D;
}
// Modified Gram-Schmidt has a serial dependency between directions,
// not between their entries. Fold the update of Q[k-1] into the read
// for Q[k], so the working vector makes one trip through L1 per column.
// Keep the four residue classes separate up to the scalar reduction.
#if defined(_MSC_VER) && !defined(__clang__)
#pragma float_control(precise,on,push)
#endif
template<class Packet>
static FORCENOINLINE void ReducePackets(const double* RESTRICT Basis,double* RESTRICT Data,int N,int Count,double* Weights)
{
	const int Blocks=N/4;
	auto Sum=[](typename Packet::V X)
	{
		double S[4];
		Packet::Write(X,S);
		return (S[0]+S[2])+(S[1]+S[3]);
	};
	double Previous=0.;
	const double* Prior=Basis;
	for (int Pass=0;Pass<2;++Pass)
		for (int J=0;J<Count;++J)
		{
			const double* const Next=Basis+N*J;
			auto Value=Packet::All(0.);
			if (Previous!=0.)
			{
				const auto Scale=Packet::All(Previous);
				for (int K=0;K<Blocks;++K)
				{
					const int I=4*K;
					const auto X=Packet::Sub(Packet::Read(Data+I),Packet::Mul(Scale,Packet::Read(Prior+I)));
					Value=Packet::Add(Value,Packet::Mul(X,Packet::Read(Next+I)));
					Packet::Write(X,Data+I);
				}
			}
			else
			{
				for (int K=0;K<Blocks;++K)
					Value=Packet::Add(Value,Packet::Mul(Packet::Read(Data+4*K),Packet::Read(Next+4*K)));
			}
			Previous=Sum(Value);
			Prior=Next;
			if (Weights) Weights[J]+=Previous;
		}
	if (Previous!=0.) for (int I=0;I<N;++I) Data[I]-=Previous*Prior[I];
}
#if defined(_MSC_VER) && !defined(__clang__)
#pragma float_control(pop)
#endif
static void Reduce(TConstArrayView<double> Basis,TArray<double>& Direction,double* Weights=nullptr)
{
	const int N=Direction.Num();
	if (!N || Basis.IsEmpty()) return;
	if (N>=32 && (N&3)==0)
	{
#if UAI_DYNAMIC_AVX2
		if (FWidePacket::Supported())
			return ReducePackets<FWidePacket>(Basis.GetData(),Direction.GetData(),N,Basis.Num()/N,Weights);
#endif
		ReducePackets<FNativePacket>(Basis.GetData(),Direction.GetData(),N,Basis.Num()/N,Weights);
		return;
	}
	double* RESTRICT Data=Direction.GetData();
	for (int Pass=0;Pass<2;++Pass)
		for (int Offset=0;Offset<Basis.Num();Offset+=N)
		{
			const double* RESTRICT Col=Basis.GetData()+Offset;
			double D=Dot(Col,Data,N);
			if (D!=0.) for (int I=0;I<N;++I) Data[I]-=D*Col[I];
			if (Weights) Weights[Offset/N]+=D;
		}
}
bool Protect(TArray<double>& Basis,TArray<double>& Candidate)
{
	const int N=Candidate.Num();
	const double Scale=Dot(Candidate.GetData(),Candidate.GetData(),N);
	if (!N || Basis.Num()/N>=N || !(Scale>0.)) return false;
	Reduce(Basis,Candidate);
	const double D=Dot(Candidate.GetData(),Candidate.GetData(),N);
	if (D<=Scale*FMath::Square(UnitRound*N)) return false;
	const double R=1./FMath::Sqrt(D);
	for (auto& C:Candidate) C*=R;
	Basis.Append(Candidate);
	return true;
}

// A pivoted QR of the actual free columns. Only rank loss needs the
// (slower) minimum-norm solve. No squared condition number in either path.
static bool Factor(TArray<double>& Work,int N,int Columns,int32* Order,double* R,FAllocationStats& Stats)
{
	FMemory::Memzero(R,sizeof(double)*Columns*Columns);
	for (int I=0;I<Columns;++I) Order[I]=I;
	double Floor=0.;
	for (int C=0;C<Columns;++C)
	{
		int Pivot=C;
		double Best=-1.;
		for (int K=C;K<Columns;++K)
		{
			const double* X=Work.GetData()+N*Order[K];
			const double Norm=Dot(X,X,N);
			if (Norm>Best) {Best=Norm;Pivot=K;}
		}
		if (!C) Floor=FMath::Square(UnitRound*FMath::Max(N,Columns))*Best;
		if (Best<=Floor) { ++Stats.RankLosses;return false; }
		if (Pivot!=C)
		{
			Swap(Order[C],Order[Pivot]);
			for (int I=0;I<C;++I) Swap(R[I*Columns+C],R[I*Columns+Pivot]);
		}
		auto* V=Work.GetData()+N*Order[C];
		const double Length=FMath::Sqrt(Best);
		R[C*Columns+C]=Length;
		for (int I=0;I<N;++I) V[I]/=Length;
		for (int K=C+1;K<Columns;++K)
		{
			auto* T=Work.GetData()+N*Order[K];
			for (int Pass=0;Pass<2;++Pass)
			{
				const double D=Dot(T,V,N);
				for (int I=0;I<N;++I) T[I]-=D*V[I];
				R[C*Columns+K]+=D;
			}
		}
	}
	return true;
}
static void Substitute(const TArray<double>& Work,const TArray<double>& Residual,int Columns,
	const int32* Order,const double* R,TArray<double>& Result)
{
	const int N=Residual.Num();
	TArray<double,TInlineAllocator<32>> H;
	H.SetNumUninitialized(Columns);
	for (int C=0;C<Columns;++C) H[C]=Dot(Work.GetData()+N*Order[C],Residual.GetData(),N);
	Result.SetNumUninitialized(Columns);
	for (int I=Columns-1;I>=0;--I)
	{
		for (int J=I+1;J<Columns;++J) H[I]-=R[I*Columns+J]*H[J];
		H[I]/=R[I*Columns+I];
		Result[Order[I]]=H[I];
	}
}
static bool SolveFactor(FSmallResponse::FFactor& F,const TArray<double>& Residual,int Count,
	TArray<double>& Solution,FAllocationStats& Stats,TFunctionRef<void(TArray<double>&)> Gather)
{
	if (F.Q.IsEmpty())
	{
		Gather(F.Q);
		F.Order.SetNumUninitialized(Count);
		F.R.SetNumUninitialized(Count*Count);
		if (!Factor(F.Q,Residual.Num(),Count,F.Order.GetData(),F.R.GetData(),Stats))
		{
			F.Q.Reset();
			return false;
		}
	}
	else ++Stats.FactorReuses;
	Substitute(F.Q,Residual,Count,F.Order.GetData(),F.R.GetData(),Solution);
	return true;
}

static bool FullResponse(FSmallResponse& Dense,const TArray<double>& Residual,TArray<double>& Change,FAllocationStats& Stats)
{
	return SolveFactor(Dense.Full,Residual,Residual.Num(),Change,Stats,[&](TArray<double>& Q){ Q=Dense.Matrix; });
}
// Bound work by the actual rectangular QR and box dimensions. A one-axis
// reduction in the protected rank must not switch a medium-size system
// from one factorization into hundreds of complete response products.
// Larger systems still have the matrix-free path with identical bounds.
static bool FitReduced(int N,int K)
{
	return K>0 && N<=512 && K<=128 && int64(N)*K*K<=2097152;
}

void FTangent::Prepare(FOperator Apply,TConstArrayView<double> Guards,TConstArrayView<int8> Side,FAllocationStats& Stats)
{
	N=Side.Num();
	Ready=true;
	Basis.Reset();Bounds.Reset();Q.Reset();R.Reset();Pinv.Reset();Order.Reset();Whitened.Reset();
	if (!N) {Fixed=0;return;}
	Basis.Append(Guards.GetData(),Guards.Num());
	TArray<double> E;
	for (int I=0;I<N;++I) if (Side[I])
	{
		E.Init(0.,N);E[I]=1.;
		if (Protect(Basis,E)) Bounds.Add(I);
	}
	Fixed=Basis.Num()/N;
	const int K=N-Fixed;
	// Rank, not total actuator count, controls this choice. Complete the
	// *small* orthogonal complement with pivoted coordinate directions.
	// Avoid a nearly dependent column when most coordinates are protected.
	if (!FitReduced(N,K)) return;
	if (N>32)
	{
		TArray<double,TInlineAllocator<128>> Diagonal;
		Diagonal.Init(1.,N);
		for (int I=0;I<Fixed;++I)
			for (int J=0;J<N;++J) Diagonal[J]-=FMath::Square(Basis[I*N+J]);
		for (int I=0;I<K;++I)
		{
			if (Input::FNativePhase::Cancelled()) {Basis.SetNum(N*Fixed,EAllowShrinking::No);return;}
			int M=0;
			for (int J=1;J<N;++J) if (Diagonal[J]>Diagonal[M]) M=J;
			E.Init(0.,N);E[M]=1.;
			if (!Protect(Basis,E)) {Basis.SetNum(N*Fixed,EAllowShrinking::No);return;}
			for (int J=0;J<N;++J) Diagonal[J]-=FMath::Square(E[J]);
		}
	}
	else for (int I=0;I<N && Basis.Num()<N*N;++I)
	{
		E.Init(0.,N);E[I]=1.;
		Protect(Basis,E);
	}
	auto Columns=[&]()
	{
		Q.Reset();
		for (int J=Fixed;J<N;++J) {Apply(MakeArrayView(Basis.GetData()+J*N,N),E,false);Q.Append(E);}
	};
	Columns();
	Order.SetNumUninitialized(K);
	R.SetNumUninitialized(K*K);
	if (!Factor(Q,N,K,Order.GetData(),R.GetData(),Stats))
	{
		Columns();
		Pseudo(Q,N,K,Pinv);
	}
}

bool FTangent::Product(FOperator Apply,TArray<double>& Source,TArray<double>& Bound,TArray<double>& Out,bool Adjoint) const
{
	Out.Init(0.,N);
	if (!N) return true;
	auto AddBasis=[&](int I,double Weight,TArray<double>& X)
	{
		if (!Weight) return;
		const auto* V=Basis.GetData()+I*N;
		for (int J=0;J<N;++J) X[J]+=V[J]*Weight;
	};
	TArray<double> Initial,Right=Source,Temp;
	Initial.Init(0.,N);
	const int K=N-Fixed;
	if (Adjoint) Bound.Init(0.,N);
	else if (!Bounds.IsEmpty() && !Bound.IsEmpty())
	{
		// Orthogonalized coordinate rows form a triangular solve.
		for (int I=0;I<Bounds.Num();++I)
		{
			const int J=Bounds[I],Row=Fixed-Bounds.Num()+I;
			AddBasis(Row,(Bound[J]-Initial[J])/Basis[Row*N+J],Initial);
		}
		Apply(Initial,Temp,false);
		for (int I=0;I<N;++I) Right[I]-=Temp[I];
	}
	if (K && Q.IsEmpty())
	{
		// Apply (F P)^+ or its transpose with the same projection P and
		// zero initial vector. Only allocate vectors, never an NxN inverse.
		auto Mul=[&](TArray<double>& X,TArray<double>& Y,bool Flip)
		{
			if (Flip) { Apply(X,Y,true); Reduce(Basis,Y); }
			else { Temp=X;Reduce(Basis,Temp);Apply(Temp,Y,false); }
		};
		TArray<double> P,G,Y;
		Mul(Right,G,!Adjoint);P=G;
		double D=Dot(G.GetData(),G.GetData(),N);
		const double InitialNorm=D;
		for (int It=0;It<2*N+8 && D>1.e-22*InitialNorm;++It)
		{
			if (Input::FNativePhase::Cancelled()) return false;
			Mul(P,Y,Adjoint);
			const double YY=Dot(Y.GetData(),Y.GetData(),N);
			if (!(YY>0.)) break;
			const double Alpha=D/YY;
			for (int I=0;I<N;++I) {Out[I]+=Alpha*P[I];Right[I]-=Alpha*Y[I];}
			Mul(Right,G,!Adjoint);
			const double Next=Dot(G.GetData(),G.GetData(),N);
			for (int I=0;I<N;++I) P[I]=G[I]+(Next/D)*P[I];
			D=Next;
		}
		if (!Adjoint) Reduce(Basis,Out);
	}
	else if (K>0 && !Adjoint)
	{
		if (Pinv.IsEmpty()) Substitute(Q,Right,K,Order.GetData(),R.GetData(),Temp);
		for (int I=0;I<K;++I)
			AddBasis(Fixed+I,Pinv.IsEmpty()?Temp[I]:Dot(Pinv.GetData()+I*N,Right.GetData(),N),Out);
	}
	else if (K>0)
	{
		Temp.SetNumUninitialized(K);
		for (int I=0;I<K;++I)
		{
			const int Col=Pinv.IsEmpty()?Order[I]:I;
			Temp[I]=Dot(Basis.GetData()+(Fixed+Col)*N,Right.GetData(),N);
			if (Pinv.IsEmpty())
			{
				for (int J=0;J<I;++J) Temp[I]-=R[J*K+I]*Temp[J];
				Temp[I]/=R[I*K+I];
			}
			const double* V=Pinv.IsEmpty()?Q.GetData()+Col*N:Pinv.GetData()+I*N;
			for (int J=0;J<N;++J) Out[J]+=Temp[I]*V[J];
		}
	}
	if (!Adjoint) for (int I=0;I<N;++I) Out[I]+=Initial[I];
	else if (Bounds.Num())
	{
		Apply(Out,Temp,true);
		for (int I=0;I<N;++I) Temp[I]=Source[I]-Temp[I];
		for (int I=Bounds.Num()-1;I>=0;--I)
		{
			const int J=Bounds[I],Row=Fixed-Bounds.Num()+I;
			const double* V=Basis.GetData()+Row*N;
			Bound[J]=Dot(V,Temp.GetData(),N)/V[J];
			Temp[J]-=Bound[J];
		}
	}
	return true;
}

// For a highly protected layer F Z P = Q R. In coordinates y = R P^T z
// the residual is a Euclidean projection of q = Q^T b, and every motor
// bound is still present as a row of W = Z P R^-1. Reuse W for different
// reactions and moving boxes. Never form normal equations of F.
bool FTangent::Box(TConstArrayView<double> B,TConstArrayView<double> Lo,TConstArrayView<double> Hi,
	TArray<double>& X,TArray<int8>& Side,TArray<double>& Lambda,FAllocationStats& Stats)
{
	const int K=N-Fixed;
	if (!Pinv.IsEmpty() || !FitReduced(N,K)) return false;
	if (Whitened.IsEmpty())
	{
		Whitened.SetNumUninitialized(N*K);
		for (int I=0;I<N;++I)
		{
			auto* Row=Whitened.GetData()+I*K;
			for (int J=0;J<K;++J)
			{
				double V=Basis[(Fixed+Order[J])*N+I];
				for (int L=0;L<J;++L) V-=R[L*K+J]*Row[L];
				Row[J]=V/R[J*K+J];
			}
		}
	}
	auto W=[&](int I){return Whitened.GetData()+K*I;};
	TArray<int,TInlineAllocator<32>> Active;
	TArray<double,TInlineAllocator<128>> Scratch;
	Scratch.SetNumZeroed(4*K);
	double* Desired=Scratch.GetData();
	double* Current=Desired+K;
	double* Direction=Current+K;
	double* Dual=Direction+K;
	TArray<double,TInlineAllocator<128>> Rows;
	for (int I=0;I<K;++I) Desired[I]=Dot(Q.GetData()+N*Order[I],B.GetData(),N);
	Side.Init(0,N);
	X.Init(0.,N);
	for (int It=0;It<4*K+8;++It)
	{
		++Stats.BoxSteps;
		// A newly hit box face only adds one row to this ordered
		// QR. A release invalidates its suffix, never the prefix.
		for (int Keep=Rows.Num()/K;Keep<Active.Num();++Keep)
		{
			const int I=Active[Keep];
			const int At=Rows.Num();
			Rows.Append(W(I),K);
			double* Row=Rows.GetData()+At;
			for (int Pass=0;Pass<2;++Pass) for (int J=0;J<At;J+=K)
			{
				const double D=Dot(Row,Rows.GetData()+J,K);
				for (int C=0;C<K;++C) Row[C]-=D*Rows[J+C];
			}
			const double D=FMath::Sqrt(Dot(Row,Row,K));
			if (!(D>UnitRound*N)) return false;
			for (int C=0;C<K;++C) Row[C]/=D;
		}
		for (int I=0;I<K;++I) Direction[I]=Desired[I]-Current[I];
		for (int I=0;I<Active.Num();++I)
		{
			const auto* V=Rows.GetData()+I*K;
			Dual[I]=Dot(Direction,V,K);
			for (int J=0;J<K;++J) Direction[J]-=V[J]*Dual[I];
		}
		int Hit=INDEX_NONE;
		double Alpha=1.;
		for (int I=0;I<N;++I) if (!Side[I])
		{
			const double D=Dot(Direction,W(I),K);
			if (FMath::Abs(D)<UnitRound*N) continue;
			const double A=((D>0.?Hi[I]:Lo[I])-X[I])/D;
			if (A<Alpha) {Alpha=FMath::Max(0.,A);Hit=I;}
		}
		for (int J=0;J<K;++J) Current[J]+=Alpha*Direction[J];
		for (int I=0;I<N;++I) X[I]=Dot(Current,W(I),K);
		if (Hit>=0)
		{
			if (Active.Num()>=K) return false;
			Side[Hit]=Lo[Hit]==Hi[Hit]?2:Dot(Direction,W(Hit),K)>0.?1:-1;
			Active.Add(Hit);
			continue;
		}
		Lambda.Init(0.,N);
		int Release=INDEX_NONE;
		double Wrong=1.e-11;
		for (int I=Active.Num()-1;I>=0;--I)
		{
			const int M=Active[I];
			const double V=Dot(W(M),Rows.GetData()+I*K,K);
			if (!(V>UnitRound*N)) return false;
			const double L=Dual[I]/V;
			Lambda[M]=L;
			if (Side[M]!=2 && -Side[M]*L>Wrong) {Wrong=-Side[M]*L;Release=I;}
			for (int J=0;J<I;++J) Dual[J]-=L*Dot(W(M),Rows.GetData()+J*K,K);
		}
		if (Release>=0)
		{
			Side[Active[Release]]=0;
			Active.RemoveAt(Release,1,EAllowShrinking::No);
			Rows.SetNum(Release*K,EAllowShrinking::No);
			continue;
		}
		for (int I=0;I<N;++I)
		{
			const double V=Side[I]?Side[I]==1?Hi[I]:Lo[I]:FMath::Clamp(X[I],Lo[I],Hi[I]);
			if (!(FMath::Abs(V-X[I])<=1.e-11)) return false;
			X[I]=V;
		}
		return true;
	}
	return false;
}

bool FTangent::FreeSolution(FOperator Apply,TConstArrayView<double> Guards,TArray<double>& B,
	TConstArrayView<double> Lo,TConstArrayView<double> Hi,TArray<double>& X,TArray<double>& Y,
	TArray<int8>& Side,FAllocationStats& Stats)
{
	const int M=B.Num();
	if (M<=32 || M>512 || Guards.IsEmpty()) return false;
	const int K=M-Guards.Num()/M;
	if (!FitReduced(M,K)) return false;
	// Keep the same protected basis for both free and saturated solves.
	if (!Ready)
	{
		Side.Init(0,M);
		Prepare(Apply,Guards,Side,Stats);
		++Stats.ReducedBuilds;
	}
	else ++Stats.FactorReuses;
	if (Q.IsEmpty()) return false;
	TArray<double> Empty;
	if (!Product(Apply,B,Empty,X,false)) return false;
	TArray<double> Lambda;
	Side.Init(0,M);
	for (int I=0;I<M;++I)
		if (!(X[I]>=Lo[I] && X[I]<=Hi[I]))
		{
			if (!Box(B,Lo,Hi,X,Side,Lambda,Stats)) return false;
			break;
		}
	Apply(X,Y,false);
	TArray<double> F,G;
	F.SetNumUninitialized(M);
	double Scale=1.,Worst=0.,Leak=0.,Peak=0.;
	for (int I=0;I<M;++I)
	{
		Scale=FMath::Max(Scale,1.+FMath::Abs(B[I]));
		F[I]=Y[I]-B[I];Peak=FMath::Max(Peak,FMath::Abs(F[I]));
	}
	// Verify the original projected gradient, independently of the QR.
	Apply(F,G,true);
	if (!Lambda.IsEmpty()) for (int I=0;I<M;++I) G[I]+=Lambda[I];
	Reduce(Guards,G);
	for (double Xg:G) Worst=FMath::Max(Worst,FMath::Abs(Xg));
	for (int I=0;I<Guards.Num();I+=M)
		Leak=FMath::Max(Leak,FMath::Abs(Dot(Guards.GetData()+I,X.GetData(),M)));
	if (!(Worst<=1.e-10*Scale && Leak<=1.e-11)) return false;
	Stats.Leak=FMath::Max(Stats.Leak,Leak);
	Stats.Kkt=FMath::Max(Stats.Kkt,Worst/Scale);
	Stats.RequestResidual=FMath::Max(Stats.RequestResidual,Peak);
	if (!Lambda.IsEmpty()) ++Stats.BoxSolutions;
	++Stats.Calls;++Stats.SubProblems;++Stats.ReducedSolved;
	return true;
}

// Dense columns for a genuinely small active set. Larger, often redundant
// manifolds are solved without assembling JHJ^T or the motor Jacobian.
// Product accepts pre-scaled coordinates; the right diagonal is supplied
// by the caller. Each restart uses the measured residual, not a Hessenberg
// estimate as the final answer.
bool Schur(TFunctionRef<bool(TConstArrayView<double>,TArray<double>&)> Product,
	const TArray<double>& B,TArray<double>& X,FAllocationStats& Stats,double Relative)
{
	const int N=B.Num();
	if (!N) {X.Reset();return true;}
	TArray<double> Col,Probe;
	if (N<=8)
	{
		FSmallResponse Block;
		Probe.Init(0.,N);
		for (int I=0;I<N;++I)
		{
			Probe[I]=1.;
			if (!Product(Probe,Col)) return false;
			Block.Matrix.Append(Col);
			Probe[I]=0.;
		}
		if (FullResponse(Block,B,X,Stats)) return true;
		TArray<double> Inv;
		Pseudo(Block.Matrix,N,N,Inv);
		X.SetNumUninitialized(N);
		for (int I=0;I<N;++I) X[I]=Dot(Inv.GetData()+I*N,B.GetData(),N);
		return true;
	}
	const int M=FMath::Min(24,N);
	const double Original=FMath::Sqrt(Dot(B.GetData(),B.GetData(),N));
	if (!FMath::IsFinite(Original)) return false;
	const double Stop=FMath::Max(1.e-13,FMath::Min(Relative,FMath::Sqrt(Original))*Original);
	X.Init(0.,N);
	TArray<double> Residual=B,Q;
	Q.SetNumUninitialized((M+1)*N);
	for (int Restart=0;Restart<2;++Restart)
	{
		double R[25][24]{},C[24]{},S[24]{},Y[25]{};
		const double Norm=Y[0]=FMath::Sqrt(Dot(Residual.GetData(),Residual.GetData(),N));
		if (Norm<=Stop) return true;
		for (int J=0;J<N;++J) Q[J]=Residual[J]/Norm;
		int K=0;
		for (;K<M;++K)
		{
			if (Input::FNativePhase::Cancelled() || !Product(MakeArrayView(Q.GetData()+K*N,N),Col)) return false;
			for (int Pass=0;Pass<2;++Pass)
				for (int J=0;J<=K;++J)
				{
					const auto* V=Q.GetData()+N*J;
					const double D=Dot(Col.GetData(),V,N);
					R[J][K]+=D;
					for (int I=0;I<N;++I) Col[I]-=D*V[I];
				}
			double More=R[K+1][K]=FMath::Sqrt(Dot(Col.GetData(),Col.GetData(),N));
			for (int J=0;J<K;++J)
			{
				const double A=R[J][K],D=R[J+1][K];
				R[J][K]=C[J]*A+S[J]*D;
				R[J+1][K]=C[J]*D-S[J]*A;
			}
			double Length=FMath::Sqrt(FMath::Square(R[K][K])+More*More);
			if (!(Length>1.e-14)) break;
			C[K]=R[K][K]/Length;
			S[K]=More/Length;
			R[K][K]=Length;
			Y[K+1]=-S[K]*Y[K];Y[K]*=C[K];
			if (FMath::Abs(Y[K+1])<=Stop || More<1.e-14) {++K;break;}
			for (int I=0;I<N;++I) Q[(K+1)*N+I]=Col[I]/More;
		}
		if (!K) return false;
		TArray<double> Trial=X;
		for (int I=K-1;I>=0;--I)
		{
			for (int J=I+1;J<K;++J) Y[I]-=R[I][J]*Y[J];
			Y[I]/=R[I][I];
			for (int J=0;J<N;++J) Trial[J]+=Y[I]*Q[I*N+J];
		}
		if (!Product(Trial,Col)) return false;
		for (int I=0;I<N;++I) Residual[I]=B[I]-Col[I];
		const double After=FMath::Sqrt(Dot(Residual.GetData(),Residual.GetData(),N));
		if (!(After<Norm)) return Restart!=0;
		X=MoveTemp(Trial);
		if (After<=Stop || After>.5*Norm) return After<.5*Original;
	}
	return true;
}

// Follow the piecewise-linear normal map y+(F-I)clip(y)=b+t*d.
// Unequal observation and actuation spaces need not give a monotone F.
// On a fold the continuation parameter changes direction, rather than
// releasing and immediately hitting the same bound forever.
static bool TraceFeedback(FOperator Apply,const TArray<double>& B,TConstArrayView<double> Low,
	TConstArrayView<double> High,TArray<double>& X,TArray<double>& Observed,TArray<int8>& Side,
	double& Best,FAllocationStats& Stats)
{
	const int N=B.Num();
	// Bound dense scratch only. Large mechanisms keep the operator path.
	if (N>192 || !N) return true;
	TArray<double> Y,D,Point,Image,Inverse,Axis,Column,Pivot;
	TArray<int8> Face;
	Inverse.AddZeroed(N*N);
	Axis.AddZeroed(N);
	Point.SetNumUninitialized(N);
	D.SetNumUninitialized(N);
	Face.SetNumUninitialized(N);
	for (int I=0;I<N;++I)
	{
		Inverse[I*N+I]=1.;
		const bool Top=X[I]!=0.?X[I]>0.:B[I]>=0.;
		Face[I]=Top?1:-1;
		D[I]=Face[I]*(1.+FMath::Min(1.,FMath::Abs(X[I])));
		Point[I]=Top?High[I]:Low[I];
	}
	Apply(Point,Image,false);
	Y.SetNumUninitialized(N);
	double T=0.;
	for (int I=0;I<N;++I)
	{
		Y[I]=Point[I]+B[I]-Image[I];
		T=FMath::Max(T,(Point[I]-Y[I])/D[I]);
	}
	for (int I=0;I<N;++I) Y[I]+=T*D[I];
	double Sign=-1.;
	for (int Pass=0;Pass<6*N+4;++Pass)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		double Step=Sign<0.?T:DBL_MAX;
		int Change=INDEX_NONE;
		for (int I=0;I<N;++I)
		{
			if (High[I]<=Low[I] || D[I]==0.) continue;
			const double V=Sign*D[I];
			if (Face[I]*V>0.) continue;
			const bool Upper=Face[I]?Face[I]>0:V>0.;
			const double Event=((Upper?High[I]:Low[I])-Y[I])/V;
			if (Event<Step) {Step=FMath::Max(0.,Event);Change=I;}
		}
		if (Step==DBL_MAX || !FMath::IsFinite(Step)) break;
		T+=Sign*Step;
		for (int I=0;I<N;++I) Y[I]+=Sign*Step*D[I];
		if (Change==INDEX_NONE)
		{
			for (int I=0;I<N;++I)
			{
				if (!FMath::IsFinite(Y[I])) return true;
				Point[I]=FMath::Clamp(Y[I],Low[I],High[I]);
			}
			Apply(Point,Image,false);
			double Error=0.;
			for (int I=0;I<N;++I)
			{
				if (!FMath::IsFinite(Image[I])) return true;
				const double Want=FMath::Clamp(Point[I]+B[I]-Image[I],Low[I],High[I]);
				Error=FMath::Max(Error,FMath::Abs(Want-Point[I]));
			}
			if (FMath::IsFinite(Error) && Error<Best)
			{
				Best=Error;X=MoveTemp(Point);Observed=MoveTemp(Image);Side=MoveTemp(Face);
			}
			break;
		}
		// One Jacobian column changes. Update its inverse and the same
		// tangent by a rank-one pivot. Arrays are column major.
		++Stats.Iterations;
		if (Face[Change])
		{
			Y[Change]=Face[Change]>0?High[Change]:Low[Change];
			Face[Change]=0;
			Axis[Change]=1.;
			Apply(Axis,Column,false);
			Axis[Change]=0.;
			Pivot.Init(0.,N);
			for (int J=0;J<N;++J) if (Column[J]!=0.)
				for (int I=0;I<N;++I) Pivot[I]+=Column[J]*Inverse[J*N+I];
		}
		else
		{
			Face[Change]=Sign*D[Change]>0.?1:-1;
			Y[Change]=Face[Change]>0?High[Change]:Low[Change];
			Pivot.Reset();Pivot.Append(Inverse.GetData()+N*Change,N);
		}
		const double Den=Pivot[Change];
		if (!FMath::IsFinite(Den) || FMath::Abs(Den)<1.e-12) break;
		if (Den<0.) Sign=-Sign;
		Pivot[Change]-=1.;
		for (double& V:Pivot) V/=Den;
		const double Rate=D[Change];
		for (int I=0;I<N;++I) D[I]-=Pivot[I]*Rate;
		for (int J=0;J<N;++J)
		{
			const double Factor=Inverse[J*N+Change];
			if (Factor!=0.) for (int I=0;I<N;++I) Inverse[J*N+I]-=Pivot[I]*Factor;
		}
	}
	return true;
}

// The unconstrained effort request at the resulting velocity is
// u(x)=b+x-Fx. A saturated actuator delivers its own bound. The part
// it cannot supply is not a new objective for other actuators.
bool Feedback(FOperator Apply,const TArray<double>& B,TConstArrayView<double> Low,TConstArrayView<double> High,
	TArray<double>& X,TArray<double>& Observed,TArray<int8>& Side,FAllocationStats& Stats,FSmallResponse* Dense)
{
	const int N=B.Num();
	++Stats.Calls;
	TArray<int8> Active,BestSide;
	TArray<double> Right,Full,Image,Iterate,Step,Rhs,Trial;
	TArray<int> Free;
	if (Side.Num()==N) { Active=Side;++Stats.WarmStarts; }
	else Active.Init(0,N);
	Iterate.Init(0.,N);
	for (int I=0;I<N;++I)
	{
		if (High[I]==Low[I]) Active[I]=-1;
		if (Active[I]) Iterate[I]=Active[I]<0?Low[I]:High[I];
	}
	// Remain feasible throughout. Jumping to every violated bound
	// simultaneously can flip competing groups back and forth.
	constexpr double UnitCommand=1.e-7;
	double Best=DBL_MAX;
	Right.SetNumUninitialized(N);
	int Freed=INDEX_NONE;
	for (int Pass=0;Pass<2*N+4;++Pass)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		if (!Pass && Side.Num()!=N) Image.Init(0.,N);
		else Apply(Iterate,Image,false);
		double Worst=0.,FreeError=0.,ReleaseError=0.;
		int Release=INDEX_NONE;
		Free.Reset();
		for (int I=0;I<N;++I)
		{
			const double Gap=Right[I]=B[I]-Image[I];
			Worst=FMath::Max(Worst,FMath::Abs(FMath::Clamp(Iterate[I]+Gap,Low[I],High[I])-Iterate[I]));
			if (!Active[I])
			{
				Free.Add(I);
				FreeError=FMath::Max(FreeError,FMath::Abs(Gap));
			}
			else if (High[I]>Low[I] && -Active[I]*Gap>ReleaseError)
			{
				Release=I;
				ReleaseError=-Active[I]*Gap;
			}
		}
		if (Worst<Best)
		{
			Best=Worst;X=Iterate;Observed=Image;BestSide=Active;
			if (Best<=UnitCommand) break;
		}
		if (FreeError<=UnitCommand)
		{
			if (Release==INDEX_NONE) break;
			Active[Release]=0;
			Freed=Release;
			continue;
		}
		const int K=Free.Num();
		++Stats.SubProblems;
		Rhs.SetNumUninitialized(K);
		for (int J=0;J<K;++J) Rhs[J]=Right[Free[J]];
		auto Multiply=[&](TConstArrayView<double> V,TArray<double>& Y)
		{
			if (K==N) Apply(V,Y,false);
			else
			{
				Full.Init(0.,N);
				for (int J=0;J<K;++J) Full[Free[J]]=V[J];
				Apply(Full,Trial,false);
				Y.SetNumUninitialized(K);
				for (int J=0;J<K;++J) Y[J]=Trial[Free[J]];
			}
			return true;
		};
		if (!(K==N && Dense && FullResponse(*Dense,Rhs,Step,Stats)))
		{
			if (!Schur(Multiply,Rhs,Step,Stats,1.e-7))
			{
				if (Input::FNativePhase::Cancelled()) return false;
				break;
			}
		}
		double Alpha=1.;
		int Hit=INDEX_NONE;
		for (int J=0;J<K;++J)
		{
			const int I=Free[J];
			const double V=Step[J];
			if (V==0.) continue;
			const double T=((V>0.?High[I]:Low[I])-Iterate[I])/V;
			if (T<Alpha) { Alpha=FMath::Max(T,0.);Hit=J; }
		}
		for (int J=0;J<K;++J)
		{
			const int I=Free[J];
			Iterate[I]=FMath::Clamp(Iterate[I]+Alpha*Step[J],Low[I],High[I]);
		}
		if (Hit!=INDEX_NONE)
		{
			const int I=Free[Hit];
			if (I==Freed && Alpha==0.) break;
			Active[I]=Step[Hit]>0.?1:-1;
			Iterate[I]=Active[I]>0?High[I]:Low[I];
		}
		Freed=INDEX_NONE;
		++Stats.Iterations;
	}
	if (Best>UnitCommand && !TraceFeedback(Apply,B,Low,High,X,Observed,BestSide,Best,Stats)) return false;
	Side=MoveTemp(BestSide);
	if (Best>UnitCommand) ++Stats.Approximate;
	Stats.Kkt=FMath::Max(Stats.Kkt,Best);
	for (int I=0;I<N;++I)
	{
		if (Side[I]) ++Stats.Limited;
		Stats.RequestResidual=FMath::Max(Stats.RequestResidual,FMath::Abs(Observed[I]-B[I]));
	}
	return true;
}

// Solve in the tangent space of the protected observables and the
// saturated actuators. Zero is feasible even with asymmetric capacity.
// Fixed axes are eliminated rather than perturbed by a ridge term.
bool Bounded(FOperator Apply,TConstArrayView<double> B,TConstArrayView<double> Low,TConstArrayView<double> High,
	TConstArrayView<double> Preserve,TArray<double>& X,TArray<double>& Predicted,FAllocationStats& Stats,FSmallResponse* Dense,TArray<int8>* Activity,TArray<double>* Previous)
{
	const int N=B.Num();
	X.Init(0.,N);
	Predicted.Init(0.,N);
	if (!N) return true;
	++Stats.Calls;
	const int Guards=Preserve.Num()/N;
	if (Guards>=N) {++Stats.FullRank;return true;}
	TArray<double> Basis,Probe,Y,Residual,Gradient,Projected,Free,Change,Response,Multipliers;
	TArray<int32> Bound;
	TArray<int8> Side;
	Side.Init(0,N);
	double Scale=1.;
	for (int I=0;I<N;++I)
	{
		Scale=FMath::Max(Scale,1.+FMath::Abs(B[I]));
		if (!(Low[I]<High[I])) Side[I]=2;
	}
	double Error=DBL_MAX;
	bool Iterative=N>32;
	// With no protected direction the orthogonal complement of any
	// active box is exactly the remaining coordinate axes.
	const bool Coordinate=!Guards && (Iterative || Dense);
	const bool Seed=Coordinate && Iterative;
	// CGLS does not complete the basis. Borrow the immutable primary
	// directions until the first active motor actually needs a new one.
	bool Borrowed=false;
	auto BasisView=[&]() -> TConstArrayView<double> { return Borrowed?Preserve:TConstArrayView<double>(Basis); };
	auto ProjectFree=[&](TArray<double>& V)
	{
		if (Coordinate) { for (int I:Bound) V[I]=0.; }
		else Reduce(BasisView(),V);
	};
	if (Seed)
	{
		// Identity is the direct (non-implicit) term of the response.
		// This feasible initial active set is only a guess: the same
		// adjoint and KKT release test below still decide every bound.
		const bool Warm=Previous && Previous->Num()==N;
		if (Warm) ++Stats.WarmStarts;
		for (int I=0;I<N;++I) if (!Side[I])
		{
			const double Guess=Warm?(*Previous)[I]:B[I];
			X[I]=FMath::Clamp(Guess,Low[I],High[I]);
			if (Guess>=High[I]) Side[I]=1;
			else if (Guess<=Low[I]) Side[I]=-1;
		}
	}
	// The operator is linear for this solve. The zero start already
	// has its exact image. Releasing a bound changes only the free
	// directions. The KKT pass and caller consume the same Ax.
	bool Current=!Seed;
	for (int Loop=0;Loop<8*N+32;++Loop)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		++Stats.SubProblems;
		Borrowed=Iterative && Guards>0 && !Side.ContainsByPredicate([](int8 S){return S!=0;});
		Basis.Reset();
		if (!Borrowed) Basis.Append(Preserve.GetData(),Preserve.Num());
		Bound.Reset();
		for (int I=0;I<N;++I) if (Side[I])
		{
			if (Coordinate) { Bound.Add(I);continue; }
			Probe.Init(0.,N);Probe[I]=1.;
			if (Protect(Basis,Probe)) Bound.Add(I);
		}
		const int First=Coordinate?Bound.Num()*N:BasisView().Num();
		if (!Current) Apply(X,Predicted,false);
		Residual.SetNumUninitialized(N);
		for (int I=0;I<N;++I) Residual[I]=B[I]-Predicted[I];
		Change.Init(0.,N);
		if (Loop>4*N+4) Iterative=true;
		if (!First && !Iterative && Dense)
		{
			// With no guard or active bound the tangent basis is I. Solve
			// the full operator directly; trial clipping and KKT still follow.
			if (!FullResponse(*Dense,Residual,Change,Stats))
			{
				TArray<double> Inverse;
				Pseudo(Dense->Matrix,N,N,Inverse);
				for (int C=0;C<N;++C) Change[C]=Dot(Inverse.GetData()+C*N,Residual.GetData(),N);
			}
		}
		else if (First<N*N && !Iterative && Coordinate)
		{
			// N <= 32 on the dense path. Lower and upper stops remove
			// the same column. Recompute the residual, clipping, release
			// multipliers and KKT test for every right-hand side.
			const int Count=N-Bound.Num();
			uint32 Columns=0;
			for (int I=0;I<N;++I) if (!Side[I]) Columns|=uint32(1)<<I;
			if (Dense->Reduced.Num()<N) Dense->Reduced.SetNum(N);
			auto& Cache=Dense->Reduced[Count-1];
			if (Cache.Columns!=Columns)
			{
				Cache.Columns=Columns;
				Cache.Q.Reset();
			}
			auto Gather=[&](TArray<double>& Out)
			{
				Out.Reset(N*Count);
				for (int I=0;I<N;++I) if (!Side[I]) Out.Append(Dense->Matrix.GetData()+I*N,N);
			};
			if (!SolveFactor(Cache,Residual,Count,Y,Stats,Gather))
			{
				Gather(Free);
				TArray<double> Inverse;
				Pseudo(Free,N,Count,Inverse);
				Y.SetNumUninitialized(Count);
				for (int C=0;C<Count;++C) Y[C]=Dot(Inverse.GetData()+C*N,Residual.GetData(),N);
			}
			int Column=0;
			for (int I=0;I<N;++I) if (!Side[I]) Change[I]=Y[Column++];
		}
		else if (First<N*N && !Iterative)
		{
			// Complete the orthonormal basis without building a normal matrix.
			for (int I=0;I<N && Basis.Num()<N*N;++I) if (!Side[I])
			{
				Probe.Init(0.,N);Probe[I]=1.;
				Protect(Basis,Probe);
			}
			Free.Reset();
			const int Count=(Basis.Num()-First)/N;
			auto Columns=[&]()
			{
				for (int Offset=First;Offset<Basis.Num();Offset+=N)
				{
					Apply(MakeArrayView(Basis.GetData()+Offset,N),Response,false);
					Free.Append(Response);
				}
			};
			Columns();
			TArray<int32,TInlineAllocator<32>> Order;
			TArray<double,TInlineAllocator<1024>> R;
			Order.SetNumUninitialized(Count); R.SetNumUninitialized(Count*Count);
			if (Factor(Free,N,Count,Order.GetData(),R.GetData(),Stats))
				Substitute(Free,Residual,Count,Order.GetData(),R.GetData(),Y);
			else
			{
				Free.Reset();Columns();
				TArray<double> Inverse;
				Pseudo(Free,N,Count,Inverse);
				Y.SetNumUninitialized(Count);
				for (int C=0;C<Count;++C) Y[C]=Dot(Inverse.GetData()+C*N,Residual.GetData(),N);
			}
			for (int C=0;C<Count;++C)
				for (int I=0;I<N;++I) Change[I]+=Y[C]*Basis[First+C*N+I];
			Basis.SetNum(First,EAllowShrinking::No);
		}
		else if (First<N*N)
		{
			// CGLS on the projected response, never CG on a non-symmetric F.
			// A non-descent step restarts from the steepest residual.
			++Stats.Iterative;
			Y=Residual;
			Apply(Y,Gradient,true);
			ProjectFree(Gradient);
			Probe=Gradient;
			double Norm=Dot(Gradient.GetData(),Gradient.GetData(),N);
			for (int Iter=0;Iter<2*N+12 && Norm>1.e-22*Scale*Scale;++Iter)
			{
				if ((Iter&15)==0 && Input::FNativePhase::Cancelled()) return false;
				++Stats.Iterations;
				Apply(Probe,Response,false);
				double Along=Dot(Response.GetData(),Y.GetData(),N);
				if (Along<=0.)
				{
					Probe=Gradient;
					Apply(Probe,Response,false);
					Along=Dot(Response.GetData(),Y.GetData(),N);
				}
				const double D=Dot(Response.GetData(),Response.GetData(),N);
				if (!(D>0. && Along>0.)) break;
				double Step=Along/D;
				double* const Update=Change.GetData();
				double* const Direction=Probe.GetData();
				double* const ErrorVector=Y.GetData();
				const double* const Product=Response.GetData();
				for (int I=0;I<N;++I) {Update[I]+=Step*Direction[I]; ErrorVector[I]-=Step*Product[I];}
				Apply(Y,Gradient,true);
				ProjectFree(Gradient);
				const double Updated=Dot(Gradient.GetData(),Gradient.GetData(),N);
				const double Beta=Updated/Norm;
				for (int I=0;I<N;++I) Direction[I]=Gradient.GetData()[I]+Beta*Direction[I];
				Norm=Updated;
			}
			ProjectFree(Change);
		}
		double Alpha=1.;
		int Hit=INDEX_NONE;
		for (int I=0;I<N;++I) if (!Side[I] && FMath::Abs(Change[I])>UnitRound*N)
		{
			const double A=((Change[I]>0.? High[I]:Low[I])-X[I])/Change[I];
			if (A<Alpha) {Alpha=FMath::Max(0.,A);Hit=I;}
		}
		for (int I=0;I<N;++I) X[I]=FMath::Clamp(X[I]+Alpha*Change[I],Low[I],High[I]);
		Current=false;
		if (Hit>=0)
		{
			Side[Hit]=Change[Hit]>0.?1:-1;
			++Stats.Limited;
			continue;
		}
		// Recover multipliers from QR of active unit normals modulo the
		// protected subspace. Sign errors release rather than freeze a motor.
		Apply(X,Predicted,false);
		Current=true;
		Y.SetNumUninitialized(N);
		for (int I=0;I<N;++I) Y[I]=Predicted[I]-B[I];
		Apply(Y,Gradient,true);
		Projected=Gradient;
		if (Coordinate) ProjectFree(Projected);
		else
		{
			Multipliers.Init(0.,N);
			Reduce(BasisView(),Projected,Multipliers.GetData());
		}
		double Worst=0.,FreeError=0.;
		int Release=INDEX_NONE;
		for (int K=Bound.Num()-1;K>=0;--K)
		{
			const int I=Bound[K];
			if (Coordinate)
			{
				const double Violation=Side[I]*Gradient[I];
				if (Side[I]!=2 && Violation>Worst) { Worst=Violation;Release=I; }
				continue;
			}
			const double A=Basis[(Guards+K)*N+I];
			if (FMath::Abs(A)<=UnitRound*N) continue;
			const double L=Multipliers[Guards+K]/A;
			for (int J=0;J<K;++J) Multipliers[Guards+J]-=L*Basis[(Guards+J)*N+I];
			if (Side[I]!=2 && Side[I]*L>Worst) {Worst=Side[I]*L;Release=I;}
		}
		for (int I=0;I<N;++I)
			FreeError=FMath::Max(FreeError,FMath::Abs(X[I]-FMath::Clamp(X[I]-Projected[I],Low[I],High[I])));
		Error=FMath::Max(Worst,FreeError)/Scale;
		if (Release>=0 && Worst>1.e-10*Scale) {Side[Release]=0;continue;}
		if (Error<=1.e-9 || Iterative) break;
		Iterative=true;
	}
	for (int K=0;K<Guards;++K)
		Stats.Leak=FMath::Max(Stats.Leak,FMath::Abs(Dot(Preserve.GetData()+K*N,X.GetData(),N)));
	if (Error>1.e-9) ++Stats.Approximate;
	Stats.Kkt=FMath::Max(Stats.Kkt,Error);
	if (!Current) Apply(X,Predicted,false);
	if (Activity) *Activity=MoveTemp(Side);
	if (Seed && Previous && Error<=1.e-9) *Previous=X;
	for (int I=0;I<N;++I) Stats.RequestResidual=FMath::Max(Stats.RequestResidual,FMath::Abs(Predicted[I]-B[I]));
	return true;
}
}
}
