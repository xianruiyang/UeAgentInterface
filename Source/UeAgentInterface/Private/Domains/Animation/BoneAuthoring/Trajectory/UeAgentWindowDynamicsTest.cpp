#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentEffortWindow.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FWindowDynamicsTest,"UAI.Physics.WindowDynamics",
	EAutomationTestFlags::EditorContext|EAutomationTestFlags::EngineFilter)

bool FWindowDynamicsTest::RunTest(const FString&)
{
	// Two sliders with different masses seeing a single relative signal.
	// Locking one does not fix its neighbour, nor remove the observation.
	FModel Model;
	FDefinition Def;
	Def.Coordinates.SetNum(2);
	for (int I=0;I<2;++I)
	{
		const int B=Model.AddLink(-1,FTransform::Identity);
		Model.AddAxis(B,true,0);
		auto& Body=Model.Bodies.AddDefaulted_GetRef();
		Body.Bone=B;Body.Mass=I==0?2.:4.;Body.Inertia.Diagonal=FVector(.1);
		auto& A=Def.Actuators.AddDefaulted_GetRef();A.Gears.Add({I,1.});
		A.Profile.Positive=A.Profile.Negative=10.;
	}
	Model.Finalize();Model.Axes[0].K=7.;Model.Axes[1].D=.6;
	constexpr double H=.01;
	// One physical direction expressed in a nearly aligned moving basis.
	// The spurious transverse residual cannot determine the latch speed.
	for (int Real=0;Real<3;++Real)
	{
		FStep Step;
		FState State;State.Reset(2);
		Step.Kinematics(Model,State);
		TArray<FLoad> Loads;Loads.SetNum(2);
		TArray<FRow> Constraints;
		for (int K=0;K<3;++K)
		{
			auto& Row=Constraints.AddDefaulted_GetRef();
			Row.Category=FRow::ECategory::Lock;
			Row.Bilateral=true;
			Row.J.Add({0,K==Real?1.:2.e-16});
			Row.Target=K==Real?.2:-1.e-13;
		}
		if (!Step.Factor(Model,State,H,Loads,Constraints)) return false;
		TestTrue(TEXT("independent anchor direction selected regardless of row order"),
			Step.Anchors.Num()==1 && Step.Anchors[0].Row==Real);
	}
	FCommandWindow Window;
	Window.End=.1;Window.Partition({},2);
	TArray<double> Input={0.,0.,.06,-.04,0.,0.};
	auto Evaluate=[&](double Delta,bool Locked,FWindowSlice* Slice,TArray<double>& Result)
	{
		FState State;State.Reset(2);
		State.Q={Delta*.12,.0};State.V={.1+Delta*.2,Locked?0.:.2-Delta*.03};
		FDrive Drive;
		TArray<int32> Map={0,1};
		Drive.Bind(Def,Map,2);Drive.Begin(H);
		auto& S=Drive.Signals.AddDefaulted_GetRef();
		S.Last=2;S.Stiffness=12.;S.Damping=2.;S.Common=true;
		S.Error.X=.06-State.Q[0]+State.Q[1];
		S.Speed.X=State.V[0]-State.V[1];S.Rate.X=-S.Speed.X;
		Drive.Observations.Add({0,FVector(1.,0.,0.)});
		Drive.Observations.Add({1,FVector(-1.,0.,0.)});
		FStep Step;
		TArray<FRow> Rows;
		if (Locked)
		{
			auto& R=Rows.AddDefaulted_GetRef();
			R.Category=FRow::ECategory::Lock;R.Add(1,1.);R.Bilateral=true;
		}
		TArray<FLoad> Loads;Loads.SetNum(2);
		Step.Kinematics(Model,State);
		if (!Step.Factor(Model,State,H,Loads,Rows)) return false;
		FCoupledControl Servo;
		auto* Ptr=&Drive;
		if (!Servo.Prepare(Model,State,Step,H,Rows,MakeArrayView(&Ptr,1))) return false;
		FCommandMap Commands;
		for (int I=0;I<Input.Num();++I) Window.Values[I]=Delta*Input[I];
		Window.Allocate(Servo,.025,Commands);
		if (Commands.Rank!=1) return false;
		TArray<double> Tau;
		FState End=State;
		if (!Servo.Allocate(Rows,Tau) || !Step.Advance(Model,End,H,Tau,Rows,[]{return false;})) return false;
		if (Slice && !Slice->Build(Servo,Rows,Commands,.02)) return false;
		Result=End.V;Result.Append(End.Q);
		return true;
	};

	for (bool Locked:{false,true})
	{
		FWindowSlice Slice;
		TArray<double> Plus,Minus,Actual,Next,Seed={.4,.2,.1,-.7},Carry,DV,DU;
		TArray<double> Direction={.2,Locked?0.:-.03,.12,0.};
		constexpr double Eps=1.e-5;
		if (!Evaluate(0.,Locked,&Slice,Actual) || !Evaluate(Eps,Locked,nullptr,Plus) ||
			!Evaluate(-Eps,Locked,nullptr,Minus) || !Slice.Flow.Action(Direction,Input,Next)) return false;
		Slice.Drift(Direction,Next);
		Carry.Init(0.,4);DU.Init(0.,Input.Num());
		double Error=0.,Dot=0.;
		for (int I=0;I<4;++I)
		{
			Error=FMath::Max(Error,FMath::Abs((Plus[I]-Minus[I])/(2.*Eps)-Next[I]));
			Dot+=Next[I]*Seed[I];
		}
		Slice.Transpose(Seed,Carry);
		if (!Slice.Flow.Pullback(Seed,DV,DU)) return false;
		for (int I=0;I<4;++I) Dot-=(DV[I]+Carry[I])*Direction[I];
		for (int I=0;I<Input.Num();++I) Dot-=DU[I]*Input[I];
		AddInfo(FString::Printf(TEXT("locked=%d finite=%.5g transpose=%.5g"),int(Locked),Error,Dot));
		TestTrue(TEXT("frozen smooth branch"),Error<1.e-8 && FMath::Abs(Dot)<1.e-12);
	}
	// A collision with a moving stop. The material arrives at
	// time zero in the differential chart, but earlier/later when centred
	// differences are evaluated. The trajectory is compared at fixed final
	// time, not at the partly shifted time of impact.
	{
		FModel Track;
		const int Link=Track.AddLink(-1,FTransform::Identity);
		Track.AddAxis(Link,true,0);
		auto& B=Track.Bodies.AddDefaulted_GetRef();
		B.Bone=Link;B.Mass=2.;B.Inertia.Diagonal=FVector(.1);
		Track.Finalize();
		FState Origin;Origin.Reset(1);Origin.V[0]=-2.;
		TArray<FLoad> Loads;Loads.SetNum(1);
		TArray<FRow> Contacts;
		FStep Local;
		Local.Kinematics(Track,Origin);
		if (!Local.Factor(Track,Origin,H,Loads,Contacts)) return false;
		FCoupledControl Drive;
		if (!Drive.Prepare(Track,Origin,Local,H,Contacts,{})) return false;
		constexpr double Stop=.3,E=.35,Incoming=-2.;
		const double Change=(1.+E)*(Stop-Incoming);
		auto& Contact=Contacts.AddDefaulted_GetRef();
		Contact.Category=FRow::ECategory::Contact;
		Contact.Add(0,1.);
		Contact.Response.Add(.5);Contact.Effective=.5;
		Contact.Impact=Contact.Impulse=Change*B.Mass;
		Contact.BoundarySpeed=Stop;
		Local.Predicted={Incoming+Change};
		auto Sample=[&](double T)
		{
			double V=Incoming+T*.2,X=T*.013;
			const double At=-X/(V-Stop);
			const double Bounce=Stop-E*(V-Stop);
			return FVector(Bounce,Stop*At+Bounce*(H-At),0.);
		};
		FWindowSlice Slice;
		if (!Slice.Build(Drive,Contacts,{},0.)) return false;
		TArray<double> DX={.2,.013},Out;
		if (!Slice.Flow.Action(DX,{},Out)) return false;
		Slice.Drift(DX,Out);
		const auto Finite=(Sample(1.e-5)-Sample(-1.e-5))/.00002;
		const double Difference=(FVector(Out[0],Out[1],0.)-Finite).Size();
		AddInfo(FString::Printf(TEXT("single moving impact derivative %.6g"),Difference));
		TestTrue(TEXT("single moving impact"),!Slice.Flow.Timing.IsEmpty() && Difference<1.e-8);
		// Tangent incidence and co-timed roots must request real probes
		// rather than silently selecting the last row in traversal order.
		Contact.BoundarySpeed=Incoming;
		FWindowSlice Grazing;
		if (!Grazing.Build(Drive,Contacts,{},0.)) return false;
		TestTrue(TEXT("grazing replay"),Grazing.BranchProbe && Grazing.Flow.Timing.IsEmpty());
		Contact.BoundarySpeed=Stop;
		const FRow Other=Contact;
		Contacts.Add(Other);
		FWindowSlice Crossing;
		if (!Crossing.Build(Drive,Contacts,{},0.)) return false;
		TestTrue(TEXT("multiple roots need replay"),Crossing.BranchProbe && Crossing.Flow.Timing.IsEmpty());
	}
	{
		// Two drives competing for two future rows with a transported
		// reference. The free third command must remain unused.
		FWindowFit Fit;
		Fit.BestControl.End=.3;
		Fit.BestControl.Partition({},3);
		auto Make=[&](const FCommandWindow& Commands,FWindowMeasure& Value)
		{
			Value.Tape=MakeShared<FWindowTape>();
			auto& Tape=*Value.Tape;
			auto& S=Tape.Samples.AddDefaulted_GetRef();
			S.Flow.N=2;
			S.H=.1;
			S.Flow.Command={3,4};
			const TArray<double> A={.4,-.3,.1,.2};
			S.Flow.Input.From(A,2);
			TArray<double> X={0.,0.},Y;
			if (!S.Flow.Action(X,Commands.Values,Y)) return false;
			S.Drift(X,Y);
			auto& T=Tape.Samples.AddDefaulted_GetRef();T.Flow.N=2;
			for (int K=0;K<2;++K)
			{
				auto& Row=T.Anchor.AddDefaulted_GetRef();
				Row.J.Add({K,1.});Row.Weight=1.;
				Row.Value=Y[K]-(K?.024:.031);
				++Value.Entries;
				Value.EntryNorm+=Row.Value*Row.Value;
				Value.PeakEntry=FMath::Max(Value.PeakEntry,FMath::Abs(Row.Value));
			}
			Tape.MaxRank=2;
			return true;
		};
		if (!Make(Fit.BestControl,Fit.Before)) return false;
		Fit.Improve(Make,[]{});
		AddInfo(FString::Printf(TEXT("competing anchor residual=%.6g probes=%d"),Fit.Best.PeakEntry,Fit.Probes));
		TestTrue(TEXT("incoming recovered on authorized columns"),
			Fit.Best.EntryNorm<=FMath::Square(FMotionResolution::EntryPosition) && Fit.Kept>0 && Fit.BestControl.Values[5]==0.);
	}
	return true;
}
}
#endif
