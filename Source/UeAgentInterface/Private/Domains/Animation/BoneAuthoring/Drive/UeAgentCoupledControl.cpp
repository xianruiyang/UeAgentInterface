#include "Domains/Animation/BoneAuthoring/Drive/UeAgentJointEffort.h"
#include "Domains/Animation/BoneAuthoring/Drive/UeAgentResponseMetric.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace Control
{
// The error logarithm and the physical angular velocity have different
// differentials. The conjugate torque always uses the latter.
using FChannel=FCoupledControl::FChannel;
static double LogCoefficient(const FDrive::FSignal& T)
{
	if (!T.Log) return 0.;
	const double A=T.Error.SizeSquared(),R=.5*FMath::Sqrt(A);
	return A<1.e-8?1./12.+A/720.:(1.-R/FMath::Tan(R))/A;
}
static FVector ErrorSpeed(const FChannel& Channel,FVector W,bool Transpose=false)
{
	const auto& T=*Channel.Signal;
	if (!T.Log) return W;
	const auto E=T.Error;
	return W+(Transpose?-.5:.5)*(E^W)+Channel.Coefficient*(E^(E^W));
}
static FVector Read(const FChannel& Channel,TConstArrayView<double> Values)
{
	FVector X(0.);
	for (int I=Channel.Signal->First;I<Channel.Signal->Last;++I)
	{
		const auto& Column=Channel.Owner->Observations[I];
		X+=Column.J*Values[Column.Axis];
	}
	return X;
}
static void Add(const FChannel& Channel,FVector Force,TArray<double>& Out)
{
	for (int I=Channel.Signal->First;I<Channel.Signal->Last;++I)
	{
		const auto& Column=Channel.Owner->Observations[I];
		Out[Column.Axis]+=Force|Column.J;
	}
}

}

// H C and C^T H use the original, already constrained mass factor.
// Compact systems may materialise these columns once, never an inverse
// of the full pose or an all-time Jacobian.
void FCoupledControl::Response(TConstArrayView<double> Motors,TArray<double>& Velocity,const FLinearization* System)
{
	Velocity.Init(0.,State->V.Num());
	const double* const U=Motors.GetData();
	double* const V=Velocity.GetData();
	if (System && !Inverse.Num())
	{
		// The response and its adjoint use the same compact transmission.
		// Do not form an array of all motors for every Krylov product.
		const auto* const Map=System->Gears.GetData();
		for (int K=0;K<System->Gears.Num();++K)
		{
			const auto& G=Map[K];
			if (U[G.Motor]!=0.) V[G.Axis]+=U[G.Motor]*G.Rating*G.Ratio;
		}
	}
	else for (int M=0;M<All.Num();++M)
	{
		const int I=System?System->Mapping[M]:M;
		if (I<0 || U[I]==0.) continue;
		if (Inverse.Num())
			for (int J=0;J<Velocity.Num();++J) Velocity[J]+=Inverse[M][J]*U[I];
		else
		{
			const auto& A=All[M];
			for (const auto& Gear:A.Owner->Motors[A.Index].Gears)
				Velocity[Gear.Coordinate]+=U[I]*A.Rating*Gear.Ratio;
		}
	}
	if (!Inverse.Num()) {Step->Solve(*Model,Velocity);++ResponseCalls;}
}
void FCoupledControl::Transpose(const FLinearization& System,TConstArrayView<double> Velocities,TArray<double>& Motors)
{
	Motors.Init(0.,System.Size);
	if (Inverse.Num())
	{
		for (int M=0;M<All.Num();++M) if (System.Mapping[M]>=0)
		{
			double X=0.;
			for (int J=0;J<Velocities.Num();++J) X+=Inverse[M][J]*Velocities[J];
			Motors[System.Mapping[M]]=X;
		}
		return;
	}
	Work.Reset();Work.Append(Velocities.GetData(),Velocities.Num());
	Step->Solve(*Model,Work);++ResponseCalls;
	const auto* const Map=System.Gears.GetData();
	const double* const V=Work.GetData();
	double* const Out=Motors.GetData();
	for (int K=0;K<System.Gears.Num();++K)
	{
		const auto& G=Map[K];
		Out[G.Motor]+=V[G.Axis]*G.Ratio*G.Rating;
	}
}

void FCoupledControl::Accumulate(FDrive& D,int Offset)
{
	// Terms from authored effort channels go through exactly the same
	// authorized transmissions. There is no reaction on an observed prop.
	for (const auto& Port:D.Ports)
		for (int J=0;J<Port.Request.Num();++J) if (Port.Request[J]!=0.)
			for (const auto& P:Port.Projection[J])
				Input[Offset+P.Motor]+=Port.Request[J]*P.Factor;
	for (const auto& Dv:D.Fractions)
	{
		const int M=Offset+Dv.Motor;
		Input[M]+=Dv.Intent*(Dv.Intent>=0.?All[M].High:-All[M].Low);
	}
	for (const auto& T:D.Signals)
	{
		++Measurements;
		const int Start=Returns.Num();
		if (T.Auto.Enabled && !T.EffortOnly && Calibration.Evaluate(*this,D,T,Start,Offset))
		{
			if (Returns.Num()>Start) Channels.Add({Start,Returns.Num(),&D,&T,Control::LogCoefficient(T)}); else ++ZeroAuthority;
			continue;
		}
		// Spatial channels with a shared gain have one response. Local
		// profiles retain their own units. Gather distinct automatic laws
		// independently of observation order without consuming explicit rows.
		TArray<int,TInlineAllocator<4>> Laws;
		if (T.ProfileResponse)
		{
			const auto& Port=D.Ports[T.Port];
			for (int C=T.First;C<T.Last;++C)
			{
				const auto& Col=D.Observations[C];
				if (!Col.Authorized || Port.Projection[Col.Axis].IsEmpty()) continue;
				const int Id=Port.GainSource[Col.Axis];
				const auto& Rule=D.Motors[Id].Profile.Automatic;
				if (!Rule.Enabled) continue;
				auto* Found=Laws.FindByPredicate([&](int Other){return D.Motors[Other].Profile.Automatic==Rule;});
				if (Found) *Found=FMath::Min(*Found,Id);
				else Laws.Add(Id);
			}
			Laws.Sort();
			for (const int Id:Laws)
				if (!Calibration.Evaluate(*this,D,T,Start,Offset,Id)) ++D.Unscaled;
		}
		double Floor=0.;
		struct FSized {int Destination; FVector Map=FVector::ZeroVector,K=FVector::ZeroVector,Damping=FVector::ZeroVector;};
		TArray<FSized,TInlineAllocator<12>> Sized;
		for (int C=T.First;C<T.Last;++C)
		{
			const auto& Col=D.Observations[C];
			const int J=Col.Axis;
			const auto& Access=D.Ports[T.Secondary?D.HoldPort[J]:T.Port];
			if (!Col.Authorized || Access.Projection[J].IsEmpty()) continue;
			const auto& G=D.Motors[Access.GainSource[J]].Profile;
			const bool Specified=T.Secondary || T.Common;
			if (T.ProfileResponse && G.Automatic.Enabled) continue;
			const bool Auto=G.Sized && !Specified && !T.EffortOnly;
			const double Inv=Auto?1./Step->ResponseMass[J]:1.;
			const double K=T.RateOnly?0.:(Specified?T.Stiffness:G.K);
			const double Z=Specified?T.Damping:G.D;
			const FVector P=Col.J*(T.Weight*(T.Secondary?1.:D.Modulation[J]));
			if (Auto)
			{
				const double Metric=!T.Angular && !G.Linear ? FMath::Square(G.ResponseRadius) :
					(T.Angular && G.Linear ? 0. : 1.);
				Floor=FMath::Max(Floor,Metric*Inv);
			}
			for (const auto& Projection:Access.Projection[J])
			{
				const int M=Offset+Projection.Motor;
				if (!(All[M].Low<All[M].High)) continue;
				int L=Start;
				while (L<Returns.Num() && Returns[L].Motor!=M) ++L;
				if (L==Returns.Num()) Returns.Add({M,FVector(0.),FVector(0.)});
				auto& To=Returns[L];
				if (T.EffortOnly) { To.Stiffness+=Projection.Factor*Col.J; continue; }
				if (Auto)
				{
					auto* F=Sized.FindByPredicate([L](const auto& A){return A.Destination==L;});
					if (!F) {F=&Sized.AddDefaulted_GetRef();F->Destination=L;}
					F->Map+=Projection.Factor*Col.J;
					F->K+=(Projection.Factor*K*Inv)*P;
					F->Damping+=(Projection.Factor*Z*Inv)*P;
				}
				else
				{
					To.Stiffness+=(Projection.Factor*K)*P;
					To.Damping+=(Projection.Factor*Z)*P;
					if (T.Secondary && T.Supply!=0.) Reserve[M]+=Projection.Factor*P.X*T.Supply;
				}
			}
		}
		if (!Sized.IsEmpty())
		{
			Control::FMobility Metric;
			// In each direction build the actual, realizable transmission
			// column first. Bystander coordinates of a gear are not erased.
			for (int I=0;I<3;++I)
			{
				bool Nonzero=false;
				Work.Init(0.,All.Num());
				for (const auto& F:Sized)
				{
					Work[Returns[F.Destination].Motor]=F.Map[I];
					Nonzero|=F.Map[I]!=0.;
				}
				if (!Nonzero) continue;
				Response(Work,Delta);
				for (const auto& F:Sized)
				{
					const auto& A=All[Returns[F.Destination].Motor];
					double Rate=0.;
					for (const auto& Gear:A.Owner->Motors[A.Index].Gears) Rate+=Gear.Ratio*Delta[Gear.Coordinate];
					for (int K=0;K<3;++K) Metric.Matrix[K][I]+=Rate*A.Rating*F.Map[K];
				}
			}
			for (int I=1;I<3;++I) for (int J=0;J<I;++J)
				Metric.Matrix[I][J]=Metric.Matrix[J][I]=.5*(Metric.Matrix[I][J]+Metric.Matrix[J][I]);
			Metric.Invert(Floor);
			for (const auto& F:Sized)
			{
				auto& To=Returns[F.Destination];
				To.Stiffness+=Metric.Apply(F.K);
				To.Damping+=Metric.Apply(F.Damping);
			}
		}
		int Next=Start;
		for (int K=Start;K<Returns.Num();++K)
		{
			const auto& R=Returns[K];
			if (!R.Stiffness.IsZero() || !R.Damping.IsZero() || (T.Secondary && T.Supply!=0.))
				Returns[Next++]=R;
		}
		Returns.SetNum(Next,EAllowShrinking::No);
		if (Start!=Next) Channels.Add({Start,Next,&D,&T,Control::LogCoefficient(T)}); else ++ZeroAuthority;
	}
}

bool FCoupledControl::Prepare(const FModel& InModel,const FState& InState,const FStep& Frame,double Dt,
	TConstArrayView<FRow> Rows,TConstArrayView<FDrive*> Drives)
{
	if (Model!=&InModel || Step!=&Frame) GuardFactor=-1;
	Model=&InModel;Step=&Frame;State=&InState;H=Dt; Local.Reset();
	All.Reset();Returns.Reset();Channels.Reset();
	Ordinary.Reset(); SurfaceResponse.Reset(); SurfaceDrive.Reset();
	for (auto* D:Drives) D->BeforeSurface.Init(0.,D->Motors.Num());
	InspectProtection=false;
	Primary.Clear();SecondaryMotion.Clear();
	for (auto* Drive:Drives)
		for (int I=0;I<Drive->Motors.Num();++I)
		{
			const auto& P=Drive->Motors[I].Profile;
			const double Rating=FMath::Max(P.Positive,P.Negative);
			const double S=Rating>0.?Drive->Usage[I]/Rating:0.;
			Drive->Low[I]=-P.Negative*Drive->Usage[I];
			Drive->High[I]=P.Positive*Drive->Usage[I];
			All.Add({Drive,I,Rating,-P.Negative*S,P.Positive*S});
		}
	Free=Frame.Net;
	Frame.PrescribedVelocity(InModel,InState,Rows,Free);
	const int M=All.Num();
	Input.Init(0.,M);
	Reserve.Init(0.,M);
	Inverse.SetNum(M<=32?M:0);
	for (int I=0;I<Inverse.Num();++I)
	{
		auto& V=Inverse[I];V.Init(0.,Free.Num());
		const auto& A=All[I];
		for (const auto& Gear:A.Owner->Motors[A.Index].Gears) V[Gear.Coordinate]+=A.Rating*Gear.Ratio;
	}
	Step->SolvePanel(InModel,Inverse);
	ResponseCalls+=Inverse.Num();
	bool Dynamic=false;
	for (auto* D:Drives)
	{
		D->Trial.Reset();
		for (auto& T:D->Signals)
		{
			T.ProfileResponse=false;
			if (!T.Secondary && !T.Common && !T.EffortOnly)
			{
				const auto& Port=D->Ports[T.Port];
				for (int I=T.First;I<T.Last;++I)
				{
					const auto& C=D->Observations[I];
					if (!C.Authorized || Port.Projection[C.Axis].IsEmpty()) continue;
					const auto& A=D->Motors[Port.GainSource[C.Axis]].Profile.Automatic;
					if (A.Enabled) { T.ProfileResponse=true; break; }
				}
			}
			Dynamic|=(T.Auto.Enabled || T.ProfileResponse) && !T.EffortOnly;
		}
	}
	if (Dynamic) Calibration.Reset(InModel,InState,Frame,Rows);
	int Offset=0;
	for (auto* D:Drives)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		Accumulate(*D,Offset);
		Offset+=D->Motors.Num();
	}
	return true;
}

void FCoupledControl::LinearProduct(const FLinearization& System,TConstArrayView<double> X,TArray<double>& Y,bool Adjoint,TArray<double>& Spatial,TArray<double>& Tmp)
{
	const int N=System.Size;
	Y.Reset();Y.Append(X.GetData(),N);
	if (Adjoint) Spatial.Init(0.,State->V.Num());
	else Response(X,Spatial,&System);
	const auto* const Stencil=System.Rows.GetData();
	const auto* const Mapping=System.Mapping.GetData();
	const double* const Source=X.GetData();
	double* const Target=Y.GetData();
	double* const Axes=Spatial.GetData();
	for (int RhsIndex=0;RhsIndex<System.Rows.Num();++RhsIndex)
	{
		const auto& Rhs=Stencil[RhsIndex];
		if (!Rhs.Coupled)
		{
			if (Adjoint)
			{
				const double W=Source[Rhs.Motor];
				Axes[Rhs.Axis]+=(W*Rhs.D+H*(W*Rhs.K))*Rhs.J;
			}
			else
			{
				const double V=Rhs.J*Axes[Rhs.Axis];
				Target[Rhs.Motor]+=H*(Rhs.K*(H*V)+Rhs.D*V);
			}
			continue;
		}
		const auto& Channel=*Rhs.Coupled;
		if (Adjoint)
		{
			FVector K(0.),D(0.);
			for (int I=Channel.First;I<Channel.Last;++I)
			{
				const auto& Row=Returns.GetData()[I];
				const double Weight=Source[Mapping[Row.Motor]];
				K+=Weight*Row.Stiffness;
				D+=Weight*Row.Damping;
			}
			Control::Add(Channel,D+H*Control::ErrorSpeed(Channel,K,true),Spatial);
		}
		else
		{
			const FVector V=Control::Read(Channel,Spatial);
			const FVector E=H*Control::ErrorSpeed(Channel,V);
			for (int I=Channel.First;I<Channel.Last;++I)
			{
				const auto& Row=Returns.GetData()[I];
				Target[Mapping[Row.Motor]]+=H*((Row.Stiffness|E)+(Row.Damping|V));
			}
		}
	}
	if (Adjoint)
	{
		Transpose(System,Spatial,Tmp);
		for (int I=0;I<N;++I) Target[I]+=H*Tmp.GetData()[I];
	}
}

// G maps a physical velocity perturbation into the (negative) RHS
// change of a request. Prop observations stay observations, never gears.
void FCoupledControl::FeedbackProduct(const FLinearization& System,TConstArrayView<double> X,TArray<double>& Y,bool Adjoint)
{
	Y.Init(0.,Adjoint?State->V.Num():System.Size);
	for (const auto& Stencil:System.Rows)
	{
		if (!Stencil.Coupled)
		{
			const double G=-(Stencil.D+H*Stencil.K)*Stencil.J;
			if (Adjoint) Y[Stencil.Axis]+=G*X[Stencil.Motor];
			else Y[Stencil.Motor]+=G*X[Stencil.Axis];
			continue;
		}
		const auto& C=*Stencil.Coupled;
		if (Adjoint)
		{
			FVector K(0.),D(0.);
			for (int I=C.First;I<C.Last;++I)
			{
				const auto& Row=Returns[I];
				const double W=X[System.Mapping[Row.Motor]];
				K+=W*Row.Stiffness;D+=W*Row.Damping;
			}
			Control::Add(C,-D-H*Control::ErrorSpeed(C,K,true),Y);
		}
		else
		{
			const auto V=Control::Read(C,X);
			const auto E=H*Control::ErrorSpeed(C,V);
			for (int I=C.First;I<C.Last;++I)
			{
				const auto& Row=Returns[I];
				Y[System.Mapping[Row.Motor]]-=(Row.Stiffness|E)+(Row.Damping|V);
			}
		}
	}
}

bool FCoupledControl::Differential(TConstArrayView<double> X,TArray<double>& Change,bool Adjoint,
	TConstArrayView<double> PrimaryInput,TConstArrayView<double> HoldingInput,TArray<double>* PrimaryAdjoint)
{
	const int M=All.Num(),N=State->V.Num();
	if (PrimaryAdjoint) PrimaryAdjoint->Init(0.,M);
	TArray<double> P,S,B,V,T,Y,Buffer,Scratch;
	auto Layer=[&](FLinearization& L,TConstArrayView<double> Values,TArray<double>& Result,bool Moving)
	{
		Result.Init(0.,Adjoint?N:M);
		if (!L.Size || L.Guards.Num()/L.Size>=L.Size) return true;
		// A saturated primary output has a fixed effort and no feedback
		// equation. Remove its row in the forward and the transpose action.
		TArray<double> Masked;
		auto Apply=[&](TConstArrayView<double> U,TArray<double>& W,bool Reverse)
		{
			if (!Moving && Reverse)
			{
				Masked.Reset();Masked.Append(U.GetData(),U.Num());
				for (int I=0;I<L.Size;++I) if (L.Side[I]) Masked[I]=0.;
				U=Masked;
			}
			LinearProduct(L,U,W,Reverse,Buffer,Scratch);
			if (!Moving && !Reverse) for (int I=0;I<L.Size;++I) if (L.Side[I]) W[I]=0.;
		};
		if (!L.Tangent.Ready) L.Tangent.Prepare(Apply,L.Guards,L.Side,Stats);
		B.Reset();
		if (Adjoint)
		{
			T.Init(0.,L.Size);
			for (int I=0;I<M;++I) if (L.Mapping[I]>=0) T[L.Mapping[I]]=Values[I];
		}
		else
		{
			FeedbackProduct(L,Values,T,false);
			const auto Force=Moving?HoldingInput:PrimaryInput;
			if (!Force.IsEmpty())
			{
				if (Force.Num()!=M) return false;
				for (int I=0;I<M;++I) if (L.Mapping[I]>=0) T[L.Mapping[I]]+=Force[I];
			}
			if (Moving)
			{
				B.Init(0.,L.Size);
				for (int I=0;I<M;++I) if (L.Mapping[I]>=0) B[L.Mapping[I]]=-P[I];
			}
		}
		if (!L.Tangent.Product(Apply,T,B,Y,Adjoint)) return false;
		if (Adjoint)
		{
			FeedbackProduct(L,Y,Result,true);
			if (!Moving && PrimaryAdjoint) for (int I=0;I<M;++I)
				if (L.Mapping[I]>=0) (*PrimaryAdjoint)[I]=Y[L.Mapping[I]];
			if (Moving) for (int I=0;I<M;++I) if (L.Mapping[I]>=0) P[I]-=B[L.Mapping[I]];
		}
		else for (int I=0;I<M;++I) if (L.Mapping[I]>=0) Result[I]=Y[L.Mapping[I]];
		return true;
	};
	if (!Adjoint)
	{
		if (!Layer(Primary,X,P,false)) return false;
		if (SecondaryMotion.Size)
		{
			Response(P,V);
			for (int I=0;I<N;++I) V[I]=X[I]+H*V[I];
			if (!Layer(SecondaryMotion,V,S,true)) return false;
			for (int I=0;I<M;++I) P[I]+=S[I];
		}
		Change=MoveTemp(P);
	}
	else
	{
		P.Append(X.GetData(),M);
		if (!Layer(SecondaryMotion,X,S,true)) return false;
		if (SecondaryMotion.Size)
		{
			V=S;
			Step->Solve(*Model,V);++ResponseCalls;
			for (int I=0;I<M;++I)
				for (const auto& G:All[I].Owner->Motors[All[I].Index].Gears)
					P[I]+=H*V[G.Coordinate]*G.Ratio*All[I].Rating;
		}
		if (!Layer(Primary,P,Change,false)) return false;
		for (int I=0;I<N;++I) Change[I]+=S[I];
	}
	return true;
}

bool FCoupledControl::Solve(bool Secondary,TArray<double>& Result)
{
	const int M=All.Num();
	Result.Init(0.,M);
	auto& Desired=Secondary?Reserve:Input;
	Index.Init(INDEX_NONE,M);
	for (int I=0;I<M;++I)
		if (Desired[I]!=0. && All[I].Low<All[I].High) Index[I]=0;
	for (const auto& C:Channels) if (C.Signal->Secondary==Secondary && !C.Signal->EffortOnly)
		for (int I=C.First;I<C.Last;++I) Index[Returns[I].Motor]=0;
	int N=0;
	for (int& I:Index) if (I>=0) I=N++;
	if (!N) return true;
	auto& System=Secondary?SecondaryMotion:Primary;
	if (System.Ready && System.Mapping!=Index) System.Clear();
	auto& R=System.Guards;
	const double PrepareStart=Secondary && !System.Ready?FPlatformTime::Seconds():0.;
	int32& Peak=Secondary?MaxSecondary:MaxPrimary;
	Peak=FMath::Max(Peak,N);
	TArray<double> B,Lo,Hi,Direction,Tmp,Tmp2,Spatial;
	System.Size=N;
	if (!System.Ready) System.Mapping=Index;
	System.Tangent.Ready=false;
	B.SetNumUninitialized(N);Lo.SetNumUninitialized(N);Hi.SetNumUninitialized(N);
	for (int I=0;I<M;++I) if (Index[I]>=0)
	{
		const int J=Index[I];
		if (!System.Ready && !Inverse.Num())
		{
			const auto& A=All[I];
			for (const auto& G:A.Owner->Motors[A.Index].Gears)
			{
				checkSlow(State->V.IsValidIndex(G.Coordinate));
				System.Gears.Add({J,G.Coordinate,G.Ratio,A.Rating});
			}
		}
		const double Used=Secondary?Active[I]:0.;
		B[J]=Desired[I];
		Lo[J]=FMath::Min(0.,All[I].Low-Used);
		Hi[J]=FMath::Max(0.,All[I].High-Used);
	}
	Delta=Base;
	if (Secondary)
	{
		Response(Active,Spatial);
		for (int J=0;J<Delta.Num();++J) Delta[J]+=H*Spatial[J];
	}
	else for (int J=0;J<Delta.Num();++J) Delta[J]-=State->V[J];
	const bool Collect=Secondary && (!System.Ready || InspectProtection);
	if (Collect) NextSource.Reset();
	for (const auto& Channel:Channels)
	{
		const auto& T=*Channel.Signal;
		if (T.Secondary==Secondary && !T.EffortOnly)
		{
			const FVector V=Control::Read(Channel,Delta);
			if (!System.Ready)
			{
				// Freeze signal access once per linearization. Do not merge
				// terms: row order and the signs on shared drives matter.
				const auto& Col=Channel.Owner->Observations[T.First];
				const auto& Row=Returns[Channel.First];
				if (T.Last==T.First+1 && Channel.Last==Channel.First+1 && !T.Log &&
					Col.J.Y==0. && Col.J.Z==0.)
					System.Rows.Add({nullptr,Index[Row.Motor],Col.Axis,Col.J.X,Row.Stiffness.X,Row.Damping.X});
				else if (T.Last-T.First<=4 && Channel.Last-Channel.First<=6 && N>32)
				{
					// Freeze the local tangent, including the SO(3) differential.
					// Never expand a long or shared task into a dense product.
					for (int K=Channel.First;K<Channel.Last;++K)
					{
						const auto& F=Returns[K];
						const FVector Gain=F.Damping+H*Control::ErrorSpeed(Channel,F.Stiffness,true);
						for (int L=T.First;L<T.Last;++L)
						{
							const auto& A=Channel.Owner->Observations[L];
							const double G=Gain|A.J;
							if (G!=0.) System.Rows.Add({nullptr,Index[F.Motor],A.Axis,1.,0.,G});
						}
					}
				}
				else System.Rows.Add({&Channel});
			}
			const FVector Position=T.Error-H*Control::ErrorSpeed(Channel,V+T.Speed);
			const FVector Rate=T.Rate-V;
			for (int K=Channel.First;K<Channel.Last;++K)
			{
				const auto& Row=Returns[K];
				B[Index[Row.Motor]]+=(Row.Stiffness|Position)+(Row.Damping|Rate);
			}
		}
		else if (Collect && !T.Secondary)
		{
			// Protect only selected principal directions. For a continuous
			// wrench, protect its realized virtual-work direction.
			if (T.EffortOnly)
			{
				Spatial.Init(0.,State->V.Num());
				for (int K=Channel.First;K<Channel.Last;++K)
				{
					const auto& Row=Returns[K];
					const auto& A=All[Row.Motor];
					const double W=(Row.Stiffness|T.Error)*A.Rating;
					for (const auto& G:A.Owner->Motors[A.Index].Gears) Spatial[G.Coordinate]+=G.Ratio*W;
				}
				NextSource.Observe(Spatial);
			}
			else for (int Axis=0;Axis<3;++Axis)
			{
				FVector Unit(0.);Unit[Axis]=1.;
				bool Used=false;
				for (int K=Channel.First;K<Channel.Last;++K)
					Used|=Returns[K].Stiffness[Axis]!=0. || Returns[K].Damping[Axis]!=0.;
				if (!Used) continue;
				Spatial.Init(0.,State->V.Num());Control::Add(Channel,Unit,Spatial);NextSource.Observe(Spatial);
			}
		}
	}
	if (Collect)
	{
		InspectProtection=false;
		NextSource.Map=Index;
		for (int I=0;I<M;++I)
		{
			const auto& A=All[I];
			NextSource.Ratings.Add(A.Rating);
			for (const auto& G:A.Owner->Motors[A.Index].Gears)
			{
				NextSource.GearAxes.Add(G.Coordinate);
				NextSource.Ratios.Add(G.Ratio);
			}
			NextSource.GearEnds.Add(NextSource.GearAxes.Num());
			if (Index[I]>=0 && A.Owner->Fractions.ContainsByPredicate([&](const auto& Q){return Q.Motor==A.Index;}))
				NextSource.Direct.Add(Index[I]);
		}
		if (GuardFactor==Step->InverseRevision && Prior==NextSource) ++ReusedGuards;
		else
		{
			System.Projected.Ready=false;
			R.Reset();
			GuardFactor=Step->InverseRevision;
			Swap(Prior,NextSource);
			// Apply the transpose to the same ordered rows in a shared
			// tree traversal. Avoid a dense motor inverse for large rigs.
			const int Width=Inverse.Num()?1:16;
			GuardPanel.SetNum(Width);
			int Begin=0;
			for (int I=0;I<Prior.Ends.Num() && R.Num()/N<N;I+=Width)
			{
				if (Input::FNativePhase::Cancelled()) return false;
				const int Count=FMath::Min(Width,Prior.Ends.Num()-I);
				for (int K=0;K<Count;++K)
				{
					auto& V=GuardPanel[K];
					V.Init(0.,State->V.Num());
					for (;Begin<Prior.Ends[I+K];++Begin) V[Prior.Axes[Begin]]=Prior.Values[Begin];
				}
				if (!Inverse.Num())
				{
					Step->SolvePanel(*Model,MakeArrayView(GuardPanel.GetData(),Count));
					ResponseCalls+=Count;
				}
				for (int K=0;K<Count && R.Num()/N<N;++K)
				{
					if (Inverse.Num()) Transpose(System,GuardPanel[K],Direction);
					else
					{
						Direction.Init(0.,N);
						for (const auto& Gear:System.Gears)
							Direction[Gear.Motor]+=GuardPanel[K][Gear.Axis]*Gear.Ratio*Gear.Rating;
					}
					Allocation::Protect(R,Direction);
				}
			}
			for (int I:Prior.Direct)
			{
				Direction.Init(0.,N);Direction[I]=1.;
				Allocation::Protect(R,Direction);
			}
		}
		Protected+=R.Num()/N;
	}
	auto Apply=[&](TConstArrayView<double> X,TArray<double>& Y,bool Adjoint)
	{
		LinearProduct(System,X,Y,Adjoint,Spatial,Tmp);
	};
	// Repeated active-set changes reuse F, but only for small authority
	// blocks. Large rigs retain the forward and adjoint operator.
	if (Secondary && !System.Ready) GuardSeconds+=FPlatformTime::Seconds()-PrepareStart;
	System.Ready=true;
	TArray<double> Solution;
	if (R.Num()/N>=N)
	{
		// Preserve the primary exactly. No need to assemble an operator
		// that can only be applied to a zero vector.
		++Stats.Calls;++Stats.FullRank;
		for (int I=0;I<M;++I) if (Index[I]>=0)
		{
			auto& A=All[I];
			A.Owner->RequestedMotor[A.Index]+=A.Rating*B[Index[I]];
			Stats.RequestResidual=FMath::Max(Stats.RequestResidual,FMath::Abs(B[Index[I]]));
		}
		return true;
	}
	if (N<=32)
	{
		auto& Matrix=System.Small.Matrix;
		if (Matrix.IsEmpty())
		{
			Matrix.Reserve(N*N);
			Direction.Init(0.,N);
			for (int I=0;I<N;++I)
			{
				Direction[I]=1.;Apply(Direction,Tmp2,false);Direction[I]=0.;
				Matrix.Append(Tmp2);
			}
		}
		auto Dense=[&](TConstArrayView<double> X,TArray<double>& Y,bool Adjoint)
		{
			Y.Init(0.,N);
			for (int I=0;I<N;++I)
				for (int J=0;J<N;++J) Y[J]+=X[I]*Matrix[Adjoint?J*N+I:I*N+J];
		};
		if (!Secondary)
		{
			if (!Allocation::Feedback(Dense,B,Lo,Hi,Solution,Tmp2,System.Side,Stats,&System.Small)) return false;
		}
		else if (!Allocation::Bounded(Dense,B,Lo,Hi,R,Solution,Tmp2,Stats,&System.Small,&System.Side)) return false;
		// Keep the uncondensed measurement for small, explicitly
		// assembled systems. Dense multiply has a different roundoff.
		Apply(Solution,Tmp2,false);
	}
	else if (!Secondary)
	{
		if (!Allocation::Feedback(Apply,B,Lo,Hi,Solution,Tmp2,System.Side,Stats)) return false;
	}
	else
	{
		const int K=N-R.Num()/N;
		MaxComplement=FMath::Max(MaxComplement,K);
		ComplementWide+=K>FMath::Min(32,N/3);
		if (!System.Projected.FreeSolution(Apply,R,B,Lo,Hi,Solution,Tmp2,System.Side,Stats))
		{
			++ComplementFallbacks;
			if (!Allocation::Bounded(Apply,B,Lo,Hi,R,Solution,Tmp2,Stats,nullptr,&System.Side,&System.Warm)) return false;
		}
	}
	for (int I=0;I<M;++I) if (Index[I]>=0)
	{
		const int L=Index[I];
		Result[I]=Solution[L];
		auto& A=All[I];
		A.Owner->RequestedMotor[A.Index]+=A.Rating*(Solution[L]+B[L]-Tmp2[L]);
	}
	return true;
}

void FCoupledControl::BalanceLocal()
{
	if (Local.IsEmpty() || H<=0.) return;
	TArray<double> Rate,Column;
	Response(Active,Rate);
	for (auto& B:Local)
	{
		// An actuator at its positive bound can still accelerate the
		// observed motion backwards. The other motors share the same
		// inverse inertia. Include their ordinary, already saturated
		// output in the measurement, not just the added correction.
		FVector EffortRate(0.),Error(0.);
		for (int I=0;I<B.Count;++I)
		{
			const int J=B.Axis[I];
			EffortRate+=B.J[I]*Rate[J];
			Error+=B.J[I]*(Rate[J]+(Base[J]-State->V[J])/H);
		}
		const double Speed=B.Goal.Size();
		if (Speed<B.Unit) continue;
		const FVector Axis=B.Goal/Speed;
		// Withdraw opposing drive only when both the drive itself
		// and the predicted motion have the wrong sign. Do not erase
		// an impact, limit response or other external disturbance.
		const double Excess=FMath::Min(-(Axis|Error),-(Axis|EffortRate))-20.*B.Unit;
		if (Excess<=0.) continue;
		if (!B.Ready)
		{
			for (int I=0;I<B.Count;++I)
			{
				const auto& M=All[B.Motor[I]];
				Column.Init(0.,Rate.Num());
				Column[B.Axis[I]]=M.Rating*M.Owner->Motors[M.Index].Gears[0].Ratio;
				Step->Solve(*Model,Column);
				++ResponseCalls;
				B.Response[I]=FVector::ZeroVector;
				for (int K=0;K<B.Count;++K) B.Response[I]+=B.J[K]*Column[B.Axis[K]];
			}
			B.Ready=true;
		}
		double Remaining=Excess;
		double Move[3]{};
		// The admissible interval covers neutral and the two real
		// requests, and is always inside the original gear limits.
		auto Available=[&](int I,double Q)
		{
			const auto& A=All[B.Motor[I]];
			const double U=FMath::Clamp(Q>0.?FMath::Max(0.,B.Before[I]):FMath::Min(0.,B.Before[I]),A.Low,A.High);
			const double D=U-Active[B.Motor[I]];
			return Q*D>0.?D:0.;
		};
		for (int Pass=0;Pass<B.Count && Remaining>1.e-7;++Pass)
		{
			double Slope=0.;
			for (int I=0;I<B.Count;++I)
			{
				const double Q=B.Response[I]|Axis;
				if (Q*(Available(I,Q)-Move[I])>1.e-10) Slope+=Q*Q;
			}
			if (Slope<1.e-14) break;
			const double Gain=Remaining/Slope;
			for (int I=0;I<B.Count;++I)
			{
				const double Q=B.Response[I]|Axis;
				const double Limit=Available(I,Q);
				const double D=FMath::Clamp(Move[I]+Gain*Q,FMath::Min(0.,Limit),FMath::Max(0.,Limit));
				Remaining-=(D-Move[I])*Q;
				Move[I]=D;
			}
		}
		const double Confidence=B.Weight*FMath::Min(1.,(Speed-B.Unit)/(2.*B.Unit));
		for (int I=0;I<B.Count;++I) Active[B.Motor[I]]+=Move[I]*Confidence;
	}
}

// Pull back real contact normals through the current inertia and
// transmission once per numerical proposal, not once per motor round.
// Contact and all efforts still enter the forward dynamics unchanged.
void FCoupledControl::PrepareSurface(TConstArrayView<FRow> Rows,TConstArrayView<int32> ActiveRows,TConstArrayView<int32> Internal)
{
	if (!ActiveRows.Num() || !All.Num()) return;
	Ordinary=Achieved;
	// A rigid translation of two patches has no direct closing
	// direction. The free inverse mass can still couple it to a
	// relative rotation. Preserve the full response for the pressure
	// check and find which actuators can release that load locally.
	TBitArray<> Eligible(false,All.Num());
	for (const auto& Return:Returns)
	{
		const auto& M=All[Return.Motor];
		if (!M.Owner->Fractions.ContainsByPredicate([&](const auto& V){return V.Motor==M.Index;}))
			Eligible[Return.Motor]=true;
	}
	SurfaceDrive.SetNum(ActiveRows.Num());
	GuardPanel.SetNum(ActiveRows.Num());
	for (int I=0;I<ActiveRows.Num();++I)
	{
		TArray<double>& V=GuardPanel[I];
		V.Init(0.,State->V.Num());
		for (const auto E:Rows[ActiveRows[I]].J) V[E.Column]+=E.Value;
		if (!Internal.Contains(ActiveRows[I])) continue;
		auto& LocalDrive=SurfaceDrive[I];
		for (int M=0;M<All.Num();++M) if (Eligible[M])
		{
			const auto& A=All[M];
			double Leverage=0.,Scale2=0.;
			for (const auto& Gear:A.Owner->Motors[A.Index].Gears)
			{
				Leverage+=V[Gear.Coordinate]*Gear.Ratio;
				Scale2+=Gear.Ratio*Gear.Ratio;
			}
			if (Scale2>0. && Leverage*Leverage>1.e-16*Scale2)
				LocalDrive.Add({M,FMath::Square(Leverage*(A.High-A.Low))/Scale2});
		}
	}
	Step->SolvePanel(*Model,GuardPanel);
	ResponseCalls+=ActiveRows.Num();
	SurfaceResponse.SetNum(GuardPanel.Num());
	for (int I=0;I<GuardPanel.Num();++I)
	{
		auto& C=SurfaceResponse[I];
		C.Init(0.,All.Num());
		for (int K=0;K<All.Num();++K)
		{
			const auto& M=All[K];
			for (const auto& G:M.Owner->Motors[M.Index].Gears)
				C[K]+=M.Rating*G.Ratio*GuardPanel[I][G.Coordinate];
		}
	}
}

void FCoupledControl::ProtectSurface(TArray<double>& Trial) const
{
	if (SurfaceResponse.IsEmpty()) return;
	// Minimise the norm of normalized, additional effort weighted by
	// direct relative motion. On an internal row an authorized local
	// actuator can unload the patch in either direction within its
	// actual remaining range. An effort fraction or an external body
	// is never recruited. Keep the full coupled row for the remainder.
	const int N=Ordinary.Num();
	for (int Pass=0;Pass<6;++Pass)
	{
		bool Changed=false;
		for (int RowIndex=0;RowIndex<SurfaceResponse.Num();++RowIndex)
		{
			const auto& K=SurfaceResponse[RowIndex];
			const auto& LocalDrive=SurfaceDrive[RowIndex];
			if (!LocalDrive.IsEmpty())
			{
				double Shortfall=0.;
				for (int I=0;I<N;++I) Shortfall-=K[I]*(Trial[I]-Ordinary[I]);
				for (int It=0;It<=LocalDrive.Num() && Shortfall>1.e-8;++It)
				{
					double Den=0.;
					for (const auto& P:LocalDrive)
					{
						const int I=P.Motor;
						if ((K[I]>0. && Trial[I]<All[I].High) || (K[I]<0. && Trial[I]>All[I].Low))
							Den+=K[I]*K[I]*P.Weight;
					}
					if (!(Den>1.e-24)) break;
					const double Multiplier=Shortfall/Den;
					const double Old=Shortfall;
					for (const auto& P:LocalDrive)
					{
						const int I=P.Motor;
						const double U=FMath::Clamp(Trial[I]+Multiplier*K[I]*P.Weight,All[I].Low,All[I].High);
						Shortfall-=K[I]*(U-Trial[I]);
						Trial[I]=U;
					}
					if (Shortfall>=Old) break;
					Changed=true;
				}
				if (Shortfall<=1.e-8) continue;
			}
			// Minimise withdrawal in units of each drive's available
			// stroke. The derivative with respect to a fractional change
			// is K_i * delta_i, not the sign of K_i. A real contact may
			// respond a little to almost every drive on a free tree.
			double Miss=0.,Norm2=0.,Largest=0.;
			for (int I=0;I<N;++I)
			{
				const double D=K[I]*(Trial[I]-Ordinary[I]);
				Miss-=D;
				if (D<0.) {Norm2+=D*D;Largest=FMath::Max(Largest,-D);}
			}
			if (Miss<=1.e-8 || Norm2<=1.e-22) continue;
			// Closed form on each piece of the clipped linear function.
			// Recompute the free set only when some drives saturate.
			double Lambda=Miss/Norm2;
			for (int Stage=0;Stage<6 && Lambda*Largest>1.;++Stage)
			{
				double Need=Miss,FreeNorm2=0.,Peak=0.;
				for (int I=0;I<N;++I)
				{
					const double D=K[I]*(Ordinary[I]-Trial[I]);
					if (D<=0.) continue;
					if (Lambda*D>=1.) Need-=D;
					else {FreeNorm2+=D*D;Peak=FMath::Max(Peak,D);}
				}
				if (FreeNorm2<=1.e-22) break;
				Lambda=FMath::Max(Lambda,Need/FreeNorm2);
				Largest=Peak;
			}
			for (int I=0;I<N;++I)
			{
				const double Diff=Ordinary[I]-Trial[I];
				const double D=K[I]*Diff;
				if (D>0.) Trial[I]+=FMath::Min(1.,Lambda*D)*Diff;
			}
			Changed=true;
		}
		if (!Changed) break;
	}
}

bool FCoupledControl::Allocate(TConstArrayView<FRow> Rows,TArray<double>& Effort,bool Correct,TConstArrayView<double> Transfer)
{
	Impulse.Init(0.,State->V.Num());
	for (const auto& Row:Rows)
	{
		// Restitution is never part of the support estimate. The actual
		// step starts again from Net; none of this is added to its RHS.
		if (Row.Category==FRow::ECategory::Lock || Row.Category==FRow::ECategory::Retained) continue;
		if (Row.Impact>0. || Row.Arrival) continue;
		const double Value=Correct?Row.Impulse:Row.Seed;
		if (Value!=0.) for (const auto& Term:Row.J) Impulse[Term.Column]+=Value*Term.Value;
	}
	Base=Impulse;Step->Solve(*Model,Base);
	for (int J=0;J<Base.Num();++J) Base[J]+=Free[J];
	for (int J=0;J<Transfer.Num();++J) Base[J]+=Transfer[J];
	for (const auto& A:All) A.Owner->RequestedMotor[A.Index]=0.;
	const double BeginPrimary=FPlatformTime::Seconds();
	if (!Solve(false,Active)) return false;
	BalanceLocal();
	const double BeginSecondary=FPlatformTime::Seconds();
	PrimarySeconds+=BeginSecondary-BeginPrimary;
	if (!Solve(true,Hold)) return false;
	SecondarySeconds+=FPlatformTime::Seconds()-BeginSecondary;
	Feedback.Init(0.,State->V.Num());
	const bool Previously=Correct && Achieved.Num()==All.Num();
	Achieved.SetNumZeroed(All.Num());
	if (!SurfaceResponse.IsEmpty())
	{
		Limited.SetNumUninitialized(All.Num());
		for (int M=0;M<All.Num();++M) Limited[M]=FMath::Clamp(Active[M]+Hold[M],All[M].Low,All[M].High);
		ProtectSurface(Limited);
	}
	double Change=0.;
	for (int M=0;M<All.Num();++M)
	{
		const auto& A=All[M];
		const auto& Motor=A.Owner->Motors[A.Index];
		const double X=SurfaceResponse.IsEmpty()?FMath::Clamp(Active[M]+Hold[M],A.Low,A.High):Limited[M];
		A.Owner->BeforeSurface[A.Index]=FMath::Clamp(Active[M]+Hold[M],A.Low,A.High)*A.Rating;
		if (Previously) Change=FMath::Max(Change,FMath::Abs(X-Achieved[M]));
		Achieved[M]=X;
		const double U=X*A.Rating;
		A.Owner->Actual[A.Index]=U;
		double Speed=0.,Power=0.;
		for (const auto& G:Motor.Gears)
		{
			Feedback[G.Coordinate]+=G.Ratio*U;
			Speed+=G.Ratio*State->V[G.Coordinate];
			Power+=(G.Ratio*U)*State->V[G.Coordinate];
		}
		MaxPowerError=FMath::Max(MaxPowerError,FMath::Abs(Power-U*Speed));
	}
	Drift=Change;
	MaxDrift=FMath::Max(MaxDrift,Change);
	Effort=Feedback;
	for (const auto& A:All)
		for (const auto& G:A.Owner->Motors[A.Index].Gears)
			A.Owner->Output[G.Coordinate]=Effort[G.Coordinate];
	return true;
}
}
