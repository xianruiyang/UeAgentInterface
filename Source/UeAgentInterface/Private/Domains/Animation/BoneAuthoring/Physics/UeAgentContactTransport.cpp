#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactTransport.h"
namespace UE::UAI::BoneAuthoring::Dynamics::Transport
{
bool Shares(FVector Origin,TConstArrayView<FVector> Candidates,FVector Direction,
	double Radius,double Tolerance,TArray<double>& Coefficients)
{
	const int N=Candidates.Num();
	if (!N || Tolerance<0. || Direction.IsNearlyZero()) return false;
	const FVector D=Direction.GetSafeNormal();
	TArray<FVector,TInlineAllocator<16>> Lever;
	Coefficients.Init(0.,N);
	int Nearest=0;
	for (int I=0;I<N;++I)
	{
		Lever.Add((Candidates[I]-Origin)^D);
		if (Lever[I].SizeSquared()<Lever[Nearest].SizeSquared()) Nearest=I;
	}
	if (Lever[Nearest].Size()>Radius) return false;
	Coefficients[Nearest]=1.;
	FVector Moment=Lever[Nearest];
	// Each pivot moves a nonnegative amount between two supports.
	// The simplex equality holds without a normalization pass.
	for (int It=0;It<64;++It)
	{
		if (Moment.SizeSquared()<=Tolerance*Tolerance) return true;
		int In=0,Out=-1;
		for (int I=0;I<N;++I)
		{
			const double Derivative=Moment|Lever[I];
			if (Derivative<(Moment|Lever[In])) In=I;
			if (Coefficients[I]>0. && (Out<0 || Derivative>(Moment|Lever[Out]))) Out=I;
		}
		if (Out<0 || Out==In) break;
		const FVector Axis=Lever[Out]-Lever[In];
		if (Axis.SizeSquared()<1.e-28) break;
		const double Amount=FMath::Min(Coefficients[Out],(Moment|Axis)/Axis.SizeSquared());
		if (!(Amount>0.)) break;
		Coefficients[Out]-=Amount;
		Coefficients[In]+=Amount;
		Moment-=Amount*Axis;
	}
	return Moment.SizeSquared()<=Tolerance*Tolerance;
}

// Relative kinetic energy after immediate compression and return, minus
// work of moving material boundaries. W is the projected mobility, so
// a constrained direction does not acquire an extra kinetic term.
double Recovery(double CompressionWork,double Linear,double Quadratic)
{
	const double A=FMath::Max(0.,Quadratic);
	const double E=FMath::Max(1.e-15,1.e-11*(FMath::Abs(CompressionWork)+FMath::Abs(Linear)+A));
	auto Feasible=[&](double U){return CompressionWork+U*(Linear+U*A)<=E;};
	if (Feasible(1.)) return 1.;
	if (!Feasible(0.)) return 0.;
	double Lo=0.,Hi=1.;
	for (int K=0;K<48;++K)
	{
		const double U=.5*(Lo+Hi);
		if (Feasible(U)) Lo=U; else Hi=U;
	}
	return Lo;
}
}
