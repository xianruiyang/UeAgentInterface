#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSheetResponseTest,"UAI.Physics.SheetResponse",
	EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)
bool FSheetResponseTest::RunTest(const FString&)
{
	const FVector X[]={{0.,0.,0.},{.12,0.,0.},{.05,.08,.022},{.03,-.09,.031}};
	FVector G[4];
	double Angle=0.;
	if (!TestTrue(TEXT("hinge"),FSheet::Angle(X,Angle,G))) return false;
	double Worst=0.;
	for (int I=0;I<4;++I) for (int J=0;J<3;++J)
	{
		double P=0.,M=0.;
		FVector Y[]={X[0],X[1],X[2],X[3]},Scratch[4];
		Y[I][J]+=1.e-7;
		if (!FSheet::Angle(Y,P,Scratch)) return false;
		Y[I][J]-=2.e-7;
		if (!FSheet::Angle(Y,M,Scratch)) return false;
		Worst=FMath::Max(Worst,FMath::Abs((P-M)/2.e-7-G[I][J]));
	}
	TestTrue(TEXT("reverse hinge derivative"),Worst<1.e-7);
	FModel Model;
	for (int I=0;I<5;++I)
	{
		const int N=Model.AddLink(-1,FTransform::Identity);
		for (int J=0;J<3;++J) Model.AddAxis(N,true,J);
		auto& Body=Model.Bodies.AddDefaulted_GetRef();
		Body.Bone=N;Body.Mass=I==0?.06:.001;
	}
	auto& S=Model.Sheets.AddDefaulted_GetRef();
	S.FirstLink=1;S.Count=4;
	S.Triangles.Add({1,2,3});S.Triangles.Add({2,1,4});
	S.Hinges.Add({1,2,3,4,Angle-.1,.001,.00002});
	for (const auto& Edge:{FIntPoint(0,1),FIntPoint(1,2),FIntPoint(2,0),FIntPoint(0,3),FIntPoint(1,3)})
		S.Edges.Add({Edge.X+1,Edge.Y+1,(X[Edge.X]-X[Edge.Y]).Size(),40.,.03});
	auto& Tie=S.Pins.AddDefaulted_GetRef();
	Tie.Node=1;Tie.Support.Add({0,FVector::ZeroVector,1.});Tie.K=90.;Tie.D=.2;
	Model.Finalize();
	TestEqual(TEXT("common inverse block"),Model.Blocks.Num(),1);
	FState State;
	State.Reset(15);
	for (int I=0;I<4;++I) for (int J=0;J<3;++J) State.Q[(I+1)*3+J]=X[I][J];
	TArray<FLoad> Loads;Loads.SetNum(5);
	FStep Step;
	Step.Kinematics(Model,State);
	const double H=1./240.;
	if (!TestTrue(TEXT("factor"),Step.Factor(Model,State,H,Loads,{}) && Step.Sheet.Valid)) return false;
	TArray<double> P,Q;
	P.Init(0.,15);Q.Init(0.,15);
	P[3]=.2;P[6]=.5;P[9]=.3;Q[0]=1.;
	auto A=P,B=Q;
	Step.Solve(Model,A);
	Step.Solve(Model,B);
	if (!TestTrue(TEXT("positive coupled solve"),Step.Sheet.Converged)) return false;
	if (!TestTrue(TEXT("small branch was condensed"),!Step.Sheet.Interface.IsEmpty())) return false;
	Step.Sheet.Interface.Reset();
	auto Iterated=P;
	Step.Solve(Model,Iterated);
	double Delta=0.;
	for (int I=0;I<15;++I) Delta=FMath::Max(Delta,FMath::Abs(A[I]-Iterated[I]));
	TestTrue(TEXT("independent matrix-free response"),Delta<1.e-8 && Step.Sheet.Converged && Step.Sheet.Iterations>0);
	TArray<double> Accum;
	Accum.Init(0.,15);Step.Sheet.Multiply(A,Accum);
	double Gap=0.,Work=0.;
	FVector Result=FVector::ZeroVector;
	for (int J=0;J<15;++J)
	{
		const double Response=Model.Bodies[J/3].Mass*A[J];
		Gap=FMath::Max(Gap,FMath::Abs(Response+Accum[J]-P[J]));
		Result[J%3]+=Response;
		Work+=Q[J]*A[J]-P[J]*B[J];
	}
	TestTrue(TEXT("membrane sends pressure into the body"),A[0]>0.);
	TestTrue(TEXT("transpose material impulse"),FMath::Abs(Work)<1.e-9);
	TestTrue(TEXT("equal and opposite internal impulse"),Result.Equals(FVector::XAxisVector,1.e-9));
	TestTrue(TEXT("independent inertia residual"),Gap<1.e-9);
	double Error=0.;
	TestTrue(TEXT("material state remains valid"),Step.Sheet.Move(Model,Step,State,Error) && Error<1.e-12);
	Step.World[3].SetTranslation(.5*X[1]);
	TestFalse(TEXT("unresolved collapse never looks separated"),Step.Sheet.Move(Model,Step,State,Error));
	FSheet::FArea Law{.015,.18,.0004};
	auto U=[](double R){return R<1.?.18*(-FMath::Loge(R)+R-1.-.5*(1.-R)*(1.-R)):0.;};
	for (const double Scale:{.001,.12,.9,1.,1.1})
	{
		const FVector Edge(.15,0.,0.),Arm(.02,.1*Scale,0.);
		FVector Gradient[3];
		double E=0.,K=0.;
		TestTrue(TEXT("nondegenerate area"),Law.Compression(Edge,Arm,Gradient,E,K));
		if (Scale>=1.) {TestTrue(TEXT("no hidden tensile spring"),E==0. && K==0.);continue;}
		const double D=Scale*1.e-5;
		const double Numeric=(U(Scale+D)-U(Scale-D))/(.2*D);
		TestTrue(TEXT("restoring pressure derivative"),K*E<0. && FMath::Abs(K*E*Gradient[2].Y-Numeric)<1.e-7*FMath::Max(1.,FMath::Abs(Numeric)));
		TestTrue(TEXT("zero internal resultant"),(Gradient[0]+Gradient[1]+Gradient[2]).IsNearlyZero(1.e-12));
		TestTrue(TEXT("zero internal torque"),((Edge^Gradient[1])+(Arm^Gradient[2])).IsNearlyZero(1.e-12));
	}
	AddInfo(FString::Printf(TEXT("sheet derivative %.12g inverse %.12g reciprocity %.12g transfer %.12g"),Worst,Gap,Work,A[0]));
	return true;
}
}
#endif
