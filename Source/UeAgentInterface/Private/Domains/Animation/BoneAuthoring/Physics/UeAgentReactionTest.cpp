#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentPhysicalResponse.h"
namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMechanicalResponseTest,"UAI.Physics.MechanicalResponse",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FMechanicalResponseTest::RunTest(const FString&)
{
	// Independent sliders connected by a signed passive transmission.
	for (auto Backend:{FStep::EFactorChoice::Packed,FStep::EFactorChoice::Spatial})
	{
		FModel Model;
		for (int I=0;I<3;++I)
		{
			const int L=Model.AddLink(-1,FTransform::Identity);
			Model.AddAxis(L,true,0);
			if (I>1) continue;
			auto& Body=Model.Bodies.AddDefaulted_GetRef();
			Body.Bone=L;Body.Mass=1.+I;
			Body.Inertia.Diagonal=FVector(.03);
		}
		auto& S=Model.Elements.AddDefaulted_GetRef();
		S.Gears={{0,1.},{1,-2.}};S.K=12.;S.D=3.;S.Rest=.5;
		Model.Finalize();
		TestEqual(TEXT("joined blocks plus separate marker"),Model.Blocks.Num(),2);
		FStep Step;
		Step.FactorChoice=Backend;
		FState Start;
		Start.Reset(3);
		TArray<FLoad> Loads;
		Loads.SetNum(2);
		TArray<FRow> Rows;
		auto Lock=[&](int I,double Value)
		{
			auto& R=Rows.AddDefaulted_GetRef();
			R.Category=FRow::ECategory::Lock;
			R.Bilateral=true;
			R.J.Add({I,Value});
		};
		Lock(2,1.);Lock(2,2.);
		Step.Kinematics(Model,Start);
		int64 Previous=-1;
		for (double H:{.025,.007})
		{
			TestTrue(TEXT("singular tree, supported subspace"),Step.Factor(Model,Start,H,Loads,Rows,Previous>=0));
			TestTrue(TEXT("h invalidates the response"),Step.InverseRevision!=Previous);
			Previous=Step.InverseRevision;
			if (Step.Singular>=0) return false;
			TArray<TArray<double>> X={{1.,0.,0.},{0.,1.,0.},{.4,-.5,1.}};
			Step.SolvePanel(Model,X);
			const double Lam=H*(S.D+H*S.K);
			const double A=1.+Lam,B=-2.*Lam,C=2.+4.*Lam,Det=A*C-B*B;
			TestTrue(TEXT("closed form and transpose"),
				FMath::Abs(X[0][0]-C/Det)+FMath::Abs(X[1][1]-A/Det)+FMath::Abs(X[0][1]+B/Det)+
				FMath::Abs(X[1][0]-X[0][1])+FMath::Abs(X[2][2])<1.e-11);
			FState End=Start;
			TArray<double> Effort{0.,0.,4.};
			TestTrue(TEXT("recover reaction"),Step.Advance(Model,End,H,Effort,Rows,[](){return false;}));
			TestTrue(TEXT("full source balance"),FMath::Abs(Rows[0].Impulse+2.*Rows[1].Impulse+H*4.)<1.e-10 &&
				FMath::Abs(End.V[2])<1.e-11 && Step.MomentumError<1.e-10);
		}
		// A true bilateral loop through both positive-mass components.
		Lock(0,1.);Rows.Last().J.Add({1,-1.});Rows.Last().Target=.2;
		Step.Kinematics(Model,Start);
		if (!Step.Factor(Model,Start,.01,Loads,Rows)) return false;
		TArray<double> T{1.,2.,0.};
		TestTrue(TEXT("nonzero prescribed relative rate"),Step.Advance(Model,Start,.01,T,Rows,[](){return false;}) &&
			FMath::Abs(Start.V[0]-Start.V[1]-.2)<1.e-10 && Step.MomentumError<1.e-10);
	}
	// Both diagonal and transmitted elastic torques use the accepted
	// velocity. Apply each once before resolving the velocity sources.
	{
		FModel Model;
		const int L=Model.AddLink(-1,FTransform::Identity);
		const int J=Model.AddAxis(L,true,0);
		auto& Mass=Model.Bodies.AddDefaulted_GetRef();
		Mass.Bone=L;Mass.Mass=2.;Mass.Inertia.Diagonal=FVector(.02);
		Model.Axes[J].K=6.;Model.Axes[J].D=12.;Model.Axes[J].Rest=.1;
		auto& Gear=Model.Elements.AddDefaulted_GetRef();
		Gear.Gears={{J,2.}};Gear.K=7.;Gear.D=5.;Gear.Rest=.3;
		Model.Finalize();
		FState Start;Start.Reset(1);Start.V[J]=-.3;
		const double H=.012;
		TArray<FLoad> Load;Load.SetNum(1);
		TArray<FRow> Rows;
		TArray<double> Effort{.75};
		Diagnostics::FPhysicalReading R;
		R.State=Start;R.Step=H;R.Axes.SetNum(1);
		FStep Step;Step.Kinematics(Model,Start);
		if (!Step.Factor(Model,Start,H,Load,Rows) ||
			!Step.Advance(Model,R.State,H,Effort,Rows,[](){return false;})) return false;
		R.Decompose(Step,Model,Start,Effort);
		const auto& A=R.Axes[J];
		const double Total=.6+2.*7.*.3-(12.+4.*5.+H*(6.+4.*7.))*R.State.V[J];
		using V=Diagnostics::FAxisResponse;
		TestTrue(TEXT("implicit joint and transmission per-source balance"),
			R.Decomposed && FMath::Abs(A.PassiveEffort-Total)<1.e-12 &&
			FMath::Abs(A.RateChange[V::Passive]-Total*H/2.)<1.e-12 &&
			FMath::Abs(A.RateChange[V::Motor]-Effort[0]*H/2.)<1.e-12 &&
			FMath::Abs(A.RateChange[V::Remainder])+FMath::Abs(A.RateChange[V::Bias])<1.e-12);
	}
	return true;
}
}
#endif
