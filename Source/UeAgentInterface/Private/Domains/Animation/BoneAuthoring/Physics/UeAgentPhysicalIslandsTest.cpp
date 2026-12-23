#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPhysicalIslandsTest,"UAI.Physics.IslandOrder",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FPhysicalIslandsTest::RunTest(const FString&)
{
	FModel Model;
	Model.Blocks.SetNum(6);
	Model.Axes.SetNum(7);
	for (int I=0;I<7;++I) Model.Axes[I].Block=I%6;
	FStep S;
	TArray<FRow> Rows;
	for (int I=0;I<6;++I)
	{
		auto& R=Rows.AddDefaulted_GetRef();
		R.Category=FRow::ECategory::Contact;
		R.Add(I,1.);
	}
	S.Partition(Model,Rows);
	TestTrue(TEXT("six roots touching a prescribed world"),S.Order.Num()==6);
	S.Reads={{5,3},{3,2},{2,1},{0,4}};
	S.Partition(Model,Rows);
	auto Earlier=[&](int A,int B){return S.Order.Find(S.Islands[A])<S.Order.Find(S.Islands[B]);};
	TestTrue(TEXT("read-only inputs ordered without return reaction"),
		S.Order.Num()==6 && Earlier(5,3) && Earlier(3,2) && Earlier(2,1) && Earlier(0,4));
	S.Reads.Add({1,3});
	S.Connections.Add({4,5});
	S.Partition(Model,Rows);
	TestTrue(TEXT("shared transmission and measurement cycle"),
		S.Order.Num()==3 && S.Islands[1]==S.Islands[2] && S.Islands[2]==S.Islands[3] &&
		S.Islands[4]==S.Islands[5] && Earlier(0,4) && Earlier(4,2));
	auto& Surface=Rows.AddDefaulted_GetRef();
	Surface.Category=FRow::ECategory::Contact;
	Surface.Add(1,.4);Surface.Add(5,.6);
	auto& Tangent=Rows.AddDefaulted_GetRef();
	Tangent.Category=FRow::ECategory::Friction;
	Tangent.Add(6,1.);
	S.Partition(Model,Rows);
	TestTrue(TEXT("all mixed surface columns, even tangent-only support and shared base"),
		S.Order.Num()==1 && S.Batches[0].Num()==8);
	Rows.SetNum(6);
	S.Reads.Pop();
	S.Connections.Reset();
	S.Partition(Model,Rows);
	TestTrue(TEXT("drop contact and break the loop"),S.Order.Num()==6 && Earlier(2,1));
	return true;
}
}
#endif
