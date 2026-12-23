#include "Domains/Animation/BoneAuthoring/Drive/UeAgentJointEffort.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDriveResponseTest,"UAI.Physics.DriveResponse",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDriveResponseTest::RunTest(const FString&)
{
	FAllocationStats Stats;
	for (int N:{0,1,3,38})
	{
		TArray<double> B,Lo,Hi,Guard,X,Y;
		B.Init(.7,N);Lo.Init(-1.,N);Hi.Init(1.,N);
		if (N>=3)
		{
			Hi[0]=.2;
			Guard.Init(0.,N);
			Guard[1]=Guard[2]=FMath::Sqrt(.5);
		}
		auto A=[&](TConstArrayView<double> U,TArray<double>& V,bool Adjoint)
		{
			V.Init(0.,N);
			for (int I=0;I<N;++I)
			{
				V[I]+=1.2*U[I];
				if (I) V[Adjoint?I-1:I]+=.17*U[Adjoint?I:I-1];
			}
		};
		TArray<int8> Side;
		if (!Allocation::Bounded(A,B,Lo,Hi,Guard,X,Y,Stats,nullptr,&Side)) return false;
		Allocation::FTangent T;
		T.Prepare(A,Guard,Side,Stats);
		TArray<double> DB,DU,DX,AD,AB,Cost;
		DB.Init(.03,N);DU.Init(0.,N);Cost.Init(-.4,N);
		if (N>=3) {DU[0]=-.12;Cost[1]=.4;}
		if (!T.Product(A,DB,DU,DX,false) || !T.Product(A,Cost,AB,AD,true)) return false;
		double Work=0.;
		for (int I=0;I<N;++I) Work+=Cost[I]*DX[I]-AD[I]*DB[I]-AB[I]*DU[I];
		TestTrue(TEXT("tangent transpose"),FMath::Abs(Work)<1.e-8);
		if (N>=3) TestTrue(TEXT("moving secondary box, protected sum"),
			FMath::Abs(DX[0]-DU[0])+FMath::Abs(DX[1]+DX[2])<1.e-9);
		TArray<double> Diff;Diff.Init(0.,N);
		for (double Sign:{-1.,1.})
		{
			TArray<double> RHS=B,Upper=Hi;
			for (int I=0;I<N;++I)
			{
				RHS[I]+=Sign*.0001*DB[I];
				Upper[I]+=Sign*.0001*DU[I];
			}
			if (!Allocation::Bounded(A,RHS,Lo,Upper,Guard,X,Y,Stats)) return false;
			for (int I=0;I<N;++I) Diff[I]+=X[I]*(Sign/.0002);
		}
		double Worst=0.;
		for (int I=0;I<N;++I) Worst=FMath::Max(Worst,FMath::Abs(DX[I]-Diff[I]));
		TestTrue(TEXT("same-branch central difference"),Worst<1.e-6);
		AddInfo(FString::Printf(TEXT("tangent n=%d, diff=%g, adjoint=%g"),N,Worst,Work));
	}
	// A rank-one shared transmission, including a one-sided release.
	auto Gear=[](TConstArrayView<double> U,TArray<double>& V,bool)
	{
		V.Init(U[0]+U[1],2);
	};
	TArray<double> B={.6,.6},Lo={-.5,-.5},Hi={.5,.5},X,Y;
	if (!Allocation::Bounded(Gear,B,Lo,Hi,{},X,Y,Stats)) return false;
	TestTrue(TEXT("equal shared minimum norm"),FMath::Abs(X[0]-.3)+FMath::Abs(X[1]-.3)<1.e-9);
	B={1.4,1.4};
	if (!Allocation::Bounded(Gear,B,Lo,Hi,{},X,Y,Stats)) return false;
	TestTrue(TEXT("both saturated"),FMath::Abs(X[0]-.5)+FMath::Abs(X[1]-.5)<1.e-9);
	B={.9998,.9998};
	if (!Allocation::Bounded(Gear,B,Lo,Hi,{},X,Y,Stats)) return false;
	TestTrue(TEXT("both release"),FMath::Abs(X[0]-.4999)+FMath::Abs(X[1]-.4999)<1.e-9);
	{
		constexpr int Size=64,Independent=9;
		auto Operator=[](TConstArrayView<double> In,TArray<double>& Out,bool Adjoint)
		{
			Out.Reset();Out.Append(In.GetData(),In.Num());
			for (int I=1;I<In.Num();++I) Out[Adjoint?I-1:I]+=.12*In[Adjoint?I:I-1];
		};
		TArray<double> U,V,Low,High,Desired,Rows,Truth,Observed;
		Desired.SetNumUninitialized(Size);Low.Init(-1.,Size);High.Init(1.,Size);
		for (int I=0;I<Size;++I) Desired[I]=.4*FMath::Cos(3.*I);
		for (int I=0;I<Size-Independent;++I)
		{
			U.Init(0.,Size);U[I]=1.;U[Size-1-(I%Independent)]=.25;
			Allocation::Protect(Rows,U);
		}
		TArray<int8> Sides;
		Allocation::FTangent Small;
		FAllocationStats Measures;
		for (int I=0;I<3;++I)
		{
			Desired.Last()+=.04;
			TestTrue(TEXT("projected free response"),Small.FreeSolution(Operator,Rows,Desired,Low,High,U,V,Sides,Measures));
			if (!Allocation::Bounded(Operator,Desired,Low,High,Rows,Truth,Observed,Measures)) return false;
			double Error=0.;
			for (int J=0;J<Size;++J) Error=FMath::Max(Error,FMath::Abs(Truth[J]-U[J]));
			TestTrue(TEXT("projected response vs full CGLS"),Error<1.e-9);
		}
		TestTrue(TEXT("one projected factor and three RHS"),Measures.ReducedBuilds==1 && Measures.ReducedSolved==3);
		Low.Last()=High.Last()=0.;
		for (int Mode=0;Mode<4;++Mode)
		{
			High[Size-2]=Mode==0?1.:.003;
			Low[Size-3]=Mode<2?-1.:-.002;
			if (Mode==3) for (auto& Value:Desired) Value=-Value;
			TestTrue(TEXT("projected moving boxes"),Small.FreeSolution(Operator,Rows,Desired,Low,High,U,V,Sides,Measures));
			if (!Allocation::Bounded(Operator,Desired,Low,High,Rows,Truth,Observed,Measures)) return false;
			double Gap=0.;
			for (int J=0;J<Size;++J) Gap=FMath::Max(Gap,FMath::Abs(U[J]-Truth[J]));
			TestTrue(TEXT("saturated reduced vs complete protected solve"),Gap<1.e-9);
		}
		TestTrue(TEXT("the free factor survives moving bounds"),Measures.BoxSolutions>0 && Measures.ReducedBuilds==1);
	}
	// The contact reaction changes the implicit drive. The replay uses
	// applied effort only, with no motor controller attached.
	for (double Intent:{-.6,.6})
	{
		FModel M;
		int L=M.AddLink(-1,FTransform::Identity);M.AddAxis(L,true,0);
		auto& Body=M.Bodies.AddDefaulted_GetRef();
		Body.Bone=L;Body.Mass=1.;Body.Inertia.Diagonal=FVector(.1);
		M.Finalize();
		FState Left;Left.Reset(1);
		FStep Step;
		TArray<FLoad> Loads;Loads.SetNum(1);
		TArray<FRow> Rows;auto& R=Rows.AddDefaulted_GetRef();
		R.Category=FRow::ECategory::Contact;R.Add(0,1.);
		Step.Kinematics(M,Left);
		if (!Step.Factor(M,Left,.1,Loads,Rows)) return false;
		FDrive Drive;
		Drive.Motors.AddDefaulted_GetRef().Gears.Add({0,1.});
		Drive.RequestedMotor.Init(0.,1);Drive.Actual.Init(0.,1);Drive.Output.Init(0.,1);
		auto& Sig=Drive.Signals.AddDefaulted_GetRef();Sig.Last=1;Sig.Rate.X=Intent*.5;
		Drive.Observations.Add({0,FVector(1.,0.,0.)});
		FCoupledControl Servo;
		Servo.Step=&Step;Servo.Model=&M;Servo.State=&Left;Servo.H=.1;
		Servo.Free={0.};Servo.Input={0.};Servo.Reserve={0.};
		Servo.All.Add({&Drive,0,1.,-1.,1.});
		Servo.Returns.Add({0,FVector(0.),FVector(2.,0.,0.)});
		Servo.Channels.Add({0,1,&Drive,&Sig});
		TArray<double> Tau;
		if (!Servo.Allocate(Rows,Tau)) return false;
		FState Right=Left;
		if (!Step.Advance(M,Right,.1,Tau,Rows,[](){return false;})) return false;
		auto Applied=Servo.Achieved;
		if (Intent<0.)
		{
			if (!Servo.Allocate(Rows,Tau,true)) return false;
			TArray<double> Trial;
			if (!Servo.PredictReaction(Rows,Applied,Trial)) return false;
			TestTrue(TEXT("jointly loaded drive"),FMath::Abs(Trial[0]+.6)<1.e-10);
			Right=Left;
			if (!Step.Advance(M,Right,.1,Trial,Rows,[](){return false;},true)) return false;
			TestTrue(TEXT("wall support"),FMath::Abs(R.Impulse-.06)+FMath::Abs(Right.V[0])<1.e-10);
		}
		else TestTrue(TEXT("release without suction"),R.Impulse==0. && FMath::Abs(Right.V[0]-.05)<1.e-10);
		AddInfo(FString::Printf(TEXT("slider=%g rate=%g impulse=%g"),Intent,Right.V[0],R.Impulse));
	}
	return true;
}
}
#endif
