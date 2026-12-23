#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactTransport.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactResponse.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
namespace UE::UAI::BoneAuthoring::Dynamics::Transport
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTransportTest,"UAI.Physics.ContactTransport",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FTransportTest::RunTest(const FString&)
{
	const FVector Z(0,0,1),X(1,0,0),Y(0,1,0);
	const FVector Points[]={X,Y,-X-Y};
	TArray<double> A;
	TestTrue(TEXT("split"),Shares(FVector::ZeroVector,Points,Z,2.,1.e-10,A));
	FVector Moment=FVector::ZeroVector;
	double Sum=0.;
	for (int I=0;I<3;++I)
	{
		Moment+=Points[I]^ (A[I]*Z);
		Sum+=A[I];TestTrue(TEXT("positive"),A[I]>=0.);
	}
	TestTrue(TEXT("same wrench"),Moment.Size()<1.e-10 && FMath::Abs(Sum-1.)<1.e-12);
	TestFalse(TEXT("cannot extrapolate"),Shares(1.1*X,Points,Z,2.,1.e-10,A));
	TestTrue(TEXT("common line of action"),Shares(Points[0]+Z,MakeArrayView(Points,1),Z,1.,1.e-10,A));
	TestEqual(TEXT("single elastic impact"),Recovery(-.5,0.,.5),1.);
	TestTrue(TEXT("coupled excess"),FMath::Abs(Recovery(-.5,0.,2.)-.5)<1.e-10);
	TestTrue(TEXT("boundary work"),FMath::Abs(Recovery(-.75,1.,1.)-.5)<1.e-10);
	FLoadPatch Fresh;
	Fresh.Dt=5.e-10;Fresh.Impulse=.081877;
	TestTrue(TEXT("plastic impulse cannot multiply across a clock change"),
		FMath::Abs(Fresh.Transmitted(.00052)*.00052-Fresh.Impulse)<1.e-15);
	Fresh.Impact=Fresh.Impulse;
	TestEqual(TEXT("no second rebound"),Fresh.Transmitted(.005),0.);
	Fresh.Impact=0.;Fresh.Impulse=2.e-8;Fresh.Dt=1.e-9;Fresh.ConfirmedForce=20.;
	TestTrue(TEXT("sustained pressure survives a short event"),FMath::Abs(Fresh.Transmitted(.004)-20.)<1.e-10);
	return true;
}
}
#endif
