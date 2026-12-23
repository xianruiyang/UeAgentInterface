#include "Domains/Animation/BoneAuthoring/Drive/UeAgentJointEffort.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
void FDrive::Bind(const FDefinition& Def,TConstArrayView<int32> Map,int32 Size)
{
	TaskResponse=Def.TaskResponse;
	Motors=Def.Actuators;
	TArray<int32> All;
	TMap<FString,TArray<int32>> Permissions;
	for (int I=0;I<Motors.Num();++I)
	{
		auto& Motor=Motors[I];
		for (auto& Gear:Motor.Gears) Gear.Coordinate=Map[Gear.Coordinate];
		All.Add(I);
		Permissions.FindOrAdd(Motor.Group).Add(I);
	}
	Ports.AddDefaulted_GetRef().Prepare(All,Motors,Size);
	PortByGroup.Add(FString(),0);
	for (const auto& Set:Permissions)
	{
		// Redistribution partitions are disjoint even if one has no name.
		const int P=Ports.AddDefaulted();
		Ports[P].Prepare(Set.Value,Motors,Size);
		if (!Set.Key.IsEmpty()) PortByGroup.Add(Set.Key,P);
	}
	HoldPort.Init(0,Size);
	for (int I=0;I<Map.Num();++I)
		if (const auto* P=PortByGroup.Find(Def.Coordinates[I].Group)) HoldPort[Map[I]]=*P;
	Request.SetNumZeroed(Size);
	Output.SetNumZeroed(Size);
	Usage.SetNumZeroed(Motors.Num());
	Low.SetNumZeroed(Motors.Num());
	High.SetNumZeroed(Motors.Num());
	RequestedMotor.SetNumZeroed(Motors.Num());
	Actual.SetNumZeroed(Motors.Num());
	Begin();
}

void FDrive::Begin(double H)
{
	Duration=H;
	Signals.Reset();
	Trial.Reset();
	Observations.Reset();
	Modulation.Init(1.,Request.Num());
	Fractions.Reset();
	Request.Init(0.,Request.Num());
	Output.Init(0.,Output.Num());
	RequestedMotor.Init(0.,Motors.Num());
	for (int M=0;M<Motors.Num();++M) Usage[M]=Motors[M].Profile.Usage;
	for (auto& Port:Ports) Port.Request.Init(0.,Request.Num());
}

// Preserve every kinematic column. Only the transpose that produces
// a motor request is permission-filtered. In particular a moving reference
// can change the observation even with no authorized motor on that side.
bool FDrive::Project(int P,const FModel& Model,const FStep& Frame,TConstArrayView<FColumn> Columns,
	double Weight,bool Angular,const FVector& Error,const FVector& Rate,FObserved* Check,bool SpeedOnly,
	bool RotationLogError,FVector ActualSpeed,bool EffortOnly,const FTaskResponse::FGains* Common)
{
	if (Weight<=0. || Columns.IsEmpty()) return false;
	auto& Port=Ports[P];
	const int Start=Observations.Num();
	bool HasRequest=false;
	for (auto C:Columns)
	{
		if (C.J.IsNearlyZero(1.e-14)) continue;
		C.Authorized=C.Authorized && !Port.Projection[C.Axis].IsEmpty();
		Observations.Add(C);
		if (!C.Authorized) continue;
		HasRequest=true;
		if (EffortOnly) continue;
		const auto& G=Motors[Port.GainSource[C.Axis]].Profile;
		// The nominal effort is for diagnostics and the optional trajectory
		// envelope. Only the coupled, implicit request reaches the step.
		const double K=Common?Common->K:G.K,D=Common?Common->D:G.D;
		const FVector W=Weight*((SpeedOnly?0.:K)*Error+D*Rate);
		const double Torque=C.J|W;
		Request[C.Axis]+=Torque;
		if (Check)
		{
			Check->Net+=Torque;
			Check->WorkError=FMath::Max(Check->WorkError,FMath::Abs((C.Numeric|W)-Torque));
		}
	}
	if (!HasRequest) { Observations.SetNum(Start,EAllowShrinking::No);return false; }
	auto& Task=Signals.AddDefaulted_GetRef();
	Task.First=Start;Task.Last=Observations.Num();Task.Port=P;
	Task.Angular=Angular;Task.Log=RotationLogError;
	Task.RateOnly=SpeedOnly;Task.EffortOnly=EffortOnly;
	Task.Error=Error;Task.Rate=Rate;Task.Speed=ActualSpeed;Task.Weight=Weight;
	// Copy values: the prepared signal can outlive this observation.
	if (Common) {Task.Common=true;Task.Auto=Common->Automatic;Task.Stiffness=Common->K;Task.Damping=Common->D;}
	return true;
}

void FDrive::Posture(int P,TConstArrayView<FColumn> Terms,double Position,double Rate,double K,double D,double Compensation)
{
	if (Terms.IsEmpty() || (K==0. && D==0. && Compensation==0.)) return;
	auto& Task=Signals.AddDefaulted_GetRef();
	Task.First=Observations.Num();
	Observations.Append(Terms.GetData(),Terms.Num());
	Task.Last=Observations.Num();Task.Port=P;
	Task.Secondary=true;
	Task.Stiffness=K;Task.Damping=D;Task.Supply=Compensation;
	Task.Error.X=Position;
	Task.Rate.X=Rate; // desired joint velocity, not a velocity increment
}

const FCapacity* FDrive::HoldGains(int32 Axis) const
{
	const int Id=Ports[HoldPort[Axis]].GainSource[Axis];
	return Id==INDEX_NONE ? nullptr : &Motors[Id].Profile;
}
FObserved FDrive::Observe(const FIntent& Goal,const FModel& Model,const FStep& Frame)
{
	using namespace Input;
	if (const auto* A=Goal.Measure.Physical.Get(); A && (A->Kind!=EPhysicalKind::Transform ||
		((!A->Region.IsEmpty()||!A->OtherRegion.IsEmpty()) && !Goal.Angular))) return Measure(Goal);
	const FTransform Site=Goal.Anchor*Frame.World[Goal.Node];
	const bool Internal=Goal.Reference!=INDEX_NONE;
	const FTransform Ref=Internal ? Goal.RelativeTo*Frame.World[Goal.Reference] : Goal.RelativeTo;
	const auto& V=Frame.Velocity[Goal.Node];
	const auto& R=Internal ? Frame.Velocity[Goal.Reference] : Goal.ReferenceVelocity;
	const FQuat Basis=Ref.GetRotation();
	const FVector P=Site.GetTranslation();
	FObserved Result;
	const auto& Spec=Goal.Measure;
	FVector Local(0.);
	FVector4d Reading(0.,0.,0.,0.);
	if (!Goal.Angular)
	{
		if (Relation::Observe(Spec,Site,Ref,Reading,&Local)) {Result.Missing=true;return Result;}
		Result.Reading=Reading;
		Result.HasReading=true;
		// A goal band has no velocity servo in its interior.
		if (Relation::InRange(Spec,Reading.X)) {Result.SatisfiedBand=true;return Result;}
	}
	else
	{
		const auto Q=Basis.Inverse()*Site.GetRotation();
		Result.Reading=FVector4d(Q.X,Q.Y,Q.Z,Q.W);
		Result.HasReading=true;
	}
	const FVector Unit(Reading);
	auto Differential=[&](const FTwist& T)
	{
		const FVector Spin=Basis.UnrotateVector(T.Angular);
		return Goal.Angular ? Spin : Relation::Differential(Spec,Local,Unit,Basis.UnrotateVector(T.At(P)),Spin);
	};
	// T.At(P) includes the lever arm even when the reference rotates about a
	// different point. This is the time derivative in the moving reference.
	FTwist Relative=V;
	Relative.Add(R,-1.);
	Result.Error=Goal.Angular ? RotationLog(Goal.Direction*Site.GetRotation().Inverse()*Basis)
		: -Relation::Residual(Spec,Reading,FVector4d(Goal.Point,0.));
	Result.SpeedError=(Relation::Band(Spec) ? FVector::ZeroVector : Goal.Rate)-Differential(Relative);
	for (int Axis=0; Axis<3; ++Axis) if (!(Goal.Mask&(1<<Axis)))
	{
		Result.Error[Axis]=0.;
		Result.SpeedError[Axis]=0.;
	}
	const int PortIndex=PortByGroup.FindChecked(Goal.Group);
	const auto& Port=Ports[PortIndex];
	TArray<FColumn,TInlineAllocator<24>> Columns;
	auto Add=[&](int J,const FTwist& S,double Sign)
	{
		const bool Authorized=Port.GainSource[J]!=INDEX_NONE && (Sign>0. || !Goal.Group.IsEmpty());
		FVector Column=Differential(S)*Sign;
		for (int K=0;K<3;++K) if (!(Goal.Mask&(1<<K))) Column[K]=0.;
		Result.Lever=FMath::Max(Result.Lever,Column.Size());
		if (Column.IsNearlyZero(1.e-13)) return;
		auto& Item=Columns.AddDefaulted_GetRef();
		Item.Axis=J;
		Item.J=Column;
		Item.Authorized=Authorized;
		if (Authorized) ++Result.Columns;
		if (Goal.Sensitivity) Goal.Sensitivity->Emplace(J,Column);
		if (Goal.Check)
		{
			// Independent directional derivative on the measured point frame.
			const double H=1.e-6/FMath::Max(1.,Column.Size());
			auto Moved=[&](double E)
			{
				const FQuat Change=ExpRotation(S.Angular*(Sign*E));
				const FTransform Perturbed((Change*Site.GetRotation()).GetNormalized(),P+S.At(P)*(Sign*E),Site.GetScale3D());
				if (Goal.Angular) return Basis.UnrotateVector(RotationLog(Perturbed.GetRotation()*Site.GetRotation().Inverse()));
				FVector4d Observed;
				if (Relation::Observe(Spec,Perturbed,Ref,Observed)) return FVector(Reading);
				return FVector(Observed);
			};
			FVector Numeric=(Moved(H)-Moved(-H))/(2.*H);
			for (int K=0;K<3;++K) if (!(Goal.Mask&(1<<K))) Numeric[K]=0.;
			Result.DifferentialError=FMath::Max(Result.DifferentialError,(Numeric-Column).Size());
			Item.Numeric=Numeric;
		}
	};
	Frame.RelativeColumns(Model,Goal.Node,Internal?Goal.Reference:INDEX_NONE,Add);
	// Parent-local transforms retain the joint's calibrated servo.
	// Screen projection has no physical-length or rotation units.
	const bool ParentLocal=Internal && Model.Links[Goal.Node].Parent==Goal.Reference;
	const auto* Common=ParentLocal || Spec.Mode==EGoalMode::CameraProjection ? nullptr :
		TaskResponse.Find(Goal.Angular || Spec.Mode==EGoalMode::Direction);
	if (Project(PortIndex,Model,Frame,Columns,Goal.Weight,Goal.Angular,Result.Error,Result.SpeedError,Goal.Check?&Result:nullptr,false,Goal.Angular,Differential(Relative),false,Common) &&
		(Goal.Angular || (Spec.Mode!=EGoalMode::Distance && Spec.Mode!=EGoalMode::AxisRange &&
			Spec.Mode!=EGoalMode::CameraProjection))) Signals.Last().ObservationFrame=Basis;
	return Result;
}
}
