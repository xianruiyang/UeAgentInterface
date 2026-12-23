#include "Domains/Animation/BoneAuthoring/Physics/UeAgentIslandFrontier.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "Async/ParallelFor.h"
namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FIslandFrontierTest,"UAI.Physics.IslandFrontier",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FIslandFrontierTest::RunTest(const FString&)
{
	using FTime=FIslandFrontier::FTime;
	auto At=[](int I){return FTime{I,1000};};
	// Ball B moves 1 m/s into A from the right. Radii 0.3 mm each.
	// First possible contact at (6-.6) ms is strictly inside the long step.
	auto Solid=[](double Low,double High)
	{
		return FBox(FVector(.001*Low,0.,0.),FVector(.001*High,0.,0.)).ExpandBy(.0003);
	};
	FIslandFrontier A,B,C;
	A.Begin(At(0)); B.Begin(At(0)); C.Begin(At(0));
	TestTrue(TEXT("long drift"),A.Stage(At(0),At(8),Solid(0.,0.)));
	TestTrue(TEXT("third drift"),C.Stage(At(0),At(8),Solid(-1.,-1.)));
	FTime T;
	for (int I=0;I<8;I+=2)
	{
		TestTrue(TEXT("short drift"),B.Stage(At(I),At(I+2),Solid(4-I,6-I)));
		if (I<4)
		{
			TestFalse(TEXT("no premature release"),A.Separate(B,At(8),T));
			TestTrue(TEXT("independent prefix"),A.Separate(B,At(I+2),T));
			A.Confirm(At(I+2)); B.Confirm(At(I+2)); C.Confirm(At(I+2));
		}
	}
	TestFalse(TEXT("interior encounter"),A.Separate(B,At(8),T));
	TestTrue(TEXT("common lower bracket"),T==At(4));
	TestFalse(TEXT("third body's encounter also unresolved"),B.Separate(C,At(8),T));
	TestTrue(TEXT("discard trial"),B.Stage(At(4),At(8),Solid(1.,2.)));
	TestTrue(TEXT("revoked pair gone"),B.Separate(A,At(8),T) && B.Separate(C,At(8),T) && B.Discarded==2);
	TestFalse(TEXT("gap cannot prove safety"),B.Stage(At(9),At(10),Solid(3.,4.)));
	TestFalse(TEXT("no revision past frontier"),B.Stage(At(2),At(3),Solid(0.,0.)));
	auto Run=[&](int H,bool Concurrent)
	{
		FIslandFrontier Lane[2];
		auto Move=[&](int I)
		{
			FIslandFrontier& P=Lane[I];
			P.Begin(At(0));
			for (int J=0;J<8;J+=H)
				if (!P.Stage(At(J),At(J+H),I?Solid(6-J-H,6-J):Solid(0.,0.))) break;
		};
		if (Concurrent) ParallelFor(2,Move);
		else {Move(0); Move(1);}
		if (Lane[0].Separate(Lane[1],At(8),T)) return -1.;
		return T.AsDouble();
	};
	const auto S=Run(2,false);
	TestTrue(TEXT("same grid"),S==Run(2,true) && S==At(4).AsDouble());
	TestTrue(TEXT("synchronous 1 ms bracket"),Run(1,false)==At(5).AsDouble());
	FIslandFrontier Limit;
	Limit.Begin(At(0));
	for (int J=0;J<Limit.MaxSegments;++J)
		if (!Limit.Stage(At(J),At(J+1),Solid(0.,1.))) return false;
	TestFalse(TEXT("rejoin at high water"),Limit.Stage(At(Limit.MaxSegments),At(Limit.MaxSegments+1),Solid(0.,1.)));
	return true;
}
}
#endif
