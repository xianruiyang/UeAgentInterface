#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"

namespace UE::UAI::BoneAuthoring::Dynamics::Projection
{
namespace
{
// This is the maximum size of a dense acceleration, never a limit on
// constraint count. The ordinary projection still tests the complete island.
constexpr int Capacity=72;
struct FBlock
{
	FStep& Step;
	const FState& State;
	const double H;
	const TArray<FRow>& Rows;
	int Index[Capacity],Axis[Capacity];
	double *W[Capacity],*A[Capacity];
	double Miss[Capacity],Base[Capacity],Trial[Capacity],Residual[Capacity],DofScale[Capacity];
	bool Released[Capacity]{};
	int N=0;
	bool Pressure=false;
	FBlock(FStep& S,const FState& Q,double Dt,const TArray<FRow>& R):Step(S),State(Q),H(Dt),Rows(R){}
	static bool Cone(const FRow& R)
	{
		return R.Category==FRow::ECategory::Contact && R.MuStatic>0.;
	}
	bool Choose(TConstArrayView<int32> Set,bool Compact=false)
	{
		bool Needed=false;
		for (int I:Set)
		{
			const auto& R=Rows[I];
			if (R.Effective<=0. || R.Impact>0. || (!R.Bilateral && R.Impulse<=0.)) continue;
			// A normal is sufficient for the Newton predictor when the reaction
			// turns very little over one increment. Bound the operator norm
			// of h * lambda * D W D by its trace. Keep the full local
			// ellipsoid solve before every verification, in either case.
			Pressure|=R.Compliant();
			bool Vector=false;
			if (R.Region && !Compact)
			{
				double Trace=0.;
				for (int J=0;J<R.Region->Count;++J)
				{
					const int K=R.Region->Column[J];
					if (!Step.ValidColumns[K]) return false;
					const double D=FMath::Max(R.Region->Positive[J],R.Region->Negative[J]);
					Trace+=D*D*Step.LocalColumns[K][K];
				}
				Vector=R.Impulse*H*Trace>.05;
			}
			const int Count=Vector?R.Region->Count:Cone(R)?3:1;
			if (N+Count>Capacity)
			{
				if (!Compact) { N=0; return Choose(Set,true); }
				++Step.BlockOverflow;
				return false;
			}
			if (Vector)
			{
				for (int J=0;J<Count;++J)
				{
					const int Col=R.Region->Column[J];
					if (!Step.ValidColumns[Col] || R.J.Num()!=Count || R.J[J].Column!=Col) return false;
					Index[N]=I;
					Axis[N++]=Col;
				}
				Needed=true;
				continue;
			}
			Needed|=Count>1 || R.Region!=nullptr || R.Compliant();
			for (int J=0;J<Count;++J)
			{
				if (Rows[I+J].Effective<0.) return false;
				Index[N]=I+J;
				Axis[N++]=INDEX_NONE;
			}
		}
		if (!Needed || N<2) return false;
		Step.PeakBlock=FMath::Max(Step.PeakBlock,N);
		++Step.BlockCalls;
		if (Pressure) ++Step.PressureBlocks;
		return true;
	}
	const TArray<double>& Response(int I) const
	{
		return Axis[I]>=0 ? Step.LocalColumns[Axis[I]] : Rows[Index[I]].Response;
	}
	void Form()
	{
		Step.BlockWork.SetNumUninitialized(N*(2*N+1),EAllowShrinking::No);
		int K=0;
		const double* Columns[Capacity];
		for (int I=0;I<N;++I)
		{
			W[I]=Step.BlockWork.GetData()+I*N;
			A[I]=Step.BlockWork.GetData()+N*N+I*(N+1);
			const auto& R=Rows[Index[I]];
			if (Axis[I]>=0)
			{
				K=I && Index[I-1]==Index[I]?K+1:0;
				Miss[I]=(R.Region->Center[K]-State.Q[Axis[I]])/H-Step.Predicted[Axis[I]];
				Base[I]=R.Impulse*R.J[K].Value;
			}
			else
			{
				Miss[I]=(R.Compliant()?R.BoundarySpeed:R.Target)-R.Dot(Step.Predicted);
				Base[I]=R.Impulse;
			}
			// The selected axes and inverse columns stay fixed while
			// forming this block. Gather a pointer once per column.
			Columns[I]=Response(I).GetData();
			if (Axis[I]>=0)
			{
				for (int J=0;J<=I;++J) W[I][J]=W[J][I]=Columns[J][Axis[I]];
			}
			else for (int J=0;J<=I;++J)
				W[I][J]=W[J][I]=Axis[J]>=0?Columns[I][Axis[J]]:Step.Mobility(R,Rows[Index[J]]);
			DofScale[I]=1./FMath::Sqrt(FMath::Max(W[I][I],1.e-24));
		}
	}
	// A region impulse p is a vector on the independent joint axes.
	// At the end point x=q+h*v-c, p=-lambda D^2 x and |D x|=1,
	// so lambda=|D^-1 p|. Eliminate lambda. The derivative of
	// x/h + D^-2 p/(h lambda) adds a positive semidefinite curvature
	// term to W. A frozen tangent would miss the rotation of the reaction.
	static double Scale(const FJointEllipsoid& E,const double* P,double* U)
	{
		double Sq=0.;
		for (int K=0;K<E.Count;++K)
		{
			const double Radius2=1./FMath::Square(E.Inverse(K,-P[K]));
			U[K]=Radius2*P[K];
			Sq+=U[K]*P[K];
		}
		const double Length=FMath::Sqrt(Sq);
		if (Length>0.) for (int K=0;K<E.Count;++K) U[K]/=Length;
		return Length;
	}
	void Clear(int I)
	{
		for (int J=0;J<N;++J) A[I][J]=I==J?1.:0.;
		A[I][N]=-Base[I];
	}
	// F_t = p_t - ProjectDisk(p_t + (b_t - J_t v)/w, mu p_n).
	// Differentiate both the disk direction and the load-dependent radius.
	double Evaluate(const double* P,const double* Error,bool Differentiate)
	{
		if (Differentiate)
			for (int I=0;I<N;++I)
			{
				FMemory::Memcpy(A[I],W[I],N*sizeof(double));
				A[I][N]=Error[I];
			}
		double Merit=0.;
		for (int I=0;I<N;++I)
		{
			const auto& R=Rows[Index[I]];
			if (Axis[I]>=0)
			{
				const auto& E=*R.Region;
				double U[3];
				const double Lambda=Scale(E,P+I,U);
				if (Lambda>0.)
				{
					for (int K=0;K<E.Count;++K)
					{
						const double D=Error[I+K]-U[K]/H;
						Merit=FMath::Max(Merit,FMath::Abs(D));
						if (Differentiate)
						{
							if (Released[I]) { Clear(I+K); continue; }
							const double Inverse=E.Inverse(K,-P[I+K]);
							A[I+K][N]=D;
							for (int J=0;J<E.Count;++J)
								A[I+K][I+J]+=((K==J?1./(Inverse*Inverse):0.)-U[K]*U[J])/(H*Lambda);
						}
					}
				}
				else
				{
					double Norm=0.,Size=0.;
					for (int K=0;K<E.Count;++K)
					{
						if (Differentiate) Clear(I+K);
						const double D=Error[I+K]*H;
						Norm+=FMath::Square(D*E.Inverse(K,-D));
						Size+=D*D;
					}
					if (Norm>1.) Merit=FMath::Max(Merit,FMath::Sqrt(Size)*(1.-1./FMath::Sqrt(Norm))/H);
				}
				I+=E.Count-1;
				continue;
			}
			double D;
			bool Off=Released[I];
			if (R.Compliant())
			{
				// Linearize the actual pressure law on the contact patch,
				// including its area change and damping. On bottoming,
				// switch to the unilateral stroke row. The diagonal is the
				// exact scalar response of this pressure cell. Freeze only
				// the row scaling used by the local Newton search.
				const double V=-Error[I],Mobility=W[I][I];
				const auto Work=R.Pad.Evaluate(V,H);
				const double Scale=Mobility/(1.+Mobility*Work.Stiffness);
				const double Elastic=(Work.Impulse-P[I])*Scale;
				const double Stop=R.Pad.StopRate(H)-V;
				D=FMath::Max(Elastic,Stop);
				Off|=Work.Impulse==0. && Stop<=Elastic;
				if (Differentiate)
				{
					if (Elastic>=Stop)
					{
						for (int J=0;J<N;++J) A[I][J]*=Scale*Work.Stiffness;
						A[I][I]+=Scale;
					}
					A[I][N]=D;
				}
			}
			else
			{
				D=R.Bilateral?Error[I]:FMath::Max(-P[I]*W[I][I],Error[I]);
				Off|=Error[I]<-P[I]*W[I][I];
			}
			Merit=FMath::Max(Merit,FMath::Abs(D));
			if (Differentiate && !R.Bilateral && Off)
			{
				Clear(I);
				if (Cone(R)) { Clear(I+1); Clear(I+2); I+=2; }
				continue;
			}
			if (!Cone(R)) continue;
			const int X=I+1,Y=I+2;
			if (P[I]<=0.) { I+=2; continue; }
			const double S=FMath::Max3(W[X][X],W[Y][Y],1.e-24);
			const double Qx=P[X]+Error[X]/S,Qy=P[Y]+Error[Y]/S;
			const double Size=FMath::Sqrt(Qx*Qx+Qy*Qy);
			const bool Sliding=Size>R.MuStatic*P[I] || (R.Kinetic && Size>R.Mu*P[I]);
			if (Sliding && Size>1.e-30)
			{
				const double Dx=Qx/Size,Dy=Qy/Size;
				const double Radius=R.Mu*P[I];
				const double Rx=S*(Radius*Dx-P[X]),Ry=S*(Radius*Dy-P[Y]);
				Merit=FMath::Max3(Merit,FMath::Abs(Rx),FMath::Abs(Ry));
				if (Differentiate)
				{
					for (int J=0;J<N;++J)
					{
						const double Xj=(J==X?S:0.),Yj=(J==Y?S:0.);
						const double Tx=Xj-W[X][J],Ty=Yj-W[Y][J],Along=Tx*Dx+Ty*Dy;
						const double Dr=J==I?R.Mu*S:0.;
						A[X][J]=Xj-Dr*Dx-(Radius/Size)*(Tx-Along*Dx);
						A[Y][J]=Yj-Dr*Dy-(Radius/Size)*(Ty-Along*Dy);
					}
					A[X][N]=Rx;
					A[Y][N]=Ry;
				}
			}
			else Merit=FMath::Max3(Merit,FMath::Abs(Error[X]),FMath::Abs(Error[Y]));
			I+=2;
		}
		return Merit;
	}
	bool Solve()
	{
		for (int I=0;I<N;++I)
		{
			double Largest=0.;
			for (int J=0;J<N;++J)
			{
				A[I][J]*=DofScale[J];
				Largest=FMath::Max(Largest,FMath::Abs(A[I][J]));
			}
			if (!(Largest>1.e-24)) return false;
			for (int J=0;J<=N;++J) A[I][J]/=Largest;
			// Regularize this search direction only. No softness is added
			// to the original rows or to the subsequent convergence check.
			const auto Kind=Rows[Index[I]].Category;
			A[I][I]+=(Kind==FRow::ECategory::Contact || Kind==FRow::ECategory::Friction)?1./8192.:1.e-5;
		}
		for (int K=0;K<N;++K)
		{
			int Pivot=K;
			for (int I=K+1;I<N;++I) if (FMath::Abs(A[I][K])>FMath::Abs(A[Pivot][K])) Pivot=I;
			if (FMath::Abs(A[Pivot][K])<1.e-13) return false;
			if (Pivot!=K) Swap(A[K],A[Pivot]);
			const double* RESTRICT Source=A[K];
			const double Inv=1./Source[K];
			for (int I=K+1;I<N;++I)
			{
				double* RESTRICT Target=A[I];
				const double C=Target[K]*Inv;
				if (C==0.) continue;
				const auto Factor=VectorSetDouble1(C);
				int J=K+1;
				for (;J+3<=N;J+=4)
					VectorStore(VectorSubtract(VectorLoad(Target+J),VectorMultiply(Factor,VectorLoad(Source+J))),Target+J);
				for (;J<=N;++J) Target[J]-=C*Source[J];
			}
		}
		for (int I=N-1;I>=0;--I)
		{
			for (int J=I+1;J<N;++J) A[I][N]-=A[I][J]*A[J][N];
			A[I][N]/=A[I][I];
			if (!FMath::IsFinite(A[I][N])) return false;
		}
		for (int I=0;I<N;++I) A[I][N]*=DofScale[I];
		return true;
	}
	// If a unilateral impulse changes sign, solve for the other reactions
	// with that entire block released. Clamping just this row leaves its
	// old load in every other equation and stalls on rolling supports.
	bool Drop()
	{
		bool Changed=false;
		for (int I=0;I<N;++I)
		{
			const auto& R=Rows[Index[I]];
			if (Axis[I]>=0)
			{
				const auto& E=*R.Region;
				double Dot=0.;
				for (int K=0;K<E.Count;++K)
					Dot+=Base[I+K]*(Base[I+K]+A[I+K][N])/FMath::Square(E.Inverse(K,-Base[I+K]));
				if (!Released[I] && Dot<=0.) { Released[I]=true; Changed=true; }
				I+=E.Count-1;
				continue;
			}
			if (!R.Bilateral && !Released[I] && Base[I]+A[I][N]<0.) { Released[I]=true; Changed=true; }
			if (Cone(R)) I+=2;
		}
		return Changed;
	}
	void Candidate(double Fraction)
	{
		for (int I=0;I<N;++I)
		{
			const auto& R=Rows[Index[I]];
			auto Proposed=[&](int K){return Base[K]+(Released[I]?-Base[K]:A[K][N])*Fraction;};
			if (Axis[I]>=0)
			{
				for (int K=0;K<R.Region->Count;++K) Trial[I+K]=Proposed(I+K);
				I+=R.Region->Count-1;
				continue;
			}
			const double P=Proposed(I);
			Trial[I]=R.Bilateral?P:FMath::Max(0.,P);
			if (!Cone(R)) continue;
			const int X=I+1,Y=I+2;
			const double U=Proposed(X),T=Proposed(Y);
			const double Size=U*U+T*T;
			const double L=Trial[I]*(R.Kinetic?R.Mu:R.MuStatic);
			const double Multiplier=Size>L*L ? Trial[I]*R.Mu/FMath::Sqrt(Size) : 1.;
			Trial[X]=Multiplier*U;
			Trial[Y]=Multiplier*T;
			I+=2;
		}
		for (int I=0;I<N;++I)
		{
			double D=Miss[I];
			for (int J=0;J<N;++J) D-=W[I][J]*(Trial[J]-Base[J]);
			Residual[I]=D;
		}
	}
	bool ResolvesMotion() const
	{
		// Compare the squared kinetic response of the complete correction
		// with the sum of those from its separate rows. Nearly cancelling
		// self-stresses can reduce a residual in floating point while adding
		// an arbitrary internal pressure. Decline only the acceleration,
		// never constrain the physical impulse of the ordinary solver.
		double Full=0.,Independent=0.;
		bool Pressurizing=false;
		for (int I=0;I<N;++I)
		{
			const double Delta=Trial[I]-Base[I];
			Pressurizing|=Delta>0. && Rows[Index[I]].Category==FRow::ECategory::Contact;
			Full+=Delta*(Miss[I]-Residual[I]);
			Independent+=W[I][I]*Delta*Delta;
		}
		return Full>(Pressurizing?1./2048.:1.e-6)*Independent;
	}
	void Apply(TArray<FRow>& Output)
	{
		auto& V=Step.Predicted;
		for (int I=0;I<N;++I)
		{
			const double Change=Trial[I]-Base[I];
			if (Change==0.) continue;
			const auto& Y=Response(I);
			for (int J=0;J<V.Num();++J) V[J]+=Change*Y[J];
		}
		for (int I=0;I<N;++I)
		{
			auto& R=Output[Index[I]];
			if (Axis[I]<0) { Step.Reaction(FStep::ViaJointBlock,Index[I],R,Trial[I]); R.Impulse=Trial[I]; continue; }
			const auto& E=*R.Region;
			double U[3];
			R.Impulse=Scale(E,Trial+I,U);
			if (R.Impulse>0.)
			{
				double Constant=-1.;
				for (int K=0;K<E.Count;++K)
				{
					const double D=Trial[I+K]/R.Impulse;
					R.J[K].Value=D;
					Constant-=D*(State.Q[Axis[I+K]]-E.Center[K]);
					const auto& Y=Response(I+K);
					if (K==0) for (int J=0;J<V.Num();++J) R.Response[J]=D*Y[J];
					else for (int J=0;J<V.Num();++J) R.Response[J]+=D*Y[J];
				}
				R.Effective=R.Dot(R.Response);
				R.Target=Constant/H;
			}
			I+=E.Count-1;
		}
	}
};
}

bool Coupled(FStep& Step,const FState& State,double H,TArray<FRow>& Rows,TConstArrayView<int32> Set)
{
	FBlock B(Step,State,H,Rows);
	if (!B.Choose(Set)) return false;
	B.Form();
	for (int Pass=0;Pass<3;++Pass)
	{
		const double Error=B.Evaluate(B.Base,B.Miss,true);
		if (Error<1.e-13 || !B.Solve()) return false;
		if (Pass<2 && B.Drop()) { ++Step.BlockDrops; continue; }
		for (double Alpha:{1.,.5,.25,.125})
		{
			B.Candidate(Alpha);
			if (!(B.Evaluate(B.Trial,B.Residual,false)<.95*Error)) continue;
			if (!B.ResolvesMotion()) { ++Step.NullTrials; continue; }
			B.Apply(Rows);
			if (B.Pressure) ++Step.PressureAccepted;
			return true;
		}
		break;
	}
	return false;
}
}
