#include "Domains/Animation/BoneAuthoring/Drive/UeAgentMotionReference.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Algo/BinarySearch.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace Guidance
{
FVector InverseLeft(const FVector& R,const FVector& W)
{
	const double D=R.SizeSquared(),Half=.5*FMath::Sqrt(D);
	const double B=D<1.e-6 ? 1./12.+D/720. : (1.-Half/FMath::Tan(Half))/D;
	return W-.5*(R^W)+B*(R^(R^W));
}
FVector LogRate(const FVector& R,const FVector& Desired,const FVector& Measured)
{
	return InverseLeft(R,Desired-ExpRotation(R).RotateVector(Measured));
}
static FVector Left(const FVector& R,const FVector& W)
{
	const double D=R.SizeSquared(),A=FMath::Sqrt(D);
	return W+(D<1.e-6?.5-D/24.:(1.-FMath::Cos(A))/D)*(R^W)
		+(D<1.e-6?1./6.-D/120.:(A-FMath::Sin(A))/(D*A))*(R^(R^W));
}
double Smooth(double X)
{
	X=FMath::Clamp(X,0.,1.);
	return X*X*(3.-2.*X);
}
double Dot(TConstArrayView<double> A,TConstArrayView<double> B)
{
	double S=0.;
	for (int I=0;I<A.Num();++I) S+=A[I]*B[I];
	return S;
}
}
void FMotionReference::Interpolate(const FModel& Model,const FNode& A,const FNode& B,double U,FState& Out)
{
	const double H=B.At.AsDouble()-A.At.AsDouble(),V=1.-U;
	const double P=U*U*(3.-2.*U),L=U*V*V*H,R=-V*U*U*H;
	const double DP=6.*U*V/H,DL=V*(1.-3.*U),DR=U*(3.*U-2.);
	const auto& X=A.State;
	const auto& Y=B.State;
	Out=X;
	for (int I=0;I<X.Q.Num();++I)
	{
		const double D=Y.Q[I]-X.Q[I];
		if (B.Secant.Contains(I))
		{
			Out.Q[I]+=U*D; Out.V[I]=D/H;
			continue;
		}
		Out.Q[I]+=P*D+L*X.V[I]+R*Y.V[I];
		Out.V[I]=DP*D+DL*X.V[I]+DR*Y.V[I];
	}
	for (const auto& Link:Model.Links) if (Link.Tangent)
	{
		FVector QA(0.),QB(0.),WA(0.),WB(0.);
		for (int I:Link.Axes) if (!Model.Axes[I].Slide)
		{
			const int K=Model.Axes[I].Dimension;
			QA[K]=X.Q[I]; QB[K]=Y.Q[I]; WA[K]=X.V[I]; WB[K]=Y.V[I];
		}
		const FQuat Q=ExpRotation(QA);
		const FVector D=RotationLog(ExpRotation(QB)*Q.Inverse());
		const FVector End=Guidance::InverseLeft(D,WB);
		const bool Linear=Link.Axes.ContainsByPredicate([&](int J){return B.Secant.Contains(J) && !Model.Axes[J].Slide;});
		const FVector Local=Linear?U*D:P*D+L*WA+R*End;
		const FVector Angle=RotationLog(ExpRotation(Local)*Q);
		const FVector Rate=Linear?D/H:Guidance::Left(Local,DP*D+DL*WA+DR*End);
		for (int I:Link.Axes) if (!Model.Axes[I].Slide)
		{
			const int K=Model.Axes[I].Dimension;
			Out.Q[I]=Angle[K]; Out.V[I]=Rate[K];
		}
	}
}
bool FMotionReference::Sample(const FModel& Model,double Seconds,FState& Out,TArray<int32>* Unreliable) const
{
	if (Nodes.IsEmpty()) return false;
	const int Right=Algo::LowerBoundBy(Nodes,Seconds,[](const FNode& N){return N.At.AsDouble();});
	if (!Right || Right==Nodes.Num() || Nodes[Right].At.AsDouble()==Seconds)
	{
		const auto& N=Nodes[FMath::Min(Right,Nodes.Num()-1)];
		Out=N.State;
		if (Unreliable) *Unreliable=N.Unreliable;
		return !N.Uncertain;
	}
	const auto& A=Nodes[Right-1]; const auto& B=Nodes[Right];
	Interpolate(Model,A,B,(Seconds-A.At.AsDouble())/(B.At.AsDouble()-A.At.AsDouble()),Out);
	if (Unreliable)
	{
		*Unreliable=B.Unreliable;
		for (int I:A.Unreliable) Unreliable->AddUnique(I);
	}
	return !B.Uncertain && !A.Uncertain;
}

void FReferenceIncrement::Begin(const FModel& Model,const FState& State,FStep& Step,TConstArrayView<FRow> Bounds)
{
	Tasks.Reset(); Terms.Reset();
	Free=Step.Net;
	Step.PrescribedVelocity(Model,State,Bounds,Free);
	Force.Init(0.,Model.Axes.Num());
}

void FReferenceIncrement::Add(const FStep& Step,double H,int First,double Error,double TargetRate,double Weight,
	double K,double D,double Bias,const FAutomaticResponse* Auto,bool Synthesize)
{
	double Mobility=0.,Coupled=0.,Speed=0.;
	for (int I=First;I<Terms.Num();++I)
	{
		const auto& E=Terms[I];
		Speed+=Free[E.Column]*E.Value;
		if (!Step.Prescribed[E.Column] && Step.ResponseMass[E.Column]>0.)
		{
			Mobility+=E.Value*E.Value/Step.ResponseMass[E.Column];
			Coupled+=E.Value*E.Value/FMath::Max(Step.Diagonal[E.Column],Step.ResponseMass[E.Column]);
		}
	}
	if (!(Mobility>1.e-14 && Weight>0.)) { Terms.SetNum(First,EAllowShrinking::No); return; }
	if (Synthesize || (Auto && Auto->Enabled))
	{
		const double W=4.7438645/((Auto && Auto->Settle>0.)?Auto->Settle:.12);
		// Between free and clamped neighbouring coordinates. Pure passive
		// impedance and explicit physical profiles keep their own response.
		const double F=Synthesize && Coupled>0.?FMath::Min(8.,FMath::Sqrt(Mobility/Coupled)):1.;
		K=F*W*W/Mobility;
		D=2.*F*W*((Auto && Auto->Enabled)?Auto->Damping:1.)/Mobility;
	}
	const double S2=Weight*H*(D+H*K);
	const double Right=Weight*H*(K*Error+D*TargetRate+Bias)-S2*Speed;
	if (S2<=1.e-22)
	{
		for (int I=First;I<Terms.Num();++I) Force[Terms[I].Column]+=Right*Terms[I].Value/H;
		Terms.SetNum(First,EAllowShrinking::No);
		return;
	}
	const double S=FMath::Sqrt(S2);
	Tasks.Add({First,Terms.Num(),S,Right/S,1./(1.+S2*Mobility)});
}

void FReferenceIncrement::Maintain(const FDrive& Drive,const FStep& Step,double H)
{
	for (const auto& T:Drive.Signals) if (T.Secondary)
	{
		const int First=Terms.Num();
		for (int J=T.First;J<T.Last;++J)
		{
			const auto& C=Drive.Observations[J];
			if (C.J.X!=0.) Terms.Add({C.Axis,C.J.X});
		}
		Add(Step,H,First,T.Error.X,T.Rate.X,T.Weight,T.Stiffness,T.Damping,T.Supply,&T.Auto,false);
	}
	for (const auto& F:Drive.Fractions) if (Drive.Motors.IsValidIndex(F.Motor))
	{
		const auto& M=Drive.Motors[F.Motor];
		const double Level=FMath::Clamp(F.Intent,-Drive.Usage[F.Motor],Drive.Usage[F.Motor]);
		for (const auto& G:M.Gears)
			Force[G.Coordinate]+=G.Ratio*Level*(Level<0.?M.Profile.Negative:M.Profile.Positive);
	}
}

void FReferenceIncrement::Solve(const FModel& Model,FStep& Step,double H,FMotionReference& Report)
{
	const int Count=Tasks.Num();
	if (!Count) return;
	auto Lift=[&](TConstArrayView<double> X)
	{
		Scratch.Init(0.,Model.Axes.Num());
		for (int I=0;I<Count;++I)
		{
			const auto& T=Tasks[I];
			const double Scale=T.Scale*X[I];
			for (int J=T.First;J<T.Last;++J) Scratch[Terms[J].Column]+=Scale*Terms[J].Value;
		}
		for (int J:Step.DrivenAxes) Scratch[J]=0.;
	};
	auto Response=[&](const FTask& T)
	{
		double S=0.;
		for (int J=T.First;J<T.Last;++J) S+=Terms[J].Value*Scratch[Terms[J].Column];
		return S*T.Scale;
	};
	// Explicit motor supplies enter the free right hand side once.
	Scratch=Force;
	for (int J:Step.DrivenAxes) Scratch[J]=0.;
	Step.Solve(Model,Scratch);
	Correction.Init(0.,Count);
	Weighted.SetNumUninitialized(Count);
	Residual.SetNumUninitialized(Count);
	Product.SetNumUninitialized(Count);
	for (int I=0;I<Count;++I)
	{
		Residual[I]=Tasks[I].Rhs-H*Response(Tasks[I]);
		Weighted[I]=Tasks[I].Preconditioner*Residual[I];
	}
	StepDirection=Weighted;
	double R=Guidance::Dot(Weighted,Residual);
	const double Initial=R;
	for (int K=0;K<FMath::Min(Count,32) && R>FMath::Max(1.e-18,Initial*1.e-12);++K)
	{
		if (Input::FNativePhase::Cancelled()) return;
		Lift(StepDirection);
		Step.Solve(Model,Scratch);
		for (int I=0;I<Count;++I) Product[I]=StepDirection[I]+Response(Tasks[I]);
		const double Den=Guidance::Dot(StepDirection,Product);
		if (!(Den>0.)) break;
		const double Alpha=R/Den;
		for (int I=0;I<Count;++I)
		{
			Correction[I]+=Alpha*StepDirection[I];
			Residual[I]-=Alpha*Product[I];
			Weighted[I]=Tasks[I].Preconditioner*Residual[I];
		}
		const double Next=Guidance::Dot(Weighted,Residual);
		for (int I=0;I<Count;++I) StepDirection[I]=Weighted[I]+Next/R*StepDirection[I];
		R=Next;
		++Report.Iterations;
	}
	if (Initial>1.e-15) Report.MaxResidual=FMath::Max(Report.MaxResidual,FMath::Sqrt(R/Initial));
	Lift(Correction);
	for (int J=0;J<Scratch.Num();++J) Force[J]+=Scratch[J]/H;
}
}
