#include "Domains/Animation/BoneAuthoring/Physics/UeAgentIntervalResponse.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIntervalResponseTest,"UAI.Physics.IntervalResponse",
	EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)

bool FIntervalResponseTest::RunTest(const FString&)
{
	// Different slow couplings every substep, overlapping command hats,
	// nonconstant time steps and a unilateral reset between two nodes.
	const int N=22,K=5;
	TArray<double> A,B,C,U,X,Z,Y,R,D,G,H;
	auto Dot=[](const auto& L,const auto& V){double S=0.;for (int I=0;I<L.Num();++I) S+=L[I]*V[I];return S;};
	for (int J=0;J<N;++J) {X.Add(FMath::Sin(J+.21));Z.Add(FMath::Cos(.33*J));}
	for (int J=0;J<K;++J) U.Add(FMath::Cos(.37*J));
	auto Start=X;
	TArray<FIntervalResponse> Links;
	TArray<int32> Edge{0,3};
	double Err=0.;
	for (int I=0;I<7;++I)
	{
		auto& L=Links.AddDefaulted_GetRef();
		L.N=N;L.Command={I%4,(I%4)+1};
		A.Init(0.,N*N);B.Init(0.,N*N);C.Init(0.,N*2);
		for (int J=0;J<N;++J)
		{
			A[J*N+J]=1.+.002*J;
			B[J*N+J]=1.-.0002*I;
			B[J*N+(J+1)%N]=.001*I;
			C[2*J+(J%2)]=.002*(J+1);
			for (int E:Edge) if (E!=J)
			{
				A[J*N+E]=.0023*(J+1);
				A[E*N+J]=-.0006*(I+2);
			}
		}
		if (I==1) A[7*N+7]=0.; // promote a singular slow pivot
		L.Carry.From(B,N);L.Input.From(C,2);
		L.Defect.Init(.0002,N);
		FPivotedSystem Direct; Direct.Matrix=A;
		if (!Direct.Factor(N) || !L.Prepare(MoveTemp(A),Edge,6)) return false;
		TestTrue(TEXT("reduced support"),L.Reduced());
		if (I==4)
		{
			TArray<double> Normal,Jump,T{.1,.2};
			Normal.Init(.03,N);Jump.Init(.09,N);
			if (!L.Event(4.,Normal,T,Jump,4.)) return false;
		}
		if (!L.Action(X,U,Y,true)) return false;
		R=L.Defect;
		for (int J=0;J<N;++J)
		{
			for (int P=0;P<N;++P) R[J]+=B[J*N+P]*X[P];
			for (int P=0;P<2;++P) R[J]+=C[2*J+P]*U[L.Command[P]];
		}
		if (!Direct.Solve(R)) return false;
		if (I==4)
		{
			double T=.1*U[L.Command[0]]+.2*U[L.Command[1]];
			for (double V:X) T+=.03*V;
			for (double& V:R) V-=.09*T/4.;
		}
		for (int J=0;J<N;++J) Err=FMath::Max(Err,FMath::Abs(Y[J]-R[J]));
		if (!L.Action(X,U,Y)) return false;
		Swap(X,Y);
	}
	G.Init(0.,K);
	const double V=Dot(X,Z);
	for (int I=Links.Num()-1;I>=0;--I)
	{
		if (!Links[I].Pullback(Z,D,G)) return false;
		Swap(Z,D);
	}
	const double Transpose=FMath::Abs(Dot(Start,Z)+Dot(U,G)-V);
	AddInfo(FString::Printf(TEXT("recursive peak=%.4g transpose=%.4g"),Err,Transpose));
	TestTrue(TEXT("assembled original equations"),Err<2.e-10);
	TestTrue(TEXT("entire reverse sweep"),Transpose<2.e-10);
	TestFalse(TEXT("grazing is not a differentiable root"),Links[0].Event(0.,X,{U.GetData(),2},X,1.));
	return true;
}
}
#endif
