#include "Domains/Animation/BoneAuthoring/Drive/UeAgentJointEffort.h"
#include "Domains/Animation/BoneAuthoring/Drive/UeAgentIntentSurface.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Central differences perturb the actual generalized coordinates. Rebuild
// FK without using the observed columns. At an active feature use the same
// material points, normal and slip branch, as in the virtual work identity.
static void AuditMeasurement(const FIntent& Goal,const FSurfaceReading& Sense,const FTransform& Site,
	const FTransform& Ref,uint8 Mask,TArrayView<FDrive::FColumn> Cols,FObserved& Out)
{
	using namespace Input;
	const auto& Scene=*Goal.Scene;
	const auto& Model=Scene.Model;
	const auto& Spec=*Goal.Measure.Physical;
	const auto Kind=Spec.Kind;
	const auto R=Ref.GetRotation();
	const FVector N=(R.UnrotateVector(Sense.P.Position-Sense.Q.Position)-Goal.Point).GetSafeNormal(1.e-30);
	const FVector Axis=Site.GetRotation().RotateVector(Spec.Axis);
	const FVector Toward=(Sense.Q.Position+R.RotateVector(Goal.Point)-Sense.P.Position).GetSafeNormal(1.e-30);
	auto Project=[&](FVector W){ return W-Axis*(Axis|W); };
	TArray<double> Rate;
	Rate.Init(0.,Model.Axes.Num());
	FState Trial;
	FStep Frame;
	auto Value=[&](double H) -> FVector
	{
		Trial=Scene.State;
		FStep::Drift(Model,Trial,Rate,H);
		if (Kind==EPhysicalKind::LocalAxis) return FVector(Trial.Q[Goal.Port->Axis],0.,0.);
		Frame.Kinematics(Model,Trial,FStep::EKinematics::Pose);
		const auto A=(Goal.Anchor*Frame.World[Goal.Node]).GetRotation();
		const auto B=Goal.Reference>=0?(Goal.RelativeTo*Frame.World[Goal.Reference]).GetRotation():R;
		if (Kind==EPhysicalKind::Torque) return (A*Site.GetRotation().Inverse()).ToRotationVector();
		if (Kind==EPhysicalKind::RelativeSpin)
			return (B.Inverse()*A*Site.GetRotation().Inverse()*R).ToRotationVector();
		const FVector P=Sense.P.AtPose(Frame.World);
		if (Spec.Effort()) return P;
		const FVector Q=Sense.Q.AtPose(Frame.World);
		if (Spec.Gap()) return FVector((P-Q)|Sense.Normal,0.,0.);
		if (Kind==EPhysicalKind::Aim)
		{
			const FVector Next=(Q+B.RotateVector(Goal.Point)-P).GetSafeNormal(1.e-30);
			return Project((Axis^A.RotateVector(Spec.Axis))-(Toward^Next));
		}
		const FVector X=B.UnrotateVector(P-Q);
		return Kind==EPhysicalKind::Inside && Spec.Radius>0. ? (N|X)*N : X;
	};
	constexpr double H=1.e-6;
	for (auto& C:Cols)
	{
		Rate[C.Axis]=1.;
		const FVector Forward=Value(H),Back=Value(-H);
		Rate[C.Axis]=0.;
		C.Numeric=(Forward-Back)/(2.*H);
		for (int K=0;K<3;++K) if (!(Mask&(1<<K))) C.Numeric[K]=0.;
		Out.DifferentialError=FMath::Max(Out.DifferentialError,(C.Numeric-C.J).Size());
	}
}

FObserved FDrive::Measure(const FIntent& Goal)
{
	using namespace Input;
	FObserved Out;
	const auto& Spec=*Goal.Measure.Physical;
	const auto& Where=*Goal.Port;
	const auto& Scene=*Goal.Scene;
	const auto& Model=Scene.Model;
	const auto& Frame=Scene.Step;
	const auto& State=Scene.State;
	const auto Port=PortByGroup.FindChecked(Goal.Group);
	const auto& Access=Ports[Port];
	const bool Internal=Goal.Reference!=INDEX_NONE;
	const FTransform Site=Goal.Anchor*Frame.World[Goal.Node];
	const FTransform Ref=Internal ? Goal.RelativeTo*Frame.World[Goal.Reference] : Goal.RelativeTo;
	const auto& V=Frame.Velocity[Goal.Node];
	const auto& R=Internal ? Frame.Velocity[Goal.Reference] : Goal.ReferenceVelocity;
	const auto B=Ref.GetRotation();
	const auto Kind=Spec.Kind;
	auto Missing=[&](){Out.Missing=true;return Out;};
	if (Kind==EPhysicalKind::MotorFraction)
	{
		const double Effort=FMath::Clamp(Goal.Point.X,-1.,1.)*Goal.Weight;
		if (Effort!=0.) Fractions.Add({Where.Motor,Effort});
		Out.Columns=1;
		Out.Force=Effort;
		return Out;
	}
	TArray<FColumn,TInlineAllocator<24>> Cols;
	uint8 Mask=Goal.Mask;
	bool Angular=Kind==EPhysicalKind::Aim || Kind==EPhysicalKind::RelativeSpin || Kind==EPhysicalKind::Torque;
	bool Side=false;
	auto Add=[&](int J,FVector D)
	{
		const bool Allowed=(!Side || !Goal.Group.IsEmpty()) && Access.GainSource[J]>=0;
		for (auto& C:Cols) if (C.Axis==J)
		{
			C.J+=D;
			C.Authorized|=Allowed;
			return;
		}
		Cols.Add({J,D,D,Allowed});
	};
	auto Spin=[&](int Node,auto Fn)
	{
		if (Node>=0) for (int J:Model.Links[Node].Path) Add(J,Fn(Frame.Columns[J].Angular));
		if (Node>=0) Frame.DependentColumns(Model,Node,[&](int I,const FTwist& Axis,double Gain){ Add(I,Fn(Axis.Angular*Gain)); });
	};
	FVector Load(0.);
	FVector TargetRate=Goal.Rate;
	FSurfaceReading Sense;
	Sense.P.Capture=Sense.Q.Capture=Goal.Check;
	if (Kind==EPhysicalKind::LocalAxis)
	{
		const int J=Where.Axis;
		if (J<0) return Missing();
		Angular=!Spec.Linear;
		Out.Error.X=Goal.Point.X-State.Q[J];
		const auto& Link=Model.Links[Model.Axes[J].Node];
		double Speed=0.;
		if (Link.Tangent && Angular)
		{
			// Q is log(R); the independent rate is a tangent vector.
			FVector Q(0.);
			for (int K:Link.Axes) if (!Model.Axes[K].Slide) Q[Model.Axes[K].Dimension]=State.Q[K];
			const double T=Q.Size(),U=T<1.e-4?1./12.+T*T/720.:(1.-.5*T/FMath::Tan(.5*T))/(T*T);
			for (int K:Link.Axes) if (!Model.Axes[K].Slide)
			{
				FVector E(0.);E[Model.Axes[K].Dimension]=1.;
				const double D=(E-.5*(Q^E)+U*(Q^(Q^E)))[Model.Axes[J].Dimension];
				Add(K,{D,0.,0.}); Speed+=D*State.V[K];
			}
		}
		else {Add(J,FVector::XAxisVector);Speed=State.V[J];}
		Out.SpeedError.X=Goal.Rate.X-Speed;
		Out.Reading.X=State.Q[J];
		Out.HasReading=true;
	}
	else if (Kind==EPhysicalKind::RelativeSpin)
	{
		Out.SpeedError=Goal.Point-B.UnrotateVector(V.Angular-R.Angular);
		Out.Reading=FVector4d(Goal.Point-Out.SpeedError,0.);
		Out.HasReading=true;
		Spin(Goal.Node,[&](FVector X){return B.UnrotateVector(X);});
		Side=true;Spin(Goal.Reference,[&](FVector X){return -B.UnrotateVector(X);});
	}
	else
	{
		auto& P=Sense.P;auto& Q=Sense.Q;
		if (Spec.Gap() || Spec.Basis==ELoadBasis::Surface)
		{
			if (!Sense.Measure(Scene,Where,Site)) return Missing();
			Out.SurfaceGap=Sense.Gap;Out.HasGap=true;
			if (Spec.Gap()) {Out.Reading.X=Sense.Gap;Out.HasReading=true;}
		}
		else
		{
			if (Where.From.Region)
			{
				if (!P.Center(Scene,Where.From,Spec.Effort())) return Missing();
			}
			else P.Add(Scene,Goal.Node,Site.GetTranslation(),1.);
			if (Where.To.Region)
			{
				if (!Q.Center(Scene,Where.To,false)) return Missing();
			}
			else if (Internal) Q.Add(Scene,Goal.Reference,Ref.GetTranslation(),1.);
			else { Q.Position=Ref.GetTranslation();Q.Velocity=R.At(Q.Position); }
		}
		Out.AppliedAt=P.Position;
		if (Spec.Gap())
		{
			const auto N=Sense.Normal;
			Out.Error.X=(Sense.Signed?Goal.Point.X:FMath::Max(0.,Goal.Point.X))-Sense.Gap;
			Out.SpeedError.X=Goal.Rate.X-((P.Velocity-Q.Velocity)|N);
			for (const auto& T:P.Columns) Add(T.Axis,{T.J|N,0.,0.});
			Side=true;
			for (const auto& T:Q.Columns) Add(T.Axis,{-(T.J|N),0.,0.});
		}
		else if (Kind==EPhysicalKind::Aim)
		{
			const auto Offset=B.RotateVector(Goal.Point);
			const auto D=Q.Position+Offset-P.Position;
			const double L=D.Size();
			if (L<1.e-12) return Missing();
			const auto U=D/L,A=Site.GetRotation().RotateVector(Spec.Axis);
			Out.Reading=FVector4d(B.UnrotateVector(A),0.);
			Out.HasReading=true;
			const auto SideAxis=A^U;
			const double Cos=A|U,Sin=SideAxis.Size();
			if (Sin>1.e-10) Out.Error=SideAxis*(FMath::Atan2(Sin,Cos)/Sin);
			else if (Cos<0.)
			{
				FVector Tangent=Site.GetRotation().GetAxisX();
				Tangent-=A*(A|Tangent);
				if (!Tangent.Normalize()) return Missing();
				Out.Error=Tangent*UE_DOUBLE_PI;
			}
			auto ProjectAim=[&](FVector W){return W-A*(A|W);};
			auto Change=[&](FVector W){return ProjectAim(U^W)/L;};
			Out.SpeedError=Change(Q.Velocity+(R.Angular^Offset)+B.RotateVector(Goal.Rate)-P.Velocity)-ProjectAim(V.Angular);
			TargetRate=Change(B.RotateVector(Goal.Rate));
			Spin(Goal.Node,ProjectAim);
			for (const auto& T:P.Columns) Add(T.Axis,Change(T.J));
			Side=true;
			for (const auto& T:Q.Columns) Add(T.Axis,-Change(T.J));
			Spin(Goal.Reference,[&](FVector W){return -Change(W^Offset);});
		}
		else if (Spec.Effort())
		{
			FVector Force=Goal.Point;
			for (int K=0;K<3;++K) if (!(Mask&(1<<K))) Force[K]=0.;
			Mask=7;
			if (Spec.Basis==ELoadBasis::Surface)
			{
				const FVector N=Sense.Normal;
				FVector T=Site.GetRotation().GetAxisX();T-=N*(T|N);
				if (!T.Normalize()) {T=Site.GetRotation().GetAxisY();T-=N*(T|N);if(!T.Normalize()) return Missing();}
				Load=T*Force.X+(N^T)*Force.Y+N*Force.Z;
			}
			else Load=(Spec.Basis==ELoadBasis::Site?Site.GetRotation():B).RotateVector(Force);
			if (Angular) Spin(Goal.Node,[](FVector W){return W;});
			else for (const auto& T:P.Columns) Add(T.Axis,T.J);
		}
		else
		{
			const auto D=P.Position-Q.Position;
			const auto X=B.UnrotateVector(D);
			const auto Rate=B.UnrotateVector(P.Velocity-Q.Velocity-(R.Angular^D));
			Out.Reading=FVector4d(Kind==EPhysicalKind::RelativeVelocity?Rate:X,0.);
			Out.HasReading=true;
			if (Kind==EPhysicalKind::RelativeVelocity) Out.SpeedError=Goal.Point-Rate;
			else {Out.Error=Goal.Point-X;Out.SpeedError=Goal.Rate-Rate;}
			for (const auto& T:P.Columns) Add(T.Axis,B.UnrotateVector(T.J));
			Side=true;
			for (const auto& T:Q.Columns) Add(T.Axis,-B.UnrotateVector(T.J));
			Spin(Goal.Reference,[&](FVector W){return -B.UnrotateVector(W^D);});
			if (Kind==EPhysicalKind::Inside)
			{
				const auto Excess=-Out.Error;
				if (Spec.Radius>0.)
				{
					const auto N=Excess.GetSafeNormal(1.e-30);
					const double Error=Spec.Radius-Excess.Size(),Speed=N|Out.SpeedError;
					if (Error>1.e-12 || (Error>=0. && Speed>=0.)) Mask=0;
					Out.Error=FMath::Min(Error,0.)*N;
					Out.SpeedError=Speed*N;
					TargetRate=N*(N|TargetRate);
					for (auto& T:Cols) T.J=(T.J|N)*N;
				}
				else for (int K=0;K<3;++K)
				{
					Out.Error[K]=FMath::Clamp(Excess[K],Spec.Min[K],Spec.Max[K])-Excess[K];
					if (Out.Error[K]==0. && !(Excess[K]==Spec.Max[K] && Out.SpeedError[K]<0.) &&
						!(Excess[K]==Spec.Min[K] && Out.SpeedError[K]>0.)) Mask&=~(1<<K);
				}
				if (!Mask) {Out.SatisfiedBand=true;Out.Error=Out.SpeedError=FVector::ZeroVector;return Out;}
			}
		}
	}
	for (int K=0;K<3;++K) if (!(Mask&(1<<K))) {Out.Error[K]=0.;Out.SpeedError[K]=0.;}
	for (auto& C:Cols)
	{
		for (int K=0;K<3;++K) if (!(Mask&(1<<K))) C.J[K]=0.;
	}
	if (Goal.Check) AuditMeasurement(Goal,Sense,Site,Ref,Mask,Cols,Out);
	for (auto& C:Cols)
	{
		if (Goal.Sensitivity && !C.J.IsNearlyZero(1.e-14)) Goal.Sensitivity->Emplace(C.Axis,C.J);
		if (!C.Authorized || C.J.IsNearlyZero(1.e-14)) continue;
		Out.Lever=FMath::Max(Out.Lever,C.J.Size());++Out.Columns;
		if (Spec.Effort())
		{
			const double W=Goal.Weight*(Load|C.J);
			if (Goal.Check) Out.WorkError=FMath::Max(Out.WorkError,FMath::Abs(Goal.Weight*(Load|C.Numeric)-W));
			Request[C.Axis]+=W;
			Ports[Port].Request[C.Axis]+=W;
			Out.Net+=W;
		}
	}
	if (Spec.Effort())
	{
		Out.Force=Load.Size()*Goal.Weight;
		Project(Port,Model,Frame,Cols,Goal.Weight,Angular,Load,FVector::ZeroVector,nullptr,false,false,FVector::ZeroVector,true);
	}
	else if (Project(Port,Model,Frame,Cols,Goal.Weight,Angular,Out.Error,Out.SpeedError,Goal.Check?&Out:nullptr,
		Spec.OnlySpeed(),false,TargetRate-Out.SpeedError,false,
		Kind==EPhysicalKind::LocalAxis?nullptr:TaskResponse.Find(Angular)) &&
		Kind!=EPhysicalKind::LocalAxis && Kind!=EPhysicalKind::Aim && !Spec.Gap())
		Signals.Last().ObservationFrame=B;
	return Out;
}
} // namespace UE::UAI::BoneAuthoring::Dynamics
