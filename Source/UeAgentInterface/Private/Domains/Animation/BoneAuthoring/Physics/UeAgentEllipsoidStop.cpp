#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace Region
{
// Projection of the predicted end coordinate onto a fixed ellipsoid.
// W is the restriction of the inverse step mass, D holds inverse radii.
// For b = D (q + h v_free - center), solve
//    (I + lambda D W D) y = b,   |y| = 1,    lambda >= 0.
// The impulse is -D y lambda/h. The normal is evaluated at the result.
struct FProjection
{
	double W[3][3]{},Free[3]{},D[3]{},Y[3]{};
	double Lambda=0.;

	bool Orthant(const FJointEllipsoid& E,int Mask,double Initial=0.)
	{
		double B[3],M[3][3];
		double Norm=0.;
		for (int I=0;I<3;++I)
		{
			D[I]=(Mask&(1<<I)) ? E.Negative[I] : E.Positive[I];
			B[I]=D[I]*Free[I];
			Norm+=B[I]*B[I];
			for (int J=0;J<=I;++J) M[I][J]=M[J][I]=W[I][J]*D[I]*D[J];
		}
		if (Norm<=1.) return false;
		double Low=0.,High=DBL_MAX;
		Lambda=Initial;
		for (int Turn=0;Turn<24;++Turn)
		{
			// Symmetric LDL in the scaled coordinates. Even a very flat
			// joint volume uses the original radii, including at a stop.
			const double I0=1./(1.+Lambda*M[0][0]);
			const double A=Lambda*M[1][0]*I0,C=Lambda*M[2][0]*I0;
			const double I1=1./(1.+Lambda*(M[1][1]-A*M[1][0]));
			const double T=M[2][1]-C*M[1][0];
			const double K=Lambda*T*I1;
			const double I2=1./(1.+Lambda*(M[2][2]-C*M[2][0]-K*T));
			if (!(I0>0. && I1>0. && I2>0.)) return false;
			auto Solve=[&](double X0,double X1,double X2,double* R)
			{
				X1-=A*X0;
				R[2]=(X2-C*X0-K*X1)*I2;
				R[1]=X1*I1-K*R[2];
				R[0]=X0*I0-C*R[2]-A*R[1];
			};
			Solve(B[0],B[1],B[2],Y);
			Norm=Y[0]*Y[0]+Y[1]*Y[1]+Y[2]*Y[2];
			if (FMath::Abs(Norm-1.)<=1.e-13)
			{
				for (int I=0;I<E.Count;++I)
					if (FMath::Abs(Y[I])>1.e-14 && (Y[I]<0.)!=bool(Mask&(1<<I)) && E.Negative[I]!=E.Positive[I]) return false;
				return FMath::IsFinite(Lambda);
			}
			if (Norm>1.) Low=Lambda; else High=Lambda;
			auto Product=[&](int I){return M[I][0]*Y[0]+M[I][1]*Y[1]+M[I][2]*Y[2];};
			double S[3];
			Solve(Product(0),Product(1),Product(2),S);
			const double Slope=Y[0]*S[0]+Y[1]*S[1]+Y[2]*S[2];
			if (!(Slope>0.)) return false;
			// Newton on reciprocal length, safeguarded by monotonicity.
			const double Next=Lambda+(FMath::Sqrt(Norm)-1.)*Norm/Slope;
			Lambda=Next>Low && Next<High ? Next : High<DBL_MAX ? .5*(Low+High) : 2.*Low;
			if (!(Lambda>0.)) return false;
		}
		return false;
	}
};
#if defined(_MSC_VER) && !defined(__clang__)
#pragma float_control(precise,on,push)
#endif
template<int Width,bool Accumulating>
static FORCENOINLINE void Scatter(const double* const* Column,const double* J,double Next,double Old,
	double* RESTRICT V,double* RESTRICT Y,int N)
{
	// The trial inverse and the previous response stay independent of
	// V. Each lane sums the same two or three columns in axis order.
	const auto A=VectorSetDouble1(J[0]),B=VectorSetDouble1(J[1]),C=VectorSetDouble1(J[2]);
	const auto To=VectorSetDouble1(Next),From=VectorSetDouble1(Old);
	int K=0;
	for (;K+3<N;K+=4)
	{
		auto Value=VectorMultiply(VectorLoad(Column[0]+K),A);
		if constexpr (Width>1) Value=VectorAdd(Value,VectorMultiply(VectorLoad(Column[1]+K),B));
		if constexpr (Width>2) Value=VectorAdd(Value,VectorMultiply(VectorLoad(Column[2]+K),C));
		auto Change=VectorMultiply(Value,To);
		if constexpr (Accumulating) Change=VectorSubtract(Change,VectorMultiply(VectorLoad(Y+K),From));
		VectorStore(Value,Y+K);
		VectorStore(VectorAdd(VectorLoad(V+K),Change),V+K);
	}
	for (;K<N;++K)
	{
		double Value=Column[0][K]*J[0];
		if constexpr (Width>1) Value+=Column[1][K]*J[1];
		if constexpr (Width>2) Value+=Column[2][K]*J[2];
		const double Prior=Accumulating?Y[K]*Old:0.;
		Y[K]=Value;
		V[K]+=Value*Next-Prior;
	}
}
#if defined(_MSC_VER) && !defined(__clang__)
#pragma float_control(pop)
#endif
}

const TArray<double>& FStep::AxisResponse(const FModel& Model,int32 Axis)
{
	auto& C=LocalColumns[Axis];
	if (!ValidColumns[Axis])
	{
		if (ColumnRevision[Axis]!=InverseRevision || C.Num()!=Model.Axes.Num())
		{
			C.Init(0.,Model.Axes.Num());
			C[Axis]=1.;
			Solve(Model,C);
			ColumnRevision[Axis]=InverseRevision;
		}
		ValidColumns[Axis]=true;
	}
	return C;
}

bool FStep::EnforceRegion(const FModel& Model,const FState& State,double H,FRow& R)
{
	const auto& E=*R.Region;
	Region::FProjection P;
	double Length=0.;
	int Sign=0;
	for (int I=0;I<E.Count;++I)
	{
		const int K=E.Column[I];
		const double Own=R.Impulse!=0.?R.Response[K]*R.Impulse:0.;
		P.Free[I]=(State.Q[K]-E.Center[I])+H*(Predicted[K]-Own);
		Length+=FMath::Square(P.Free[I]*E.Inverse(I,P.Free[I]));
		if (P.Free[I]<0.) Sign|=1<<I;
	}
	if (Length<=1.+2.e-14)
	{
		if (R.Impulse!=0.)
			for (int I=0;I<Predicted.Num();++I) Predicted[I]-=R.Response[I]*R.Impulse;
		R.Impulse=0.;
		return true;
	}
	++RegionUpdates;
	const double* Column[3]{};
	for (int I=0;I<E.Count;++I)
	{
		const int J=E.Column[I];
		const auto& C=AxisResponse(Model,J);
		Column[I]=C.GetData();
		for (int K=0;K<E.Count;++K) P.W[I][K]=C[E.Column[K]];
	}
	// The convex piecewise quadratic has at most eight sign regions.
	// Try the original one first and verify every selected radius at exit.
	bool Found=P.Orthant(E,Sign,R.Impulse*H);
	for (int Mask=0;!Found && Mask<(1<<E.Count);++Mask)
		if (Mask!=Sign) Found=P.Orthant(E,Mask);
	if (!Found || !FMath::IsFinite(P.Lambda/H))
	{
		++RegionFallbacks;
		return false; // general tangent iteration; full endpoint check remains
	}
	double Constant=-1.;
	double J[3]{};
	R.J.Reset();
	for (int I=0;I<E.Count;++I)
	{
		J[I]=-P.D[I]*P.Y[I];
		R.J.Add({E.Column[I],J[I]});
		Constant-=J[I]*(State.Q[E.Column[I]]-E.Center[I]);
	}
	const double Next=P.Lambda/H;
	R.Target=Constant/H;
	R.ActiveAxes.Reset();
	R.Response.SetNumUninitialized(Predicted.Num());
	// Mass columns and the output buffer belong to different owners.
	// Specialize outside the hot loop so the compiler can vectorize it.
	double* RESTRICT V=Predicted.GetData();
	double* RESTRICT Y=R.Response.GetData();
	const double Old=R.Impulse;
	auto Update=[&]<int Width,bool Accumulating>()
	{
		Region::Scatter<Width,Accumulating>(Column,J,Next,Old,V,Y,Predicted.Num());
	};
	auto Width=[&]<bool Accumulating>()
	{
		if (E.Count==3) Update.template operator()<3,Accumulating>();
		else if (E.Count==2) Update.template operator()<2,Accumulating>();
		else Update.template operator()<1,Accumulating>();
	};
	if (Old!=0.) Width.template operator()<true>();
	else Width.template operator()<false>();
	R.Effective=R.Dot(R.Response);
	R.Impulse=Next;
	return true;
}
}
