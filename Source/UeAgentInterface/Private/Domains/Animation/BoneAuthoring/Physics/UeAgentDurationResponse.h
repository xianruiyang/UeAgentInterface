#pragma once
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentReactionBranch.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Differential with respect to log(h). Dynamics and the contact tangent
// are those of the current trial, not a secant between output samples.
struct FDurationResponse
{
	const FModel& Model;
	const FStep& Step;
	const FState& From;
	TConstArrayView<double> Tau;
	double H;
	// Additional h*d(impulse)/dh - impulse terms (pulse, time varying
	// field, or independent control derivative) are already in joint units.
	TConstArrayView<double> Extra{};
	static double Material(const FPressureColumn& Pad,double Speed,double H);
	bool Before(FReactionBranch& Branch,const FRow& Stop,TConstArrayView<double> Off,TArray<double>& Drift) const;
	static double Guarded(double Estimate,double Initial,double StartRate,double Exit,double EndRate,double H,bool& Used);
};
}
