#include "Domains/Animation/BoneAuthoring/Physics/UeAgentDependentLinks.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDependentLinkTest,"UAI.Physics.DependentLinks",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FDependentLinkTest::RunTest(const FString&)
{
	FModel Model;
	const int A=Model.AddLink(-1,FTransform::Identity);
	Model.Links[A].Rotation=EJointRotation::Hinge;
	Model.AddAxis(A,false,0);
	const int B=Model.AddLink(-1,FTransform::Identity);
	Model.AddAxis(B,true,1);
	const int C=Model.AddLink(A,FTransform(FVector(.02,.03,.01)));
	Model.Links[C].Rotation=EJointRotation::Hinge;
	FDependentLink H;
	H.Terms.Add({0,-.6}); H.Terms.Add({1,3.}); H.Offset=.24;
	Model.Links[C].Map=Model.Dependent.Add(H);
	const int D=Model.AddLink(C,FTransform(FVector(.1,.14,.22)));
	FDependentLink S;
	S.Terms.Add({1,-.25});S.Slide=0;
	Model.Links[D].Map=Model.Dependent.Add(S);
	Model.Finalize();
	FState Q;
	Q.Reset(2);Q.Q={1.3,.007};Q.V={-2.4,.9};
	FStep Step;
	Step.Kinematics(Model,Q);
	const FVector X(.012,-.019,.12);
	const FVector P=Step.World[D].TransformPosition(X);
	const FVector U=Step.Velocity[D].At(P);
	const FVector Load(4.5,-.2,2.);
	double Error=0.,Power=0.;
	for (int J=0;J<2;++J)
	{
		FVector V=FVector::ZeroVector;
		Step.RelativeColumns(Model,D,-1,[&](int I,const FTwist& Axis,double K){if (I==J) V+=Axis.At(P)*K;});
		auto End=[&](double E)
		{
			auto T=Q;T.Q[J]+=E;
			FStep Pose;
			Pose.Kinematics(Model,T,FStep::EKinematics::Pose);
			return Pose.World[D].TransformPosition(X);
		};
		Error=FMath::Max(Error,((End(1.e-6)-End(-1.e-6))*5.e5-V).Size());
		Power+=(Load|V)*Q.V[J];
	}
	FVector Relative=FVector::ZeroVector;
	Step.RelativeColumns(Model,D,A,[&](int I,const FTwist& Axis,double K){Relative+=Axis.At(P)*(K*Q.V[I]);});
	const double Difference=(Relative-U+Step.Velocity[A].At(P)).Size();
	AddInfo(FString::Printf(TEXT("coupled surface jacobian=%.9g relative=%.9g power=%.9g"),Error,Difference,Power-(Load|U)));
	// A geared leaf carries mass. Compare the sparse solve against the
	// actual COM velocity, spin and external work for multiple drivers.
	Model.Links[B].Parent=A;
	Model.Links[C].Parent=B;
	auto& Body=Model.Bodies.AddDefaulted_GetRef();
	Body.Mass=2.1; Body.Bone=D; Body.Inertia.Diagonal=FVector(.16); Body.Center=X;
	Model.Finalize();
	FStep Loaded;
	Loaded.Kinematics(Model,Q);
	const FVector Actual=Loaded.Centers[0].V;
	const double Energy=2.1*Actual.SizeSquared()+.16*Loaded.Velocity[D].Angular.SizeSquared();
	TArray<FLoad> L;
	L.SetNum(1); L[0].Force=Load;
	const double H0=.02;
	if (!Loaded.Factor(Model,Q,H0,L,{})) return false;
	const double Work=(Loaded.LoadImpulse[0]*Q.V[0]+Loaded.LoadImpulse[1]*Q.V[1])/H0;
	TArray<double> Momentum={0.,0.};
	for (int I=0;I<2;++I)
	for (int J=0;J<2;++J)
		Momentum[I]+=Loaded.LeftMass[Model.Axes[FMath::Max(I,J)].Offset+Model.Axes[FMath::Min(I,J)].Depth]*Q.V[J];
	const double DifferenceEnergy=Momentum[0]*Q.V[0]+Momentum[1]*Q.V[1]-Energy;
	L[0].Force*=2.;
	if (!Loaded.Factor(Model,Q,H0*.5,L,{},true)) return false;
	Loaded.Solve(Model,Momentum);
	const double Inverse=FMath::Max(FMath::Abs(Momentum[0]-Q.V[0]),FMath::Abs(Momentum[1]-Q.V[1]));
	AddInfo(FString::Printf(TEXT("geared inertia energy=%g work=%g inverse=%g"),DifferenceEnergy,Work-(Load|Actual),Inverse));
	TestTrue(TEXT("geared inertia, force pullback, retry and inverse agree"),
		Model.CoupledMass.Num()==1 && FMath::Abs(DifferenceEnergy)<1.e-10 && FMath::Abs(Work-(Load|Actual))<1.e-10 &&
		FMath::Abs(Loaded.LoadImpulse[0]*Q.V[0]+Loaded.LoadImpulse[1]*Q.V[1]-H0*Work)<1.e-10 && Inverse<1.e-10);
	return TestTrue(TEXT("analytic pullback, common ancestor and action/reaction"),
		Model.Axes.Num()==2 && Error<1.e-8 && FMath::Abs(Power-(Load|U))<1.e-12 && Difference<1.e-12);
}
}
#endif
