#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalSchedule.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FScheduleTest,"UAI.Physics.IntegrationClock",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FScheduleTest::RunTest(const FString&)
{
	using FTime=FPhysicalSchedule::FTime;
	TArray<FTime> Reference;
	for (int Hz:{24,60,120,240})
	{
		FPhysicalSchedule Plan;
		TArray<FTime> Observations;
		for (int J=0;J<=Hz;++J)
		{
			FTime T;
			if (!FTime{J,1}.Scale(1,Hz,T)) return false;
			Observations.Add(T);
		}
		const FTime Start{703,10000},End{70401,1000000};
		Plan.Merge(Observations,{Start,End});
		if (Reference.IsEmpty()) Reference=Plan.Steps;
		TestTrue(TEXT("display density leaves physical schedule unchanged"),Plan.Steps==Reference);
		TestTrue(TEXT("pulse narrower than an output tick"),Plan.Steps.Num()==63 &&
			Plan.Steps[5]==Start && Plan.Steps[6]==End);
		int Count=0;
		for (int I=0;I<Observations.Num();++I) if (Plan.Restartable(I))
		{
			TestTrue(TEXT("unique event side"),Plan.Boundary[Count]==I && Plan.Steps[Count]==Observations[I]);
			++Count;
		}
		TestEqual(TEXT("all barriers"),Count,63);
	}
	return true;
}
}
#endif
