#include "Domains/Animation/BoneAuthoring/Drive/UeAgentJointEffort.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FAutoGainTest,"UAI.Physics.DynamicResponse",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FAutoGainTest::RunTest(const FString&)
{
	for (int Kind=0;Kind<9;++Kind)
	{
		FModel Model;
		for (int I=0;I<2;++I)
		{
			const int B=Model.AddLink(-1,FTransform::Identity);
			Model.AddAxis(B,true,0);
			auto& Body=Model.Bodies.AddDefaulted_GetRef();
			Body.Bone=B;Body.Mass=I==0?2.:4.;Body.Inertia.Diagonal=FVector(.1);
		}
		Model.Finalize();
		Model.Axes[0].D=Kind==7?0.:800.;
		FState State;State.Reset(2);
		FDefinition Def;
		Def.Coordinates.SetNum(2);
		for (int I=0;I<(Kind==0?2:1);++I)
		{
			auto& Motor=Def.Actuators.AddDefaulted_GetRef();
			Motor.Gears.Add({I,1.});
			Motor.Profile.Positive=Kind==3?0.:4.;Motor.Profile.Negative=4.;
			if (Kind==4 || Kind==6) Motor.Gears.Add({1,1.});
		}
		FDrive D;
		TArray<int> Map={0,1};
		D.Bind(Def,Map,2);
		const double H=.01;
		D.Begin(H);
		FAutomaticResponse TestLaw;
		TestLaw.Enabled=true; TestLaw.Settle=.2;
		auto& S=D.Signals.AddDefaulted_GetRef();
		S.Error.X=.06;S.Common=true;S.Auto=TestLaw;S.Last=2;
		D.Observations.Add({0,FVector(1.,0.,0.)});
		D.Observations.Add({1,FVector(Kind==5?-1.e-11:(Kind==6?-2.:-1.),0.,0.),FVector::ZeroVector,Kind==0});
		FStep Frame;
		TArray<FRow> Rows;
		if (Kind>=7)
		{
			auto& N=Rows.AddDefaulted_GetRef();
			N.Category=FRow::ECategory::Lock;
			N.Bilateral=true;
			N.Add(0,.637);
		}
		if (Kind==2)
		{
			auto& N=Rows.AddDefaulted_GetRef();
			N.Category=FRow::ECategory::Contact;N.Seed=.1;N.Add(0,1.);
		}
		TArray<FLoad> Loads;Loads.SetNum(2);
		Frame.Kinematics(Model,State);
		if (!Frame.Factor(Model,State,H,Loads,Rows)) return false;
		FCoupledControl Solver;
		FDrive* Ptr=&D;
		if (!Solver.Prepare(Model,State,Frame,H,Rows,MakeArrayView(&Ptr,1)) || D.Trial.IsEmpty()) return false;
		const auto G=D.Trial[0];
		// One shared actuator in case 4 maps (1,0) to (1/2,1/2).
		// J=(1,-1): d(relative acceleration)/du=(1/2-1/4)/2.
		// In case 6 J=(1,-2) cancels the entire response.
		const double Expected=Kind==0?4./3.:(Kind==3 || Kind==6)?0.:Kind==4?8.:2.;
		const double W=4.74386451839058/.2;
		AddInfo(FString::Printf(TEXT("Auto%d m=%g a=%g k=%g"),Kind,G.FreeMass,G.Capacity,G.P[0].X));
		TestTrue(TEXT("genuine mass; no implicit damping or collateral force"),FMath::Abs(G.FreeMass-Expected)<1.e-9);
		TestTrue(TEXT("gain with support capped by free reference"),FMath::Abs(G.P[0].X-Expected*W*W)<1.e-8);
		if (Kind==2 || Kind>=7) TestTrue(TEXT("blocked but still pressing"),G.Capacity<1.e-12 && G.Blocked==1);
		if (Kind==0) TestTrue(TEXT("bidirectional acceleration envelope"),FMath::Abs(G.Capacity-3.)<1.e-12);
		if (!Kind)
		{
			D.AcceptResponse();
			S.Auto.Settle=.4;S.Auto.Blend=.1;
			for (int I=0;I<2;++I)
			{
				if (!Solver.Prepare(Model,State,Frame,H,Rows,MakeArrayView(&Ptr,1))) return false;
				TestTrue(TEXT("a retry never blends twice"),FMath::Abs(D.Trial[0].P[0].X-
					G.P[0].X*(.25+.75*FMath::Exp(-.1)))<1.e-9);
			}
			S.ObservationFrame=FQuat(FVector::UpVector,.5*UE_DOUBLE_PI);
			if (!Solver.Prepare(Model,State,Frame,H,Rows,MakeArrayView(&Ptr,1))) return false;
			TestTrue(TEXT("transport old anisotropy with the moving observation"),
				FMath::Abs(D.Trial[0].P[0].X-G.P[0].X*.25*(1.-FMath::Exp(-.1)))<1.e-9 &&
				FMath::Abs(D.Trial[0].P[1].Y-G.P[0].X*FMath::Exp(-.1))<1.e-9);
			S.ObservationFrame=FQuat::Identity;
			D.Accepted.Reset();
			S.Common=false; S.Auto={}; S.Span=.2;
			D.Motors[0].Profile.Automatic=TestLaw;
			D.Motors[1].Profile.K=31.;
			D.Motors[1].Profile.D=2.;
			double Saved[2]={};
			for (int Order=0;Order<2;++Order)
			{
				if (!Solver.Prepare(Model,State,Frame,H,Rows,MakeArrayView(&Ptr,1)) ||
					D.Trial.Num()!=1 || Solver.Returns.Num()!=2) return false;
				double Values[2]={};
				for (const auto& R:Solver.Returns) Values[R.Motor]=R.Stiffness.X;
				TestTrue(TEXT("mixed automatic and explicit laws"),
					FMath::Abs(Values[0]-.5*W*W)<1.e-7 && FMath::Abs(Values[1]+31./4.)<1.e-10);
				if (Order)
					TestTrue(TEXT("a different observation order preserves the gains"),
						FMath::Abs(Saved[0]-Values[0])+FMath::Abs(Saved[1]-Values[1])<1.e-10);
				else { Saved[0]=Values[0]; Saved[1]=Values[1]; }
				D.Observations.Swap(0,1);
			}
			D.Motors[1].Profile.Automatic=TestLaw;
			D.Motors[1].Profile.Automatic.Settle=.4;
			if (!Solver.Prepare(Model,State,Frame,H,Rows,MakeArrayView(&Ptr,1))) return false;
			TestTrue(TEXT("different settling times share the same response metric"),
				D.Trial.Num()==2 && D.Trial[0].Source!=D.Trial[1].Source &&
				FMath::Abs(D.Trial[0].P[0].X-4.*D.Trial[1].P[0].X)<1.e-8 &&
				FMath::Abs(D.Trial[0].FreeMass-4./3.)<1.e-8);
			D.AcceptResponse();
			TestTrue(TEXT("response memories do not alias"),D.Accepted.Num()==2);
		}
	}
	return true;
}
}
#endif
