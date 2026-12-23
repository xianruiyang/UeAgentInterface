#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMaterialInterval.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIntervalTest,"UAI.Physics.MaterialInterval",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FIntervalTest::RunTest(const FString&)
{
	const FVector Tri[]={{-1.,-1.,0.},{1.,-1.,0.},{0.,1.,0.}};
	const FVector B(.25,.25,.5),C(0.,0.,.99);
	FMaterialInterval S;
	TestTrue(TEXT("rolling with zero slip still changes material coordinates"),S.Closed(Tri,Tri,B,C,C+FVector(.005,0.,0.),1.,.02,0.,1.e-6,.005)
		&& S.SameInterior && S.ProjectionExcursion>=.005 && S.SurfaceExcursion>=.005 &&
		S.MaximumDepth>=.01 && S.MinimumDepth<=.01);
	TestFalse(TEXT("depth crosses stop"),S.Closed(Tri,Tri,B,C,FVector(0.,0.,.97),1.,.02,0.,1.e-6,0.));
	TestFalse(TEXT("nearby new facet must be checked"),S.Closed(Tri,Tri,B,FVector(0.,0.,1.01),C,1.,.02,0.,1.e-6,0.));
	TestFalse(TEXT("endpoints both closed but a release is possible"),S.Closed(Tri,Tri,B,C,C,1.,.02,.012,1.e-6,0.));
	const FVector Edge(0.,-1.,.99);
	TestTrue(TEXT("loaded edge does not certify a persistent interior"),S.Closed(Tri,Tri,FVector(.5,.5,0.),Edge,Edge,1.,.02,0.,1.e-6,0.) && !S.SameInterior);
	return true;
}
}
#endif
