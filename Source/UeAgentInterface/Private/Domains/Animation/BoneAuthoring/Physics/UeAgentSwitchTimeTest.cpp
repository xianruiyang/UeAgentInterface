#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSwitchTime.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentReactionBranch.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentDurationResponse.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSwitchTest,"UAI.Physics.SwitchTime",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FSwitchTest::RunTest(const FString&)
{
	using T=FSwitchTime;
	{
		// Re-use the real packed mass and compare an incoming unilateral
		// branch with the free implicit spring at neighbouring durations.
		FModel M;
		const int Link=M.AddLink(-1,FTransform::Identity);
		M.AddAxis(Link,true,0);
		M.Axes[0].D=2.;M.Axes[0].K=30.;
		auto& Body=M.Bodies.AddDefaulted_GetRef();
		Body.Bone=Link;Body.Mass=2.;Body.Inertia.Diagonal=FVector(.01);
		M.Finalize();
		FState Start;Start.Reset(1);Start.V[0]=-2.;
		FStep Step;
		Step.Kinematics(M,Start);
		TArray<FLoad> Loads;Loads.SetNum(1);
		TArray<FRow> Rows;Rows.SetNum(1);
		auto& Stop=Rows[0];Stop.Category=FRow::ECategory::Limit;Stop.J.Add({0,1.});Stop.Target=-1.;
		const double H=.02;
		if (!Step.Factor(M,Start,H,Loads,Rows)) return false;
		Projection::Activate(M,Step,Stop);
		TArray<double> Torque{3.},Bound{-1.},Off,Grad;
		auto RateAt=[](double Dt){return (-4.+Dt*3.)/(2.+Dt*(2.+Dt*30.));};
		Stop.Impulse=(-1.-RateAt(H))/Stop.Effective;
		FReactionBranch Branch(Rows,Bound);
		const FDurationResponse Time{M,Step,Start,Torque,H};
		const double Dh=1.e-7;
		const double Derivative=((H+Dh)*RateAt(H+Dh)-(H-Dh)*RateAt(H-Dh))/(2.*Dh);
		TestTrue(TEXT("mechanical time derivative before new stop"),Branch.Without(Stop,Off) &&
			Time.Before(Branch,Stop,Off,Grad) && FMath::Abs(Grad[0]-Derivative)<1.e-8);
		FPressureColumn Pad;
		const FCompression Soft{.01,100000.,1.,2.,0.},Rigid{};
		Pad.Law.Bind(Soft,Rigid);
		Pad.Area=.001;Pad.AreaSlope=.2;Pad.Gap=-.0008;
		auto Pressure=[&](double Dt){return Pad.Evaluate(-.1,Dt).Impulse;};
		TestTrue(TEXT("including pressure area and damping"),FMath::Abs(
			H*(Pressure(H+Dh)-Pressure(H-Dh))/(2.*Dh)-FDurationResponse::Material(Pad,-.1,H))<1.e-8);
		bool Used=false;
		// Exact rigid angular path projected on a fixed support direction.
		const double Angle=.3;
		const double Q1=.18-FMath::Sin(Angle);
		const double Guess=T::First(.18,-Angle,Q1);
		const double Root=FDurationResponse::Guarded(Guess,.18,-Angle,Q1,-Angle*FMath::Cos(Angle),H,Used);
		TestTrue(TEXT("duration estimate on real rotation"),Used &&
			FMath::Abs(.18-FMath::Sin(Root*Angle))<FMath::Abs(.18-FMath::Sin(Guess*Angle)));
		const double Fold=FDurationResponse::Guarded(.5,.1,-.1,-.1,1.e-14,H,Used);
		TestTrue(TEXT("no Newton step through a tangency"),!Used && Fold==.5);
	}
	TestTrue(TEXT("constant rate"),FMath::Abs(T::First(.1,-.4,-.3)-.25)<1.e-12);
	TestTrue(TEXT("grazing, equal endpoint signs"),FMath::Abs(T::First(.25,-1.,.25)-.5)<1.e-12);
	TestTrue(TEXT("two roots, earliest"),FMath::Abs(T::First(.1875,-1.,.1875)-.25)<1.e-12);
	TestTrue(TEXT("leaves then returns"),FMath::Abs(T::First(.125,.25,-.625)-.5)<1.e-12);
	Input::FRational A{719,30},B{720,30},Out;
	const double Point=1./7.;
	TestTrue(TEXT("cut bracket"),T::Earlier(A,B,Point,Out) && Out>A && Out<B &&
		Out.AsDouble()<=A.AsDouble()+Point/30. && A.AsDouble()+Point/30.-Out.AsDouble()<1.e-9);
	const Input::FRational Base{0,1},Tiny{1,1000000000};
	TestTrue(TEXT("local refinement"),T::Earlier(Base,Tiny,.002,Out) && Out>Base && Out.AsDouble()<=2.e-12);
	FJointEnvelope E{};
	E.Lower=true;
	E.Knots={{0.,-1.},{1.,1.},{2.,-2.}};
	TestTrue(TEXT("hidden knot forward"),FMath::Abs(T::EnvelopeLoss(E,0.,0.,2.,0.)-.25)<1.e-12);
	TestTrue(TEXT("hidden knot reverse"),FMath::Abs(T::EnvelopeLoss(E,2.,0.,0.,0.)-1./3.)<1.e-12);
	// For arbitrary direction, side and point of departure compare the
	// constructed visible envelope to all exact chord inequalities.
	for (int Lower=0;Lower<2;++Lower)
	{
		FJointEnvelope Raw{},View{};
		Raw.Lower=Lower!=0;
		Raw.Knots={{-2.,.2},{-1.,1.},{0.,-.5},{.5,.8},{2.,.4}};
		double Error=0.;
		for (int P0=-18;P0<=18;++P0)
		for (int Gap=0;Gap<4;++Gap)
		{
			const double X0=P0*.25,S=Raw.Sign(),Y0=Raw.Value(Raw.Find(X0),X0)+S*Gap*.25;
			Raw.Visibility(X0,Y0,View);
			for (int To=-48;To<=48;++To)
			{
				const double X1=To*.125;
				double Bound=S*Raw.Value(Raw.Find(X1),X1);
				if (X1!=X0) for (const auto& K:Raw.Knots)
				{
					const double T0=(K.X-X0)/(X1-X0);
					if (T0>0. && T0<1.) Bound=FMath::Max(Bound,S*(Y0+(K.Y-Y0)/T0));
				}
				Error=FMath::Max(Error,FMath::Abs(S*View.Value(View.Find(X1),X1)-Bound));
			}
		}
		AddInfo(FString::Printf(TEXT("swept envelope side=%d chords=14356 error=%.12g"),Lower,Error));
		TestTrue(TEXT("admissible for every interior drift time"),Error<2.e-11);
	}
	FRow N,X,Y;
	N.Effective=1.;N.J.Add({0,1.});N.MuStatic=.5;
	const double V[]={1.,2.,0.};
	TestTrue(TEXT("signed removal"),T::SignedNormal(N,V)==-1.);
	X.Effective=Y.Effective=1.;
	X.J.Add({1,1.});Y.J.Add({2,1.});
	X.Response={0.,1.,0.};Y.Response={0.,0.,1.};
	N.Impulse=2.;N.Target=1.;
	double Margin=0.;
	TestTrue(TEXT("two component stick trial"),T::StickMargin(N,X,Y,V,Margin) && FMath::Abs(Margin+1.)<1.e-12);
	{
		FRow Body[2];
		for (int I=0;I<2;++I)
		{
			Body[I].J.Add({I,1.});
			Body[I].Impulse=1.;
			Body[I].Effective=1.;
		}
		Body[0].Response={1.,.99}; Body[1].Response={.99,1.};
		const double Vel[]={0.,0.};
		FReactionBranch Pair(Body,Vel);
		TArray<double> Off;
		TestTrue(TEXT("coupled stop removal"),Pair.Without(Body[0],Off) &&
			FMath::Abs(Off[0]+.0199)<1.e-12 && FMath::Abs(Off[1])<1.e-12);
		const double Together[]={.1,.1},Separate[]={1.,0.};
		TestTrue(TEXT("supported correction on the same factor"),
			Pair.Transfer(Together,Off) && FMath::Abs(Off[0]+.1)<1.e-12 && FMath::Abs(Off[1]+.1)<1.e-12);
		TestFalse(TEXT("reaction would pull: invalidate predictor"),Pair.Transfer(Separate,Off));
		TestTrue(TEXT("search does not publish loads"),Body[0].Impulse==1. && Body[1].Impulse==1.);
		Body[0].Impulse=0.;
		FReactionBranch Reduced(Body,Vel);
		double W=0.;
		TestTrue(TEXT("signed release mobility"),Reduced.Mobility(Body[0],W) && FMath::Abs(W-.0199)<1.e-12);
		Body[0].Impulse=1.; Body[1].Response[0]=Body[0].Response[1]=1.;
		FReactionBranch Dependent(Body,Vel);
		TestFalse(TEXT("no inverse for redundant stops"),Dependent.Without(Body[0],Off));
	}
	{
		FRow Pad[]={N,X,Y};
		Pad[0].Category=FRow::ECategory::Contact;
		Pad[0].Response={1.,0.,0.};
		Pad[0].Mu=.4; Pad[0].Kinetic=true;
		Pad[1].Category=Pad[2].Category=FRow::ECategory::Friction;
		Pad[1].Impulse=-.8;
		FReactionBranch Slider(Pad,V);
		double Signed=0.;
		TestTrue(TEXT("replace slip by static rows, retaining normal"),Slider.StaticMargin(Pad[0],Signed) &&
			FMath::Abs(Signed+1.8)<1.e-12);
		TArray<double> U={2.,.6,-1.},Q0={.3,.2,.7};
		TestTrue(TEXT("direct and adjoint solve"),Slider.Solve(U) && Slider.Solve(Q0,true) &&
			FMath::Abs(.3*U[0]+.2*U[1]+.7*U[2]-2.*Q0[0]-.6*Q0[1]+Q0[2])<1.e-11);
	}
	// A thin and a wide ellipsoid each overshoot by half their
	// own radius, but not by the same physical angle.
	FJointEllipsoid Ellipse{};
	Ellipse.Count=1;Ellipse.Column[0]=0;
	FRow Stop;
	Stop.Region=&Ellipse; Stop.J.Add({0,1.});Stop.Impulse=1.;
	FState State;
	State.V.Add(0.);State.Q.Add(0.);
	auto Trial=[&](double Radius)
	{
		Ellipse.Negative[0]=Ellipse.Positive[0]=1./Radius;
		Stop.Response={-.5*Radius};
		const double End[]={Radius};
		T Result;
		Result.Boundary(Stop,State,End,1.);
		return Result.Mask;
	};
	TestTrue(TEXT("physical drift not implicit surface units"),Trial(.001)==0 && Trial(.1)!=0);
	FSwitchTime P,Q;
	P.Consider(T::Bottom,.5,2.);P.Consider(T::Joint,.3,3.);P.Consider(T::Slip,.3,4.);
	Q.Consider(T::Slip,.3,4.);Q.Consider(T::Bottom,.5,2.);Q.Consider(T::Joint,.3,3.);
	TestTrue(TEXT("same-time set independent of ordering"),P.U==.3 && P.U==Q.U && P.Mask==Q.Mask &&
		P.Mask==((1u<<T::Joint)|(1u<<T::Slip)));
	return true;
}
}
#endif
