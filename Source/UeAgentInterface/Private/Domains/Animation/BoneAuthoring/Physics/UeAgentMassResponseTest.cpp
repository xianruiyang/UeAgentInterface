#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentReactionBranch.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMassResponseTest,"UAI.Physics.ArticulatedResponse",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMassResponseTest::RunTest(const FString&)
{
	auto Compare=[&](int Depth,int Forks,bool Floating,bool Slides)
	{
		FModel M;
		const double H=.003;
		auto Add=[&](int Parent,bool Sliding,int K)
		{
			const int I=M.AddLink(Parent,FTransform(FVector(.011,.021,.04)));
			const bool Root=Floating && I==0;
			M.Links[I].Rotation=Root?EJointRotation::Orientation:EJointRotation::RotationVector;
			for (int C=0;C<(Root?6:1);++C)
			{
				const int J=M.AddAxis(I,Root?C>=3:Sliding,Root?C%3:Slides?0:K%3);
				if (!Slides && !Root) { M.Axes[J].D=.02;M.Axes[J].K=3.; }
			}
			auto& B=M.Bodies.AddDefaulted_GetRef();
			B.Bone=I;
			B.Center=FVector(.04,-.05,.06);
			B.Mass=Slides?1.:1.+K*.025;
			B.Inertia.Diagonal=FVector(.025,.03,.04);
			return I;
		};
		const int Base=Add(-1,Slides,0);
		for (int K=0;K<Forks;++K)
		{
			int Parent=Base;
			for (int I=1;I<=Depth;++I)
			{
				if (I%6==5) Parent=M.AddLink(Parent,FTransform(FVector(0.,.003,.002)));
				Parent=Add(Parent,Slides || I%4==0,I+K);
			}
		}
		M.Finalize();
		FState S;
		const int N=M.Axes.Num();
		S.Reset(N);
		for (int I=0;I<N;++I) { S.Q[I]=.03*FMath::Sin(double(I));S.V[I]=.25*FMath::Cos(.5*I); }
		TArray<FLoad> Loads;
		Loads.SetNum(M.Bodies.Num());
		FStep Sparse,Tree;
		Sparse.FactorChoice=FStep::EFactorChoice::Packed;
		Tree.FactorChoice=FStep::EFactorChoice::Spatial;
		double Prep[2]{},Time[2]{};
		TArray<TArray<double>> Answers[2];
		const int Rhs=Slides?2:8;
		for (int B=0;B<2;++B)
		{
			auto& Step=B?Tree:Sparse;
			Step.Kinematics(M,S);
			for (int J=0;J<12;++J)
			{
				const double Start=FPlatformTime::Seconds();
				if (!Step.Factor(M,S,H,Loads,{})) { AddError(TEXT("unexpected singular pivot"));return; }
				Step.PrepareFeedback(M);
				if (J) Prep[B]+=FPlatformTime::Seconds()-Start;
			}
			for (int J=0;J<32;++J)
			{
				Answers[B].SetNum(Rhs);
				for (int K=0;K<Rhs;++K)
				{
					auto& V=Answers[B][K]; V.SetNum(N);
					for (int I=0;I<N;++I) V[I]=Slides?double(K==I):FMath::Sin(.31*(I+1)*(K+2));
				}
				const double Start=FPlatformTime::Seconds();
				Step.SolvePanel(M,Answers[B]);
				if (J) Time[B]+=FPlatformTime::Seconds()-Start;
			}
		}
		double Error=0.,Balance=0.,Power=0.,Mobility=0.;
		for (int K=0;K<Rhs;++K)
		{
			const auto& X=Answers[1][K];
			TArray<double> Reload;
			Tree.AppliedInertia(M,X,Reload);
			double Work=0.;
			for (int I=0;I<N;++I)
			{
				const double Input=Slides?double(K==I):FMath::Sin(.31*(I+1)*(K+2));
				Error=FMath::Max(Error,FMath::Abs(Answers[0][K][I]-X[I]));
				Balance=FMath::Max(Balance,FMath::Abs(Reload[I]-Input));
				Mobility=FMath::Max(Mobility,FMath::Abs(Tree.ResponseMass[I]-Sparse.ResponseMass[I]));
				Work+=Input*X[I];
			}
			TestTrue(TEXT("positive response work"),Work>0.);
			for (int I=0;I<N;++I)
			{
				const double U=Slides?double(I==0):FMath::Sin(.62*(I+1));
				const double V=Slides?double(K==I):FMath::Sin(.31*(I+1)*(K+2));
				Work=I?Work:0.;
				Work+=U*X[I]-V*Answers[1][0][I];
			}
			Power=FMath::Max(Power,FMath::Abs(Work));
		}
		if (Slides)
		{
			// Two one-kilogramme sliders, M=[2,1;1,1].
			TestTrue(TEXT("closed form"),FMath::Abs(Answers[1][0][0]-1.)+FMath::Abs(Answers[1][0][1]+1.)+
				FMath::Abs(Answers[1][1][0]+1.)+FMath::Abs(Answers[1][1][1]-2.)<1.e-10);
		}
		AddInfo(FString::Printf(TEXT("Spatial check n=%d depth=%d rhs=%d factor_us=%.3f/%.3f panel_us=%.3f/%.3f delta=%.3g residual=%.3g reciprocity=%.3g mass=%.3g"),
			N,Depth,Rhs,Prep[0]*1.e6/11.,Prep[1]*1.e6/11.,Time[0]*1.e6/31.,Time[1]*1.e6/31.,Error,Balance,Power,Mobility));
		TestTrue(TEXT("match, residual and reciprocity"),Error<1.e-7 && Balance<1.e-8 && Power<1.e-7 && Mobility<1.e-8);
		if (!Slides)
		{
			// Apply several local changes against a real (tree) factor.
			// The full velocity and impulse response includes other branches.
			FSupportInterface Local;
			FSupportInterface::FCosts Cost;
			TArray<FRow> Constraints;
			FRow& Target=Constraints.AddDefaulted_GetRef();
			Target.Add(N-1,1.);
			Target.Impulse=1.;
			Target.Response.Init(0.,N);
			Target.Response.Last()=1.;
			Tree.Solve(M,Target.Response);
			Target.Effective=Target.Response.Last();
			TArray<double> Rest; Rest.Init(0.,N);
			double Drift=0.,Momentum=0.,RefSeconds=0.;
			for (int I=0;I<32;++I)
			{
				const auto& Change=Answers[1][I%Rhs];
				const double D=FMath::Max(-1.,-Change.Last()/Target.Effective);
				const auto Start=FPlatformTime::Seconds();
				TArray<double> Reaction;
				Reaction.Init(0.,N);
				Reaction.Last()=D;
				Tree.Solve(M,Reaction);
				RefSeconds+=FPlatformTime::Seconds()-Start;
				TArray<double> Actual;
				if (!Local.Predict(Constraints,Rest,Change,S,H,Actual,Cost)) { AddError(TEXT("inactive set unchanged"));return; }
				for (int J=0;J<N;++J) Drift=FMath::Max(Drift,FMath::Abs(Actual[J]-Reaction[J]));
				TArray<double> BalanceCheck;
				Tree.AppliedInertia(M,Actual,BalanceCheck);
				BalanceCheck.Last()-=D;
				for (double X:BalanceCheck) Momentum=FMath::Max(Momentum,FMath::Abs(X));
			}
			TestTrue(TEXT("condensed full state, reaction, mass and factor reuse"),Drift<1.e-7 &&
				Momentum<1.e-8 && Cost.Used==32 && Cost.Builds==1);
			AddInfo(FString::Printf(TEXT("interface n=%d setup_us=%.3g solve_us=%.3g back_us=%.3g direct_us=%.3g dv=%.2g dp=%.2g"),
				N,Cost.SetupTime*1.e6,Cost.SolveTime*1.e6,Cost.ReturnTime*1.e6,RefSeconds*1.e6,Drift,Momentum));
		}
	};
	Compare(1,1,false,true);
	Compare(7,4,true,false);
	Compare(31,1,true,false);
	Compare(100,1,true,false);
	Compare(192,1,false,false);
	return true;
}
}
#endif
