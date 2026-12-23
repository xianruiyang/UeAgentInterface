#pragma once
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"

namespace UE::UAI::BoneAuthoring::Dynamics::Projection
{
// A Newton direction in the active normal space can leave several
// unilateral bounds. Stopping at the *first* zero stalls every other
// branch when a load is tiny. Compare that step with releasing the
// negative reactions together. No clamp is made on pose or velocity.
//
// If d solves W d = r on the affected rows and b is the change to d,
// (d+b)'r = d'Wd + b'r and |d+b|_W^2 = d'Wd + 2 b'r + |b|_W^2.
// The existing factor is L L' = D W D, so the last norm is the
// squared length of L' inv(D) b. Rows outside this block don't move
// in b (their contribution is already in Work).
template<class TRow,class TDirection,class TEntry>
inline void ReleaseBounds(int Count,TConstArrayView<double> Velocity,const double* D,
	double Work,double MinEnergy,double& Fraction,TRow Row,TDirection Direction,TEntry Lower)
{
	if (!(Fraction<1. && Work>MinEnergy)) return;
	TArray<double,TInlineAllocator<96>> Response;
	Response.SetNumZeroed(Count);
	double Change=0.;
	for (int I=0;I<Count;++I)
	{
		const auto& R=Row(I);
		const double Correction=-R.Impulse-Direction(I);
		if (R.Bilateral || Correction<=0.) continue;
		Change+=Correction*(R.Target-R.Dot(Velocity));
		const double Normalized=Correction/D[I];
		for (int J=0;J<=I;++J) Response[J]+=Lower(I,J)*Normalized;
	}
	double Square=0.;
	for (const double T:Response) Square+=T*T;
	const double Slope=Work+Change,Energy=Work+2.*Change+Square;
	if (!(Slope>0. && Energy>MinEnergy)) return;
	const double Size=FMath::Min(1.,Slope/Energy);
	if (!(Size*(2.*Slope-Size*Energy)>Fraction*(2.-Fraction)*Work)) return;
	for (int I=0;I<Count;++I)
	{
		const auto& R=Row(I);
		if (!R.Bilateral) Direction(I)=FMath::Max(-R.Impulse,Direction(I));
	}
	Fraction=Size;
}
}
