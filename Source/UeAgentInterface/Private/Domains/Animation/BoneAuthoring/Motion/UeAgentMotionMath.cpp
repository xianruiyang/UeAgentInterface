#include "Domains/Animation/BoneAuthoring/Motion/UeAgentMotionMath.h"
#include <cmath>

namespace UE::UAI::BoneAuthoring::Motion::Math
{
namespace
{
double Fraction(double A, double B, double X, bool &Converged)
{
	constexpr double Tiny = 1.e-30;
	auto Guard = [](double V) { return FMath::Abs(V) < Tiny ? Tiny : V; };
	double C = 1., D = 1. / Guard(1. - (A + B) * X / (A + 1.)), H = D;
	for (int32 I = 1; I <= 180; ++I)
	{
		const double Z = 2. * I;
		double K = I * (B - I) * X / ((A + Z - 1.) * (A + Z));
		D = 1. / Guard(1. + K * D);
		C = Guard(1. + K / C);
		H *= C * D;
		K = -(A + I) * (A + B + I) * X / ((A + Z) * (A + Z + 1.));
		D = 1. / Guard(1. + K * D);
		C = Guard(1. + K / C);
		const double Change = C * D;
		H *= Change;
		if (FMath::Abs(Change - 1.) < 1.e-12)
		{
			Converged = true;
			break;
		}
	}
	return H;
}
} // namespace
FBetaShape::FBetaShape(double InA, double InB)
    : A(InA), B(InB), LogNorm(std::lgamma(A + B) - std::lgamma(A) - std::lgamma(B))
{
}
bool FBetaShape::At(double X, FBetaPoint &Out) const
{
	if (X <= 0.)
	{
		Out = {};
		return true;
	}
	if (X >= 1.)
	{
		Out = {1., B / (A + B), 0.};
		return true;
	}
	bool Converged = false;
	const double LogPref = LogNorm + A * std::log(X) + B * std::log1p(-X), Pref = std::exp(LogPref);
	Out.CDF = X < (A + 1.) / (A + B + 2.) ? Pref * Fraction(A, B, X, Converged) / A
	                                      : 1. - Pref * Fraction(B, A, 1. - X, Converged) / B;
	// Incomplete-beta recurrence avoids a second continued fraction for the CDF integral.
	Out.Integral = (X - A / (A + B)) * Out.CDF + Pref / (A + B);
	Out.Density = std::exp(LogNorm + (A - 1.) * std::log(X) + (B - 1.) * std::log1p(-X));
	return Converged && FMath::IsFinite(Out.CDF) && FMath::IsFinite(Out.Integral) && FMath::IsFinite(Out.Density);
}
double IntegratedBeta(const FBetaShape &Shape, double X)
{
	FBetaPoint P;
	Shape.At(X, P);
	return P.Integral + FMath::Max(0., X - 1.);
}
FVector RotationDerivative(const FVector &R, const FVector &Velocity, bool Inverse)
{
	const double Angle = R.Size(), Square = Angle * Angle;
	const FVector First = FVector::CrossProduct(R, Velocity), Second = FVector::CrossProduct(R, First);
	if (Inverse)
	{
		const double B = Angle < 1.e-4 ? 1. / 12. : (1. - .5 * Angle / FMath::Tan(.5 * Angle)) / Square;
		return Velocity - .5 * First + B * Second;
	}
	const double A = Angle < 1.e-4 ? .5 : (1. - FMath::Cos(Angle)) / Square;
	const double B = Angle < 1.e-4 ? 1. / 6. : (Angle - FMath::Sin(Angle)) / (Square * Angle);
	return Velocity + A * First + B * Second;
}
FVector AngularAcceleration(const FVector &R, const FVector &V, const FVector &Acc)
{
	const double T2 = R.SizeSquared(), T = FMath::Sqrt(T2), RV = R.Dot(V);
	const double B = T < 1e-3 ? 1. / 6. - T2 / 120. : (T - FMath::Sin(T)) / (T2 * T);
	const double DA =
	    T < 1e-3 ? RV * (-1. / 12. + T2 / 180.) : RV * (T * FMath::Sin(T) - 2. * (1. - FMath::Cos(T))) / (T2 * T2);
	const double DB = T < 1e-3 ? RV * (-1. / 60. + T2 / 1260.)
	                           : RV * (T * (1. - FMath::Cos(T)) - 3. * (T - FMath::Sin(T))) / (T2 * T2 * T);
	const FVector Cross = R.Cross(V);
	return RotationDerivative(R, Acc, false) + DA * Cross + DB * R.Cross(Cross) + B * V.Cross(Cross);
}
} // namespace UE::UAI::BoneAuthoring::Motion::Math
