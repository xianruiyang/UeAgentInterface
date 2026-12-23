#include "Domains/Animation/BoneAuthoring/Definition/UeAgentMassPartition.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMassPartitionTest,"UAI.Physics.MassPartition",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMassPartitionTest::RunTest(const FString&)
{
	using namespace Partition;
	FBody Sample;
	Sample.Center=FVector(.012,-.005,.04);
	Sample.Mass=1.;
	Sample.Inertia.Diagonal=FVector(.003,.004,.006);
	Sample.Inertia.Products=FVector(.0001,.0002,-.0001);
	TArray<FIntegral> Cells;
	FIntegral Source;
	double Known[]={.125,.375,.5};
	for (int I=0;I<3;++I)
	{
		const FTransform T(FQuat(FVector::ForwardVector,.41*I),FVector(.05*I,.1*I*I,-.08*I));
		Source.Add(Sample,T,Known[I]);
		Cells.AddDefaulted_GetRef().Add(Sample,T);
	}
	auto FitResult=Fit(Source,Cells);
	TestTrue(TEXT("moments and non-negative fit"),FitResult.Resolved && FitResult.Residual<1.e-9);
	for (int I=0;I<3;++I) TestTrue(TEXT("density"),FMath::Abs(FitResult.Fraction[I]-Known[I])<1.e-8);
	FBody Combined;
	TestTrue(TEXT("principal inertias and inequalities"),Source.Finish(Combined));
	FIntegral Recovered;
	Recovered.Add(Combined,FTransform::Identity,.35);
	Recovered.Add(Combined,FTransform::Identity,.65);
	TestTrue(TEXT("no duplicate matter"),FMath::Abs(Recovered.M-1.)<1.e-12 &&
		Recovered.First.Equals(Source.First,1.e-12) && Recovered.Origin.Diagonal.Equals(Source.Origin.Diagonal,1.e-12) &&
		Recovered.Origin.Products.Equals(Source.Origin.Products,1.e-12));
	Cells.Add(FIntegral(Cells[1]));
	auto Equal=Fit(Source,Cells);
	TestTrue(TEXT("coincident regions"),Equal.Resolved && FMath::Abs(Equal.Fraction[1]-Equal.Fraction[3])<1.e-10);
	Cells.SetNum(1);
	TestFalse(TEXT("unexplained aggregate"),Fit(Source,Cells).Resolved);
	for (int C=0;C<2;++C)
	{
		FModel Model;
		const int I=Model.AddLink(-1,FTransform::Identity);
		Model.AddAxis(I,false,2);
		const int J=Model.AddLink(I,FTransform(FVector(.1,0.,0.)));
		if (C) {FBody& B=Model.Bodies.Add_GetRef(Combined);B.Bone=J;}
		Model.Finalize();
		FStep Step;
		FState State;State.Reset(1);
		Step.Kinematics(Model,State);
		TArray<FLoad> Loads;Loads.SetNum(C);
		TestEqual(TEXT("zero-mass connector vs empty column"),Step.Factor(Model,State,.01,Loads,{}),C==1);
		if (!C) continue;
		const FVector P(.13,0.,0.),Force(0.,5.,0.);
		const auto& Column=Step.Columns[0];
		TestTrue(TEXT("power at point"),FMath::Abs(((Column.Linear+(Column.Angular^P))|Force)-.65)<1.e-12 &&
			FMath::Abs(Column.Linear|Force)<1.e-12);
	}
	AddInfo(FString::Printf(TEXT("moment fit prior=%g residual=%g iterations=%d"),FitResult.Original,FitResult.Residual,FitResult.Iterations));
	return true;
}
}
#endif
