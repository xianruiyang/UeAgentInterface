#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactPressure.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
void FPressureLaw::Bind(const FCompression& A,const FCompression& B)
{
	Side[0]=&A;Side[1]=&B;
	Stroke=A.Depth+B.Depth;
	Damping=Stroke>0.?(A.Depth*A.Dissipation+B.Depth*B.Dissipation)/Stroke:0.;
	Peak=FMath::Max(A.Pressure,B.Pressure);
	// On a linear branch the two sides are in series. Once the
	// weaker one bottoms out we fall back to the exact piecewise law.
	ElasticSlope=0.;
	if (Stroke>0. && (!A.Active() || A.Exponent==1.) && (!B.Active() || B.Exponent==1.))
	{
		ElasticSlope=1./((A.Active()?A.Depth/A.Pressure:0.)+(B.Active()?B.Depth/B.Pressure:0.));
		LinearLimit=A.Active() && B.Active()?FMath::Min(A.Pressure,B.Pressure)/ElasticSlope:Stroke;
	}
}
double FPressureLaw::AreaLimit() const
{
	const double A=Side[0]->Area,B=Side[1]->Area;
	return A>0. && B>0.?FMath::Min(A,B):FMath::Max(A,B);
}
static double PositivePower(double X,double A)
{
	return A==1.?X:A==2.?X*X:FMath::Pow(X,A);
}
FPressureState FPressureLaw::Sample(double Depth) const
{
	FPressureState Out;
	if (!(Stroke>0.)) return Out;
	const auto& A=*Side[0];
	const auto& B=*Side[1];
	const auto& M=A.Active()?A:B;
	const double D=FMath::Min(Stroke,Depth);
	if (!(D>0.))
	{
		if ((!A.Active() || A.Exponent==1.) && (!B.Active() || B.Exponent==1.))
			Out.Slope=1./((A.Active()?A.Depth/A.Pressure:0.)+(B.Active()?B.Depth/B.Pressure:0.));
		return Out;
	}
	double P=0.;
	if (!A.Active() || !B.Active()) P=M.Pressure*PositivePower(D/M.Depth,M.Exponent);
	else if (D>=Stroke) P=Peak;
	else
	{
		const auto& L=A.Pressure<B.Pressure?A:B;
		const auto& U=A.Pressure<B.Pressure?B:A;
		const double Split=L.Depth+U.Depth*PositivePower(L.Pressure/U.Pressure,1./U.Exponent);
		if (D>=Split) P=U.Pressure*PositivePower((D-L.Depth)/U.Depth,U.Exponent);
		else if (L.Exponent==U.Exponent) P=L.Pressure*PositivePower(D/Split,L.Exponent);
		else
		{
			// Invert in the displacement of the larger exponent. This
			// avoids an infinite derivative at the origin for thin layers.
			const auto& X=A.Exponent>B.Exponent?A:B;
			const auto& Y=A.Exponent>B.Exponent?B:A;
			double Lo=0.,Hi=FMath::Min(D,X.Depth);
			const double Ratio=X.Exponent/Y.Exponent;
			double T=Hi;
			for (int I=0;I<56;++I)
			{
				P=X.Pressure*PositivePower(T/X.Depth,X.Exponent);
				const double Other=Y.Depth*PositivePower(P/Y.Pressure,1./Y.Exponent);
				const double Error=T+Other-D;
				if (FMath::Abs(Error)<=2.e-14*D) break;
				(Error>0.?Hi:Lo)=T;
				const double Trial=T-Error*T/(T+Other*Ratio);
				T=Trial>Lo && Trial<Hi?Trial:.5*(Lo+Hi);
			}
		}
	}
	Out.Pressure=D==Stroke?Peak:FMath::Min(P,Peak);
	double Inverse=0.;
	for (int I=0;I<2;++I)
	{
		const auto& C=*Side[I];
		if (!C.Active()) continue;
		const double X=FMath::Min(Out.Pressure/C.Pressure,1.);
		const double R=C.Depth*PositivePower(X,1./C.Exponent);
		Out.Recession[I]=R;
		Out.Potential+=C.Pressure*X*R/(1.+C.Exponent);
		if (Out.Pressure<C.Pressure || (D==Stroke && C.Pressure==Peak)) Inverse+=R/C.Exponent;
	}
	if (Inverse>0. && Depth<=Stroke) Out.Slope=Out.Pressure/Inverse;
	return Out;
}

double FPressureColumn::Potential(double Depth) const
{
	const double X=FMath::Clamp(Depth,0.,Law.Stroke);
	if (!(X>0.)) return 0.;
	const auto Tip=Law.Sample(X);
	const double Fixed=Area*Tip.Potential;
	if (!(AreaSlope>0.)) return Fixed;
	if (X<=Law.LinearLimit && Law.ElasticSlope>0.)
		return Fixed+AreaSlope*X*X*Tip.Pressure/3.;
	// Integral of x P(x) dx by parts. Each recession is a power
	// of pressure until its own side bottoms out, then a constant.
	// Integrate the square of the *combined* recession analytically.
	double D2=0.,Lo=0.;
	for (int Segment=0;Segment<2 && Lo<Tip.Pressure;++Segment)
	{
		double Hi=Tip.Pressure;
		for (const auto* C:Law.Side)
			if (C->Active() && C->Pressure>Lo) Hi=FMath::Min(Hi,C->Pressure);
		double Value[2]={},Power[2]={};
		for (int I=0;I<2;++I)
		{
			const auto& C=*Law.Side[I];
			if (!C.Active()) continue;
			Power[I]=C.Pressure>Lo ? 1./C.Exponent : 0.;
			Value[I]=C.Depth*(Power[I]>0.?PositivePower(Hi/C.Pressure,Power[I]):1.);
		}
		for (int I=0;I<2;++I)
			for (int J=0;J<2;++J)
			{
				const double Exponent=1.+Power[I]+Power[J];
				D2+=Hi*(Value[I]*Value[J])*(1.-PositivePower(Lo/Hi,Exponent))/Exponent;
			}
		Lo=Hi;
	}
	return Fixed+.5*AreaSlope*FMath::Max(0.,X*X*Tip.Pressure-D2);
}

FNormalWork FPressureColumn::Evaluate(double Speed,double H) const
{
	FNormalWork Out;
	const double Depth=-Gap-H*Speed;
	if (Depth<=0.) return Out;
	// Integrate only the closed part of a crossing. Use the same
	// response and derivative in scalar, block and residual solves.
	auto Finish=[&]()
	{
		if (Gap>0.)
		{
			const double Fraction=LoadedFraction(Depth);
			Out.Stiffness=Fraction*Out.Stiffness+Out.Impulse*H*Gap/FMath::Square(Depth+Gap);
			Out.Impulse*=Fraction;
			Out.Dissipated*=Fraction;
		}
		return Out;
	};
	if (Law.ElasticSlope>0. && Depth<Law.LinearLimit && Law.Damping==0.)
	{
		Out.Area=Area+AreaSlope*Depth;
		const double Coefficient=Law.ElasticSlope*Depth;
		Out.Impulse=H*Out.Area*Coefficient;
		Out.Stored=(.5*Area+AreaSlope*Depth/3.)*Depth*Coefficient;
		Out.Stiffness=H*H*Law.ElasticSlope*(Area+2.*AreaSlope*Depth);
		return Finish();
	}
	const auto State=Law.Sample(Depth);
	Out.Area=Area+AreaSlope*FMath::Min(Depth,Law.Stroke);
	const double Gain=FMath::Max(0.,1.-Law.Damping*Speed);
	Out.Stored=AreaSlope>0.?Potential(Depth):Area*State.Potential;
	Out.Dissipated=H*Out.Area*State.Pressure*(1.-Gain)*Speed;
	if (Gain>0.)
	{
		Out.Impulse=H*Out.Area*State.Pressure*Gain;
		Out.Stiffness=H*(H*(Out.Area*State.Slope+AreaSlope*State.Pressure)*Gain+Law.Damping*Out.Area*State.Pressure);
	}
	return Finish();
}

double FPressureColumn::Project(double FreeSpeed,double W,double H,double& Compliance) const
{
	Compliance=0.;
	if (FreeSpeed>=-Gap/H) return 0.;
	if (!(W>0.)) return Evaluate(FreeSpeed,H).Impulse;
	// Linear material and an affine contact area give a scalar quadratic
	// in end depth. Rationalise the positive root at a small cap.
	if (Gap<=0. && Law.Damping==0. && (!Law.Side[0]->Active() || !Law.Side[1]->Active()))
	{
		const auto& C=Law.Side[0]->Active()?*Law.Side[0]:*Law.Side[1];
		if (C.Exponent==1.)
		{
			const double K=H*C.Pressure/C.Depth;
			const double D0=-Gap-H*FreeSpeed,T=H*W*K;
			const double X=1.+T*Area;
			const double D=AreaSlope>0.?2.*D0/(X+FMath::Sqrt(X*X+4.*T*AreaSlope*D0)):D0/X;
			if (D>=Law.Stroke)
			{
				if (EntryExcess<=0.) return (D0-Law.Stroke)/(H*W);
				// Elastic pressure saturates at the physical stroke. Only
				// the unilateral stop has a bounded recovery rate.
				return FMath::Max((StopRate(H)-FreeSpeed)/W,H*Law.Peak*(Area+AreaSlope*Law.Stroke));
			}
			const double Derivative=H*K*(Area+2.*AreaSlope*D);
			Compliance=Derivative>0.?1./Derivative:0.;
			return K*(Area+AreaSlope*D)*D;
		}
	}
	// The stop is complementary to the *extra* pressure only. Solve in
	// speed so the bracket cannot cross the material's usable stroke.
	if (Gap<=0. && Law.ElasticSlope>0. && Law.Damping==0.)
	{
		// y = x + h² W k x (a+b x). Use the positive root in a
		// cancellation-safe form; no iterative pressure solve is needed.
		const double Y=-Gap-H*FreeSpeed;
		const double C=H*H*W*Law.ElasticSlope;
		const double B=1.+C*Area;
		const double X=2.*Y/(B+FMath::Sqrt(B*B+4.*C*AreaSlope*Y));
		if (X>=0. && X<Law.LinearLimit)
		{
			const double K=H*H*Law.ElasticSlope*(Area+2.*AreaSlope*X);
			Compliance=K>0.?1./K:0.;
			return H*Law.ElasticSlope*X*(Area+AreaSlope*X);
		}
	}
	const double Stop=StopRate(H);
	double Lo=FMath::Max(FreeSpeed,Stop),Hi=-Gap/H;
	if (Lo>FreeSpeed && Lo-FreeSpeed>=W*Evaluate(Lo,H).Impulse) return (Lo-FreeSpeed)/W;
	double V=Lo;
	for (int Iter=0;Iter<48;++Iter)
	{
		const auto R=Evaluate(V,H);
		const double E=V-FreeSpeed-W*R.Impulse;
		if (FMath::Abs(E)<2.e-13*(1.+FMath::Abs(FreeSpeed)))
		{
			Compliance=R.Stiffness>0.?1./R.Stiffness:0.;
			return R.Impulse;
		}
		(E>0.?Hi:Lo)=V;
		const double Next=V-E/(1.+W*R.Stiffness);
		V=Next>Lo && Next<Hi?Next:.5*(Lo+Hi);
	}
	const auto R=Evaluate(V,H);
	Compliance=R.Stiffness>0.?1./R.Stiffness:0.;
	return R.Impulse;
}

double FPressureColumn::Defect(double Speed,double Impulse,double W,double H) const
{
	const double Stop=StopRate(H)-Speed;
	const double X=-Gap-H*Speed;
	if (Gap<=0. && Law.ElasticSlope>0. && Law.Damping==0. && X<Law.LinearLimit)
	{
		const double P=H*Law.ElasticSlope*FMath::Max(0.,X);
		const double T=X>0.?H*H*Law.ElasticSlope*(Area+2.*AreaSlope*X):0.;
		const double Mobility=W>0.?W:1.;
		return FMath::Max(Stop,(P*(Area+AreaSlope*X)-Impulse)*Mobility/(1.+Mobility*T));
	}
	const auto R=Evaluate(Speed,H);
	// One linearized correction in m/s. This is also the projected
	// residual of the hard stop, including a prescribed zero mobility.
	const double Inv=W>0.?W:1.;
	return FMath::Max(Stop,(R.Impulse-Impulse)*Inv/(1.+Inv*R.Stiffness));
}
}
