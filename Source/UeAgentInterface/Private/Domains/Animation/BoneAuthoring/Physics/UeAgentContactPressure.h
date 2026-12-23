#pragma once
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalDefinition.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// SI. These are material coordinates, not a skin displacement or an
// enlargement of the broad-phase bounds. Calibration belongs to each side.
struct FPressureState
{
	double Pressure=0.,Slope=0.,Potential=0.;
	double Recession[2]={};
};
struct FNormalWork
{
	double Impulse=0.,Stiffness=0.,Stored=0.,Dissipated=0.,Area=0.;
};

struct FPressureLaw
{
	const FCompression* Side[2]={};
	double Stroke=0.,Damping=0.,Peak=0.;
	double ElasticSlope=0.,LinearLimit=0.;
	void Bind(const FCompression& A,const FCompression& B);
	FPressureState Sample(double Depth) const;
	double AreaLimit() const;
};

// A material area quadrature point with an exact local scalar Schur solve.
// Depth is measured normal to the tangent plane. The force always acts at
// the same physical point on the two sides.
struct FPressureColumn
{
	FPressureLaw Law;
	double Gap=0.,Area=0.,AreaSlope=0.;
	// Only the excess already present at the LEFT endpoint decays.
	// A refit can change Gap (curvature), but never this initial value.
	static constexpr double RecoveryTime=1./240.;
	double EntryExcess=0.;
	void Begin(double SignedGap)
	{
		Gap=SignedGap;
		EntryExcess=FMath::Max(0.,-Law.Stroke-SignedGap);
	}
	double StopRate(double H) const
	{
		return -(Law.Stroke+Gap+EntryExcess)/H+EntryExcess/(RecoveryTime+H);
	}
	// h d(stop rate)/dh on the same accepted support.
	double StopTangent(double H) const
	{
		return (Law.Stroke+Gap+EntryExcess)/H-H*EntryExcess/FMath::Square(RecoveryTime+H);
	}
	// A separated column supports pressure only after its gap closes.
	// Speed is the implicit endpoint speed. Depth is positive here.
	double LoadedFraction(double Depth) const
	{
		return Gap>0. ? Depth/(Depth+Gap) : 1.;
	}
	double Potential(double Depth) const;
	FNormalWork Evaluate(double Speed,double H) const;
	double Project(double FreeSpeed,double W,double H,double& Compliance) const;
	double Defect(double Speed,double Impulse,double W,double H) const;
};
}
