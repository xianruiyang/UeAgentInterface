#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalHistory.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalPlayback.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
namespace UE::UAI::BoneAuthoring::Dynamics::Playback
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPhysicalHistoryTest,"UAI.Physics.PhysicalHistory",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FPhysicalHistoryTest::RunTest(const FString&)
{
	using FTime=Input::FRational;
	Input::FInputSnapshot Snap;
	AssetEdit::FIssue Issue;
	FJsonObject Document;
	FScene Scene(Snap,Issue,Document);
	FContactGeometry Geometry;
	Scene.Clock={{0,1},{1,250},{1,125}};
	const FTime Gap{2,1000};
	const FBox A(FVector(-1.),FVector(1.)),B(FVector(2.),FVector(3.));
	auto Run=[&](double Initial,double Step,bool Cached,FIslandFrontier& Out)
	{
		Scene.State.Q={Initial};
		Scene.State.V={0.};
		Out.Begin(Scene.Clock[0]);
		FHistory Tape;
		Tape.Begin(Scene,{},Geometry,&Out,Step,.01);
		for (int I=0;I<Scene.Clock.Num();++I)
		{
			const auto* Frozen=Tape.Prior(I);
			if (!!Frozen!=Cached) return false;
			if (Frozen)
			{
				if (Frozen->Q[0]!=Initial) return false;
			}
			else if (I==1)
			{
				if (!Out.Stage(Scene.Clock[0],Gap,A) || !Out.Stage(Gap,Scene.Clock[1],A)) return false;
			}
			else if (I==2 && !Out.Stage(Scene.Clock[1],Scene.Clock[2],B)) return false;
			if (!Tape.Cover(I,Frozen)) return false;
			if (Tape.Record(I,Scene.State,{},{},nullptr))
			{
				auto Memory=MakeShared<FAccepted>();
				Memory->Index=I;
				Tape.Keep(Memory);
			}
		}
		Tape.Publish();
		return Out.Sweep.Num()==3 && Out.Through==Scene.Clock.Last();
	};
	FIslandFrontier First,Second,Read,Changed;
	TestTrue(TEXT("first interval"),Run(17.,.004,false,First));
	TestTrue(TEXT("second interval"),Run(29.,.004,false,Second));
	TestTrue(TEXT("different lane did not erase its neighbour"),Run(17.,.004,true,Read));
	TestTrue(TEXT("material scale invalidates reuse"),Run(17.,.006,false,Changed));
	FTime Unsafe;
	FIslandFrontier Other;
	Other.Begin(Scene.Clock[0]);
	Other.Stage(Scene.Clock[0],Scene.Clock.Last(),B);
	TestFalse(TEXT("replayed span discovers a new encounter"),Read.Separate(Other,Scene.Clock.Last(),Unsafe));
	TestTrue(TEXT("prior path still has both short substeps"),Unsafe==Scene.Clock[1]);
	return true;
}
}
#endif
