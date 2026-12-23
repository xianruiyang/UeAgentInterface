#include "Domains/Animation/BoneAuthoring/Physics/UeAgentPairClock.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FPairClockTest,"UAI.Physics.PairClock",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FPairClockTest::RunTest(const FString&)
{
	const double T=FPairClock::Before(.499,1.,20.,1.);
	TestTrue(TEXT("early stable root"),T+10.*T*T<=.499 && .499-(T+10.*T*T)<1.e-13);
	TestTrue(TEXT("fast pair"),FMath::IsNearlyEqual(.0001,FPairClock::Before(.0002,2.,0.,1.),1.e-15));
	TestEqual(TEXT("stationary"),FPairClock::Before(.01,0.,0.,.5),.5);
	const FVector Tri[3]{{0,0,0},{2,0,0},{0,1,0}},Tilt[3]{{0,0,0},{0,0,0},{0,0,2}};
	TestTrue(TEXT("edge margin"),FMath::IsNearlyEqual(FPairClock::Margin(FVector(.2,.4,.4),Tri),.4/FMath::Sqrt(5.),1.e-12));
	TestTrue(TEXT("turn bound"),FPairClock::NormalRate(Tri,Tilt)>=2.);
	FPairClock Clock;
	TArray<FSupportEntry> E;
	constexpr int N=257;
	int Hits=0;
	for (int K=0;K<240;++K)
	{
		E.Reset();
		for (int I=0;I<N;++I)
		{
			if ((I==0 || I==3) && K>=90 && K<115) continue;
			const int Moment=K%11==0 ? K-7:K;
			const double U=I%17==0?.006*Moment:0.;
			const FVector P(I%13*.031+U,I/13*.027,(I==7 && K==26)?8.:I%3*.002);
			const FVector D(.008+(K%13==0?I%11*.002:0.),.014,.015);
			E.Add({P-D,P+D,I});
		}
		if (K%2) E.Swap(0,11);
		TArray<FIntPoint> Want,Got;
		for (int I=0;I<E.Num();++I) for (int J=I+1;J<E.Num();++J)
			if (FBox(E[I].Lo,E[I].Hi).Intersect(FBox(E[J].Lo,E[J].Hi))) Want.Emplace(E[I].Index,E[J].Index);
		Clock.Pairs(E,N,K%3?.002:0.,[&](int I,int J){Got.Emplace(I,J);});
		if (Want!=Got) { AddError(FString::Printf(TEXT("pair set %d differs"),K));return false; }
		Hits+=Got.Num();
	}
	AddInfo(FString::Printf(TEXT("pairs= %d excluded=%lld tested=%lld early=%lld bytes=%lld"),Hits,Clock.Pruned,Clock.PairTests,Clock.Early,Clock.Bytes()));
	return TestTrue(TEXT("a smaller exact candidate set under rollback"),Hits>0 && Clock.Early>0 && Clock.Pruned>8*Clock.PairTests);
}
}
#endif
