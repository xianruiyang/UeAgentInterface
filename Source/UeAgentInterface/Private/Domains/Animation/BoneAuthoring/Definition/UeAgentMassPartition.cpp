#include "Domains/Animation/BoneAuthoring/Definition/UeAgentMassPartition.h"

namespace UE::UAI::BoneAuthoring::Dynamics::Partition
{
static FVector PairProducts(const FVector& C)
{
	return FVector(C.X*C.Y,C.X*C.Z,C.Y*C.Z);
}
void FIntegral::Add(const FBody& Piece,const FTransform& ToCommon,double Share)
{
	if (!(Share>0.) || !(Piece.Mass>0.)) return;
	FBody Selected;
	Selected.Mass=Piece.Mass;
	Selected.VolumeMass=Piece.VolumeMass;
	Selected.Inertia=Piece.Inertia;
	Selected.ScaleMass(ToCommon.GetScale3D());
	const double Kg=Selected.Mass*Share;
	const FVector C=ToCommon.TransformPosition(Piece.Center);
	FVector Col[3];
	for (int K=0;K<3;++K)
	{
		const FVector Local=ToCommon.GetRotation().UnrotateVector((K==0?FVector::ForwardVector:K==1?FVector::RightVector:FVector::UpVector));
		Col[K]=ToCommon.GetRotation().RotateVector(Selected.Inertia.Apply(Local))*Share;
	}
	M+=Kg;
	First+=C*Kg;
	Origin.Diagonal+=FVector(Col[0].X,Col[1].Y,Col[2].Z)+Kg*(FVector(C.SizeSquared())-C*C);
	Origin.Products+=FVector(Col[0].Y,Col[0].Z,Col[1].Z)-Kg*PairProducts(C);
}
bool FIntegral::Finish(FBody& Out) const
{
	if (!(M>0.)) return false;
	Out.Mass=M;
	Out.Center=First/M;
	Out.Inertia.Diagonal=Origin.Diagonal-M*(FVector(Out.Center.SizeSquared())-Out.Center*Out.Center);
	Out.Inertia.Products=Origin.Products+M*PairProducts(Out.Center);
	return Out.Inertia.IsPhysical();
}
struct FMoment
{
	// The tenth entry (mass) is enforced exactly by the simplex.
	FVector C,D,P;
	double Dot(const FMoment& R) const {return (C|R.C)+(D|R.D)+(P|R.P);}
	FMoment operator-(const FMoment& R) const {return {C-R.C,D-R.D,P-R.P};}
	void Accumulate(const FMoment& R,double Weight) { C+=Weight*R.C;D+=Weight*R.D;P+=Weight*R.P; }
};
FFit Fit(const FIntegral& Measured,TConstArrayView<FIntegral> Cells)
{
	FFit Result;
	double Total=0.;
	for (const auto& B:Cells) { if (!(B.M>0.)) return Result;Total+=B.M; }
	if (!(Measured.M>0. && Total>0.)) return Result;
	// Work about the measured centroid so translation cannot dominate
	// the choice of density. Rotated inertias have already been transported.
	const FVector Origin=Measured.First/Measured.M;
	const FVector Shift=FVector(Origin.SizeSquared())-Origin*Origin;
	const FVector D=Measured.Origin.Diagonal/Measured.M-Shift;
	const double L2=FMath::Max(1.e-18,.5*(D.X+D.Y+D.Z));
	auto Column=[&](const FIntegral& Body)
	{
		const FVector C=Body.First/Body.M;
		const FVector Mixed=PairProducts(Origin+C)-PairProducts(Origin)-PairProducts(C);
		return FMoment{(C-Origin)/FMath::Sqrt(L2),
			(Body.Origin.Diagonal/Body.M+Shift-2.*(FVector(C|Origin)-Origin*C))/L2,
			(Body.Origin.Products/Body.M+Mixed-PairProducts(Origin))/L2};
	};
	const auto Goal=Column(Measured);
	TArray<FMoment> A;
	TArray<double> Base;
	FMoment Residual{FVector::ZeroVector,FVector::ZeroVector,FVector::ZeroVector};
	for (const auto& B:Cells)
	{
		const double X=B.M/Total;
		auto& V=A.Add_GetRef(Column(B)-Goal);
		Base.Add(X);
		Residual.Accumulate(V,X);
	}
	Result.Original=FMath::Sqrt(Residual.Dot(Residual));
	auto& W=Result.Fraction;
	W=Base;
	// Exact exchange on the nonnegative mass simplex. Tie-break in
	// integrated density norm at floating point resolution, including
	// coincident pieces. Never assign a negative mass or invert a Gram block.
	constexpr double Tie=2.e-14;
	for (int K=0;K<4096;++K)
	{
		double Min=DBL_MAX,Max=-DBL_MAX;
		int To=-1,From=-1;
		for (int I=0;I<W.Num();++I)
		{
			const double G=A[I].Dot(Residual)+Tie*(W[I]/Base[I]-1.);
			if (G<Min) {Min=G;To=I;}
			if (G>Max && W[I]>0.) {Max=G;From=I;}
		}
		Result.KKTErr=Max-Min;
		Result.Iterations=K;
		if (Max-Min<=1.e-13 || To==From || From<0 || To<0) break;
		const auto V=A[To]-A[From];
		const double Step=FMath::Min(W[From],(Max-Min)/(V.Dot(V)+Tie*(1./Base[From]+1./Base[To])));
		W[From]-=Step;
		W[To]+=Step;
		Residual.Accumulate(V,Step);
	}
	// Identical columns cannot distinguish density; divide their total
	// by source mass. Recompute the ten-moment residual from the output.
	TBitArray<> Shared(false,W.Num());
	for (int I=0;I<W.Num();++I) if (!Shared[I])
	{
		double Weight=W[I],Prior=Base[I];
		TArray<int,TInlineAllocator<4>> Same;
		for (int J=I+1;J<W.Num();++J)
		{
			const auto V=A[I]-A[J];
			if (V.Dot(V)>1.e-28) continue;
			Weight+=W[J];Prior+=Base[J];Shared[J]=true;Same.Add(J);
		}
		if (Same.Num())
		{
			W[I]=Base[I]*(Weight/Prior);
			for (int J:Same) W[J]=Base[J]*(Weight/Prior);
		}
	}
	Residual={FVector::ZeroVector,FVector::ZeroVector,FVector::ZeroVector};
	double Sum=0.;
	for (int I=0;I<W.Num();++I)
	{
		Sum+=W[I];
		Residual.Accumulate(A[I],W[I]);
	}
	Result.Residual=FMath::Sqrt(Residual.Dot(Residual)+FMath::Square(Sum-1.));
	Result.Resolved=Result.KKTErr<=1.e-10 && Result.Residual<=1.e-7 &&
		!W.ContainsByPredicate([](double X){return !(X>0.);});
	return Result;
}
}
