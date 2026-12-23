#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace Articulated
{
// Spatial columns and wrenches share the world origin. A scalar pivot is
// equivalent to one column of the joint block's reverse LDL factorization.
// Condensing through a rigid connector needs no extra frame transforms.
inline double Pair(const FTwist& A,const FTwist& B)
{
	return (A.Linear|B.Linear)+(A.Angular|B.Angular);
}
struct FResponse
{
	FTwist C[6];
	FTwist Apply(const FTwist& V) const
	{
		FTwist R;
		for (int J=0;J<3;++J)
		{
			R.Add(C[J],V.Linear[J]);
			R.Add(C[3+J],V.Angular[J]);
		}
		return R;
	}
	void Outer(const FTwist& A,const FTwist& B,double Scale)
	{
		for (int J=0;J<3;++J)
		{
			C[J].Add(A,B.Linear[J]*Scale);
			C[3+J].Add(A,B.Angular[J]*Scale);
		}
	}
	void Add(const FResponse& Other)
	{
		for (int J=0;J<6;++J) C[J].Add(Other.C[J],1.);
	}
};
}

// If the unconstrained tree is singular, factor its restriction by
// completing only the constrained directions (E^T E). The term vanishes
// on ker E. It is excluded from both momentum and recovered reactions.
bool FStep::Supported(const FModel& Model,const FState& State,double H,TConstArrayView<FRow> Rows)
{
	if (!Rows.ContainsByPredicate([](const FRow& R){return R.Category==FRow::ECategory::Lock && !R.J.IsEmpty();})) return false;
	const int N=Model.Axes.Num();
	SupportedCholesky.Init(0.,N*N);
	auto Entry=[&](int I,int J)->double&{return SupportedCholesky[I*N+J];};
	for (int I=0;I<N;++I)
	{
		const auto& A=Model.Axes[I];
		for (int J:Model.Links[A.Node].Path)
		{
			if (J>I) break;
			if (Prescribed[I] || Prescribed[J]) continue;
			Entry(I,J)=ArticulatedActive?Articulated::Pair(CompositeColumn[I],Columns[J]):LeftMass[A.Offset+Model.Axes[J].Depth];
		}
		Entry(I,I)+=Prescribed[I]?1.:H*(A.D+CatchGain(I)+H*A.K);
	}
	for (const auto& R:Rows) if (R.Category==FRow::ECategory::Lock)
		for (auto I:R.J) if (!Prescribed[I.Column])
		for (auto J:R.J) if (!Prescribed[J.Column] && I.Column>=J.Column)
			Entry(I.Column,J.Column)+=I.Value*J.Value;
	for (int I=0;I<N;++I)
		for (int J=0;J<=I;++J)
		{
			double V=Entry(I,J);
			for (int K=0;K<J;++K) V-=Entry(I,K)*Entry(J,K);
			if (I==J && (!(V>0.) || !FMath::IsFinite(V))) { SupportedCholesky.Reset();return false; }
			Entry(I,J)=I==J?FMath::Sqrt(V):V/Entry(J,J);
		}
	FactoredStep=H;
	Singular=INDEX_NONE;
	FeedbackReady=false;
	CompileElastic(Model,State,H);
	Constrain(Model,Rows);
	return true;
}

void FStep::ApplySupported(TArray<double>& X) const
{
	const int N=X.Num();
	for (int I:DrivenAxes) X[I]=0.;
	for (int I=0;I<N;++I)
	{
		for (int K=0;K<I;++K) X[I]-=SupportedCholesky[I*N+K]*X[K];
		X[I]/=SupportedCholesky[I*N+I];
	}
	for (int I=N-1;I>=0;--I)
	{
		for (int K=I+1;K<N;++K) X[I]-=SupportedCholesky[K*N+I]*X[K];
		X[I]/=SupportedCholesky[I*N+I];
	}
}
void FStep::SupportedBalance(const FModel& Model,const FState& State,const TArray<double>& End,TArray<double>& Out) const
{
	const int N=End.Num();
	Out.Init(0.,N);
	for (int I=0;I<N;++I)
	{
		if (Prescribed[I]) {Out[I]=End[I]-State.V[I];continue;}
		const auto& A=Model.Axes[I];
		Out[I]+=FactoredStep*(A.D+CatchGain(I)+FactoredStep*A.K)*(End[I]-State.V[I]);
		for (int J:Model.Links[A.Node].Path)
		{
			if (J>I) break;
			if (Prescribed[J]) continue;
			const double C=ArticulatedActive?Articulated::Pair(CompositeColumn[I],Columns[J]):LeftMass[A.Offset+Model.Axes[J].Depth];
			Out[I]+=C*(End[J]-State.V[J]);
			if (I!=J) Out[J]+=C*(End[I]-State.V[I]);
		}
	}
}

bool FStep::FactorArticulated(const FModel& Model,double H)
{
	using namespace Articulated;
	const int N=Columns.Num();
	// The uncondensed CRB column is independent of h. Accumulate only
	// the change in inertia due to descendants, not a dense joint matrix.
	TArray<FResponse> Update;
	Update.SetNum(N);
	Pivot.SetNumUninitialized(N);
	Lift.SetNumUninitialized(N);
	Predecessor.SetNumUninitialized(N);
	for (int I=N-1;I>=0;--I)
	{
		const auto& A=Model.Axes[I];
		const int Parent=Predecessor[I]=A.Depth?Model.Links[A.Node].Path[A.Depth-1]:INDEX_NONE;
		FTwist U=CompositeColumn[I];
		U.Add(Update[I].Apply(Columns[I]),-1.);
		const double D=Pivot[I]=Pair(U,Columns[I])+H*(A.D+CatchGain(I)+H*A.K);
		if (!(D>0.) || !FMath::IsFinite(D)) { Singular=I;return false; }
		Lift[I]={U.Linear/D,U.Angular/D};
		if (Parent>=0)
		{
			Update[Parent].Add(Update[I]);
			Update[Parent].Outer(Lift[I],U,1.);
		}
	}
	return true;
}

void FStep::ArticulatedMobility()
{
	using namespace Articulated;
	TArray<FResponse> Inverse;
	Inverse.SetNum(Pivot.Num());
	const FResponse Parentless;
	for (int I=0;I<Pivot.Num();++I)
	{
		const int P=Predecessor[I];
		const auto& K=P<0?Parentless:Inverse[P];
		const FTwist U=K.Apply(Lift[I]);
		const double Diag=1./Pivot[I]+Pair(Lift[I],U);
		ResponseMass[I]=1./Diag;
		// K_i=(1-S L^T) K_p (1-L S^T)+S S^T/D
		auto& Next=Inverse[I];
		Next=K;
		Next.Outer(U,Columns[I],-1.);
		Next.Outer(Columns[I],U,-1.);
		Next.Outer(Columns[I],Columns[I],Diag);
	}
}

void FStep::ApplyArticulated(TArrayView<double*> Right,TConstArrayView<int32> Subset) const
{
	using namespace Articulated;
	const int Size=Pivot.Num(), Count=Subset.IsEmpty()?Size:Subset.Num();
	// Workspace belongs to this application, never to the shared factor.
	// A subset is a union of complete independent blocks.
	const int Width=Right.Num();
	TArray<FTwist,TInlineAllocator<96>> V;
	V.SetNum(Size*Width);
	for (int K=Count-1;K>=0;--K)
	{
		const int I=Subset.IsEmpty()?K:Subset[K],P=Predecessor[I];
		for (int J=0;J<Width;++J)
		{
			auto& A=V[I*Width+J];
			const double ReducedRhs=Right[J][I]+Pair(Columns[I],A);
			Right[J][I]=ReducedRhs/Pivot[I];
			if (P>=0)
			{
				auto& Parent=V[P*Width+J];
				Parent.Add(A,1.);
				Parent.Add(Lift[I],-ReducedRhs);
			}
		}
	}
	for (int K=0;K<Count;++K)
	{
		const int I=Subset.IsEmpty()?K:Subset[K],P=Predecessor[I];
		for (int J=0;J<Width;++J)
		{
			auto& A=V[I*Width+J];
			A=P>=0?V[P*Width+J]:FTwist{};
			double& X=Right[J][I];
			X-=Pair(Lift[I],A);
			A.Add(Columns[I],X);
		}
	}
}

void FStep::SolvePanel(const FModel& Model,TArrayView<TArray<double>> Right) const
{
	if (!ArticulatedActive || !Sheet.Terms.IsEmpty() || !SupportedCholesky.IsEmpty() || Right.Num()<2)
	{
		for (auto& X:Right) Solve(Model,X);
		return;
	}
	BackSubstitutions+=Right.Num();
	for (int B=0;B<Right.Num();B+=4)
	{
		const int K=FMath::Min(4,Right.Num()-B);
		double* Panel[4];
		for (int J=0;J<K;++J) Panel[J]=Right[B+J].GetData();
		ApplyArticulated(MakeArrayView(Panel,K),{});
		for (int J=0;J<K;++J) for (const auto& E:Elastic)
			E.AddTo(Right[B+J],-E.Read(Right[B+J]));
		for (int J=0;J<K;++J) for (const auto& A:Anchors)
			A.AddTo(Right[B+J],-A.Read(Right[B+J]));
	}
}

// Independent residual A(q,h) delta, including mechanical terms.
// This also detects errors in the factor or its reduced right hand side.
void FStep::AppliedInertia(const FModel& Model,TConstArrayView<double> Delta,TArray<double>& Out) const
{
	using namespace Articulated;
	const int N=Model.Axes.Num();
	Out.SetNumUninitialized(N);
	TArray<FTwist,TInlineAllocator<96>> V;
	V.SetNum(N);
	for (int I=0;I<N;++I)
	{
		const auto& A=Model.Axes[I];
		const int P=Predecessor[I];
		const FTwist Parent=P<0?FTwist{}:V[P];
		V[I]=Parent;
		V[I].Add(Columns[I],Delta[I]);
		Out[I]=Pair(V[I],CompositeColumn[I])+FactoredStep*(A.D+CatchGain(I)+FactoredStep*A.K)*Delta[I];
	}
	for (auto& F:V) F=FTwist{};
	for (int I=N-1;I>=0;--I)
	{
		Out[I]+=Pair(Columns[I],V[I]);
		const int P=Predecessor[I];
		if (P>=0)
		{
			V[P].Add(V[I],1.);
			V[P].Add(CompositeColumn[I],Delta[I]);
		}
	}
}
}
