#include "DomainAdapters/Sequence/UeAgentSequenceMotion.h"
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentMotionMath.h"
#include "IUeAgentSequenceMotionModel.h"
#include "DomainAdapters/Sequence/UeAgentSequenceMotionRegistry.h"
#include "Features/IModularFeatures.h"
#include "Rigs/RigHierarchy.h"
#include "Rigs/FKControlRig.h"
#include "Algo/BinarySearch.h"
#include <cmath>

namespace UE::UAI::DomainAdapters::Sequence::Animation
{
FObject Object(const FObject& Parent,const TCHAR* Name)
{
	const FObject* Child=nullptr;
	return Parent && Parent->TryGetObjectField(Name,Child) ? *Child : nullptr;
}
FVector Vector(const FValue& Value)
{
	FVector V=FVector::ZeroVector;
	if (Value->Type==EJson::Number) V.X=Value->AsNumber();
	else for (int32 I=0; I<FMath::Min(3,Value->AsArray().Num()); ++I) V[I]=Value->AsArray()[I]->AsNumber();
	return V;
}
FValue Array(const FVector& Value,int32 Axes)
{
	if (Axes==1) return MakeShared<FJsonValueNumber>(Value.X);
	TArray<FValue> A;
	for (int32 I=0; I<Axes; ++I) A.Add(MakeShared<FJsonValueNumber>(Value[I]));
	return MakeShared<FJsonValueArray>(MoveTemp(A));
}
FName NativeFKBone(const UControlRig& Rig,FName Control)
{
	if (Rig.GetClass()!=UFKControlRig::StaticClass()) return NAME_None;
	const auto& FK=static_cast<const UFKControlRig&>(Rig);
	const auto* Hierarchy=FK.GetHierarchy();
	const int32 ControlIndex=Hierarchy->GetIndex(FRigElementKey(Control,ERigElementType::Control));
	if (ControlIndex==INDEX_NONE || !FK.GetControlActive(ControlIndex)) return NAME_None;
	// This is the exact relation used by UFKControlRig::Execute_Internal.
	for (const auto* Bone:Hierarchy->GetBones())
		if (UFKControlRig::GetControlName(Bone->GetFName(),ERigElementType::Bone)==Control) return Bone->GetFName();
	return NAME_None;
}
FVector RotationVectorRadians(const FQuat& Relative)
{
	const FQuat Q=Relative.W<0. ? Relative*-1. : Relative;
	const FVector Imaginary(Q.X,Q.Y,Q.Z);
	const double Length=Imaginary.Size();
	return Length>1.e-14 ? Imaginary*(2.*FMath::Atan2(Length,Q.W)/Length) : 2.*Imaginary;
}
FObject ConstraintEvidence(const TCHAR* Classification,const FString& Control,const FString& Reference,
	FFrameNumber First,FFrameNumber Last,const FString& Unit,const FValue& Expected,const FValue& Actual)
{
	auto Detail=MakeShared<FJsonObject>();
	Detail->SetStringField(TEXT("classification"),Classification);
	Detail->SetStringField(TEXT("control"),Control);
	Detail->SetStringField(TEXT("reference"),Reference);
	Detail->SetStringField(TEXT("unit"),Unit);
	auto Window=MakeShared<FJsonObject>();
	Window->SetStringField(TEXT("first_tick"),LexToString(First.Value));
	Window->SetStringField(TEXT("last_tick"),LexToString(Last.Value));
	Detail->SetObjectField(TEXT("window"),Window);
	if (Expected) Detail->SetField(TEXT("expected"),Expected);
	if (Actual) Detail->SetField(TEXT("actual"),Actual);
	return Detail;
}
FObject ControlLimits(const FRigControlElement& Control,const FString& Component,int32 Axes)
{
	auto O=MakeShared<FJsonObject>(); TArray<FValue> Constraints;
	const auto& S=Control.Settings;
	auto Values=[&](const FRigControlValue& V)
	{
		if (Axes==1) return FVector(V.Get<float>(),0.,0.);
		if (S.ControlType==ERigControlType::Vector2D || S.ControlType==ERigControlType::Rotator) return FVector(V.Get<FVector3f>());
		if (S.ControlType==ERigControlType::EulerTransform && Component==TEXT("rotation"))
		{
			const auto& E=V.GetRef<FRigControlValue::FEulerTransform_Float>();
			return FVector(E.RotationRoll,E.RotationPitch,E.RotationYaw);
		}
		const auto T=V.GetAsTransform(S.ControlType,S.PrimaryAxis);
		return Component==TEXT("rotation") ? T.GetRotation().Euler() : Component==TEXT("scale") ? T.GetScale3D() : T.GetTranslation();
	};
	const bool Transform=S.ControlType==ERigControlType::Transform || S.ControlType==ERigControlType::TransformNoScale || S.ControlType==ERigControlType::EulerTransform;
	const FVector Min=Values(S.MinimumValue),Max=Values(S.MaximumValue);
	for (int32 I=0;I<Axes;++I)
	{
		auto L=MakeShared<FJsonObject>();
		const int32 NativeAxis=Transform && Component==TEXT("rotation") ? 3+(I+2)%3 : Transform && Component==TEXT("scale") ? 6+I : I;
		if (S.LimitEnabled.IsValidIndex(NativeAxis))
		{
			if(S.LimitEnabled[NativeAxis].bMinimum) L->SetNumberField(TEXT("min"),Min[I]);
			if(S.LimitEnabled[NativeAxis].bMaximum) L->SetNumberField(TEXT("max"),Max[I]);
		}
		Constraints.Add(MakeShared<FJsonValueObject>(L));
	}
	O->SetArrayField(TEXT("input_axes"),Constraints);
	O->SetStringField(TEXT("graph_joint_limits"),TEXT("unknown"));
	return O;
}
namespace
{
double Numeric(const FObject& O,const TCHAR* K,double Default)
{
	double Value; return O && O->TryGetNumberField(K,Value) ? Value : Default;
}
FObject Description()
{
	auto D=MakeShared<FJsonObject>();
	D->SetStringField(TEXT("id"),TEXT("theory"));
	D->SetStringField(TEXT("version"),TEXT("2"));
	TArray<FValue> Roles;
	for (const auto* R:{TEXT("path"),TEXT("timing"),TEXT("follow")}) Roles.Add(MakeShared<FJsonValueString>(R));
	D->SetArrayField(TEXT("roles"),Roles);
	D->SetObjectField(TEXT("params"),MakeShared<FJsonObject>());
	return D;
}

double Ease(double U) { return U*U*U*(10.+U*(-15.+6.*U)); }
using BoneAuthoring::Motion::Math::FBetaShape;
using BoneAuthoring::Motion::Math::IntegratedBeta;
FVector Shape(const FObject& Timing,const TCHAR* Name,FVector Default)
{
	const auto S=Timing->TryGetField(Name);
	return S && S->Type==EJson::Array ? Vector(S) : Default;
}
FObject Issue(const TCHAR* IssueField,const FString& Message,const FObject& Evidence)
{
	auto I=MakeShared<FJsonObject>(); I->SetStringField(TEXT("field"),IssueField); I->SetStringField(TEXT("message"),Message);
	I->SetObjectField(TEXT("evidence"),Evidence);
	auto R=MakeShared<FJsonObject>(); R->SetArrayField(TEXT("issues"),{MakeShared<FJsonValueObject>(I)}); return R;
}
FValue Sample(double Tick,const FValue& Value)
{
	auto S=MakeShared<FJsonObject>(); S->SetNumberField(TEXT("tick"),Tick); S->SetField(TEXT("value"),Value);
	return MakeShared<FJsonValueObject>(S);
}
struct FTheoryGeometry
{
	TArray<FVector> Points,Path;
	TArray<double> Arc;
	TArray<int32> KnotIndices;
	FTheoryGeometry(const TArray<FValue>& Knots,bool Rot)
	{
		for (const auto& K:Knots) Points.Add(Vector(K->AsObject()->TryGetField(TEXT("value"))));
		Path.Add(Points[0]); Arc.Add(0.); KnotIndices.Add(0);
		for (int32 J=1;J<Points.Num();++J)
		{
			const FVector A=Points[J-1],B=Points[J];
			const FVector M0=J==1 ? B-A : (B-Points[J-2])*0.5;
			const FVector M1=J+1==Points.Num() ? B-A : (Points[J+1]-A)*0.5;
			for (int32 I=1;I<=32;++I)
			{
				const double U=I/32.;
				const FVector V=Rot ? FQuat::Slerp(FQuat::MakeFromEuler(A),FQuat::MakeFromEuler(B),U).Euler() : FMath::CubicInterp(A,M0,B,M1,U);
				const double Step=Rot ? FMath::RadiansToDegrees(FQuat::MakeFromEuler(Path.Last()).AngularDistance(FQuat::MakeFromEuler(V))) : FVector::Distance(Path.Last(),V);
				Arc.Add(Arc.Last()+Step); Path.Add(V);
			}
			KnotIndices.Add(Path.Num()-1);
		}
	}
	FVector Direction(bool Rotation,bool AtStart) const
	{
		const int32 I=AtStart ? 0 : Path.Num()-2;
		if (!Rotation) return (Path[I+1]-Path[I]).GetSafeNormal();
		FQuat D=FQuat::MakeFromEuler(Path[I+1])*FQuat::MakeFromEuler(Path[I]).Inverse();
		if (D.W<0.) D=D*-1.;
		return FVector(D.X,D.Y,D.Z).GetSafeNormal(1.e-24);
	}
};
using BoneAuthoring::Motion::Math::RotationDerivative;
FObject Theory(const FObject& Request,const FString& Role)
{
	const auto Scope=Object(Request,TEXT("scope")), Intent=Object(Request,TEXT("intent")), Boundary=Object(Request,TEXT("boundary"));
	const auto& Ticks=Scope->GetArrayField(TEXT("ticks"));
	const double First=Scope->GetNumberField(TEXT("first")), Last=Scope->GetNumberField(TEXT("last")), Duration=Last-First;
	const double Rate=Scope->GetNumberField(TEXT("tick_rate")), Seconds=Duration/Rate;
	const int32 Axes=Scope->GetIntegerField(TEXT("axes"));
	auto O=MakeShared<FJsonObject>(); TArray<FValue> Samples;
	if (Role==TEXT("timing"))
	{
		const auto Timing=Object(Intent,TEXT("timing"));
		FString Profile;
		const bool IsBeta=Timing && Timing->TryGetStringField(TEXT("profile"),Profile) && Profile==TEXT("beta");
		double Accel=0.,Brake=0.,Power=0.,Initial=0.,Final=0.,Peak=0.,Distance=0.;
		FVector AS(3.,3.,0.), BS(3.,6.,0.);
		TOptional<FBetaShape> AccelShape, BrakeShape;
		double AccelArea=0.;
		if (IsBeta)
		{
			const double Frames=Seconds*Scope->GetNumberField(TEXT("display_rate"));
			const FString Unit=Scope->GetStringField(TEXT("component"))==TEXT("rotation") ? TEXT("degrees/s") :
				Scope->GetStringField(TEXT("component"))==TEXT("position") ? TEXT("cm/s") : TEXT("units/s");
			auto Conflict=[&](const TCHAR* FieldName,const FString& Message,const FString& ValueUnit,double Required,double Observed)
			{
				return Issue(FieldName,Message,ConstraintEvidence(TEXT("proven_input_conflict"),Scope->GetStringField(TEXT("control")),
					Scope->GetStringField(TEXT("space")),FFrameNumber(static_cast<int32>(First)),FFrameNumber(static_cast<int32>(Last)),ValueUnit,
					MakeShared<FJsonValueNumber>(Required),MakeShared<FJsonValueNumber>(Observed)));
			};
			Accel=Timing->GetNumberField(TEXT("accel_frames"))/Frames;
			Brake=Timing->GetNumberField(TEXT("brake_frames"))/Frames;
			if (Accel+Brake>1.+1.e-9) return Conflict(TEXT("timing"),TEXT("Acceleration and braking exceed the action duration."),TEXT("display_frames"),Frames,(Accel+Brake)*Frames);
			AS=Shape(Timing,TEXT("accel_shape"),AS); BS=Shape(Timing,TEXT("brake_shape"),BS);
			Power=Numeric(Object(Timing,TEXT("brake_shape")),TEXT("exponent"),0.);
			const bool Rot=Scope->GetStringField(TEXT("component"))==TEXT("rotation");
			const FTheoryGeometry G(Intent->GetArrayField(TEXT("knots")),Rot);
			Distance=Numeric(Intent,TEXT("distance"),G.Arc.Last());
			if (Intent->GetBoolField(TEXT("theory_geometry"))) Distance=G.Arc.Last();
			Initial=FMath::Max(0.,FVector::DotProduct(Vector(Boundary->TryGetField(TEXT("start_velocity"))),G.Direction(Rot,true)));
			Final=FMath::Max(0.,FVector::DotProduct(Vector(Boundary->TryGetField(TEXT("end_velocity"))),G.Direction(Rot,false)));
			const double UpArea=AS.Y/(AS.X+AS.Y),DownArea=Power>0. ? 1./(Power+1.) : BS.X/(BS.X+BS.Y);
			AccelShape.Emplace(AS.X,AS.Y);
			if (Power<=0.) BrakeShape.Emplace(BS.X,BS.Y);
			const double Area=Accel*UpArea+1.-Accel-Brake+Brake*DownArea;
			Peak=(Distance/Seconds-Initial*Accel*(1.-UpArea)-Final*Brake*(1.-DownArea))/Area;
			if (Peak+1.e-6<FMath::Max(Initial,Final)) return Conflict(TEXT("timing"),TEXT("The path is too short for these boundary speeds, duration and acceleration/braking intervals."),Unit,FMath::Max(Initial,Final),Peak);
			double Specified;
			if (Timing->TryGetNumberField(TEXT("peak_speed"),Specified) && !FMath::IsNearlyEqual(Peak,Specified,1.e-3*FMath::Max(1.,Peak)))
				return Conflict(TEXT("timing.peak_speed"),FString::Printf(TEXT("The path and duration require %.5g %s. Authored peak %.5g."),Peak,*Unit,Specified),Unit,Peak,Specified);
			AccelArea=Accel*(Initial+(Peak-Initial)*UpArea);
			O->SetNumberField(TEXT("peak_speed"),Peak);
			O->SetNumberField(TEXT("initial_progress_rate"),Distance>0. ? Initial/Distance : 0.);
			O->SetNumberField(TEXT("final_progress_rate"),Distance>0. ? Final/Distance : 0.);
		}
		for (const auto& T:Ticks)
		{
			const double U=(T->AsNumber()-First)/Duration;
			double P=Ease(U);
			if (IsBeta)
			{
				if (U<=Accel) P=Initial*U+(Peak-Initial)*Accel*IntegratedBeta(*AccelShape,U/Accel);
				else
				{
					P=AccelArea+Peak*FMath::Min(U-Accel,1.-Brake-Accel);
					if (U>1.-Brake)
					{
						const double X=(U-1.+Brake)/Brake;
						P+=Brake*(Final*X+(Peak-Final)*(Power>0. ? (1.-std::pow(FMath::Max(0.,1.-X),Power+1.))/(Power+1.) : X-IntegratedBeta(*BrakeShape,X)));
					}
				}
				P=Distance>0. ? P*Seconds/Distance : Ease(U);
			}
			Samples.Add(Sample(T->AsNumber(),MakeShared<FJsonValueNumber>(FMath::Clamp(P,0.,1.))));
		}
	}
	else if (Role==TEXT("path"))
	{
		const auto& Knots=Intent->GetArrayField(TEXT("knots"));
		const auto& Timing=Intent->GetArrayField(TEXT("progress"));
		const bool Rot=Scope->GetStringField(TEXT("component"))==TEXT("rotation");
		const FTheoryGeometry G(Knots,Rot);
		const auto& Points=G.Points; const auto& Path=G.Path; const auto& Arc=G.Arc; const auto& KnotIndices=G.KnotIndices;
		O->SetNumberField(TEXT("distance"),Arc.Last());
		int32 PrevAnchor=0,NextAnchor=1;
		auto TickAt=[&](int32 J){return Numeric(Knots[J]->AsObject(),TEXT("tick"),-DBL_MAX);};
		TMap<int32,double> AnchorProgress;
		for (const auto& Knot:Knots)
		{
			int32 Tick;
			if (Knot->AsObject()->TryGetNumberField(TEXT("tick"),Tick)) AnchorProgress.Add(Tick);
		}
		for (int32 I=0;I<Ticks.Num();++I)
			if (double* P=AnchorProgress.Find(static_cast<int32>(Ticks[I]->AsNumber()))) *P=Timing[I]->AsObject()->GetNumberField(TEXT("value"));
		const FVector StartVelocity=Vector(Boundary->TryGetField(TEXT("start_velocity")));
		const FVector EndVelocity=Vector(Boundary->TryGetField(TEXT("end_velocity")));
		FVector Previous=Points[0];
		for (int32 I=0; I<Ticks.Num(); ++I)
		{
			const double Tick=Ticks[I]->AsNumber(),P=Timing[I]->AsObject()->GetNumberField(TEXT("value"));
			while (NextAnchor<Knots.Num()-1 && (TickAt(NextAnchor)<Tick || TickAt(NextAnchor)==-DBL_MAX)) { if (TickAt(NextAnchor)!=-DBL_MAX) PrevAnchor=NextAnchor; ++NextAnchor; }
			const double P0=AnchorProgress.FindChecked(static_cast<int32>(TickAt(PrevAnchor)));
			const double P1=AnchorProgress.FindChecked(static_cast<int32>(TickAt(NextAnchor)));
			const double Length=FMath::Lerp(Arc[KnotIndices[PrevAnchor]],Arc[KnotIndices[NextAnchor]],P1>P0 ? (P-P0)/(P1-P0) : 0.);
			int32 K=Algo::LowerBound(Arc,Length); K=FMath::Clamp(K,1,Arc.Num()-1);
			const double Mix=Arc[K]>Arc[K-1] ? (Length-Arc[K-1])/(Arc[K]-Arc[K-1]) : 0.;
			FVector V=Rot ? FQuat::Slerp(FQuat::MakeFromEuler(Path[K-1]),FQuat::MakeFromEuler(Path[K]),Mix).Euler() : FMath::Lerp(Path[K-1],Path[K],Mix);
			// Quintic Hermite derivative basis, localized to the first/last locked intervals.
			FVector Correction=FVector::ZeroVector;
			const double ArcPerProgress=P1>P0 ? (Arc[KnotIndices[NextAnchor]]-Arc[KnotIndices[PrevAnchor]])/(P1-P0) : 0.;
			if (PrevAnchor==0)
			{
				const double W=(TickAt(NextAnchor)-First)/Rate, X=(Tick-First)/(W*Rate);
				const FVector Base=G.Direction(Rot,true)*Numeric(Intent,TEXT("initial_progress_rate"),0.)*ArcPerProgress;
				Correction+=(StartVelocity-Base)*W*X*FMath::Pow(1.-X,3.)*(1.+3.*X);
			}
			if (NextAnchor==Knots.Num()-1)
			{
				const double W=(Last-TickAt(PrevAnchor))/Rate, X=(Last-Tick)/(W*Rate);
				const FVector Base=G.Direction(Rot,false)*Numeric(Intent,TEXT("final_progress_rate"),0.)*ArcPerProgress;
				Correction-=(EndVelocity-Base)*W*X*FMath::Pow(1.-X,3.)*(1.+3.*X);
			}
			if (Rot)
			{
				if (!Correction.IsNearlyZero()) V=(FQuat(Correction.GetSafeNormal(),FMath::DegreesToRadians(Correction.Size()))*FQuat::MakeFromEuler(V)).Euler();
				for (int32 Axis=0;Axis<3;++Axis) V[Axis]=Previous[Axis]+FMath::FindDeltaAngleDegrees(Previous[Axis],V[Axis]);
			}
			else V+=Correction;
			Previous=V; Samples.Add(Sample(Tick,Array(V,Axes)));
		}
	}
	else
	{
		FVector P=Vector(Boundary->TryGetField(TEXT("start_value"))), V=Vector(Boundary->TryGetField(TEXT("start_velocity")));
		const auto& Rest=Intent->GetArrayField(TEXT("rest_samples")); const auto& Stiff=Intent->GetArrayField(TEXT("stiffness_samples"));
		const bool Rotation=Scope->GetStringField(TEXT("component"))==TEXT("rotation");
		double Previous=First;
		for (int32 I=0; I<Ticks.Num(); ++I)
		{
			const double Tick=Ticks[I]->AsNumber(),Dt=(Tick-Previous)/Rate,K=Stiff[I]->AsNumber(),Omega=2.+12.*K;
			const FVector Goal=Vector(Rest[I]);
			const double Decay=std::exp(-Omega*Dt);
			if (Rotation)
			{
				const FQuat Target=FQuat::MakeFromEuler(Goal);
				const FVector R=RotationVectorRadians(FQuat::MakeFromEuler(P)*Target.Inverse());
				const FVector Derivative=RotationDerivative(R,V*(UE_PI/180.),true);
				const FVector Slope=Derivative+Omega*R,Next=(R+Slope*Dt)*Decay;
				const FQuat Twist=Next.IsNearlyZero(1.e-12) ? FQuat::Identity : FQuat(Next/Next.Size(),Next.Size());
				const FVector Euler=(Twist*Target).Euler();
				for (int32 AxisIndex=0;AxisIndex<3;++AxisIndex) P[AxisIndex]+=FMath::FindDeltaAngleDegrees(P[AxisIndex],Euler[AxisIndex]);
				V=RotationDerivative(Next,(Derivative-Omega*Slope*Dt)*Decay,false)*(180./UE_PI);
			}
			else
			{
				const FVector Delta=P-Goal,Slope=V+Omega*Delta;
				P=Goal+(Delta+Slope*Dt)*Decay; V=(V-Omega*Slope*Dt)*Decay;
			}
			Samples.Add(Sample(Tick,Array(P,Axes))); Previous=Tick;
		}
	}
	O->SetArrayField(TEXT("samples"),Samples);
	return O;
}
}
bool PlanTheoryPassages(const TArray<FValue>& Knots,const FObject& Timing,bool Rotation,TArray<int32>& Times,TMap<int32,int32>& LockedKeys,int32& FailedKnot)
{
	if (Knots.Num()==LockedKeys.Num()) return true;
	const FTheoryGeometry Geometry(Knots,Rotation);
	const auto& Samples=Timing->GetArrayField(TEXT("samples"));
	TArray<double> Progress; Progress.Reserve(Samples.Num());
	for (const auto& S:Samples) Progress.Add(S->AsObject()->GetNumberField(TEXT("value")));
	const TArray<int32> OriginalTimes=Times;
	int32 Left=0;
	while (Left<Knots.Num()-1)
	{
		int32 Right=Left+1;
		while (Right<Knots.Num()-1 && !Knots[Right]->AsObject()->HasField(TEXT("tick"))) ++Right;
		const int32 T0=Knots[Left]->AsObject()->GetIntegerField(TEXT("tick")), T1=Knots[Right]->AsObject()->GetIntegerField(TEXT("tick"));
		const int32 A=Algo::LowerBound(OriginalTimes,T0), B=Algo::LowerBound(OriginalTimes,T1);
		if (T1-T0<Right-Left) {FailedKnot=Left+1; return false;}
		const double InitialArc=Geometry.Arc[Geometry.KnotIndices[Left]],FinalArc=Geometry.Arc[Geometry.KnotIndices[Right]];
		int32 LastTick=T0;
		for (int32 I=Left+1;I<Right;++I)
		{
			const double Fraction=FinalArc>InitialArc ? (Geometry.Arc[Geometry.KnotIndices[I]]-InitialArc)/(FinalArc-InitialArc) : double(I-Left)/(Right-Left);
			const double P=FMath::Lerp(Progress[A],Progress[B],Fraction);
			const int32 High=FMath::Clamp(Algo::LowerBound(Progress,P),A+1,B);
			const double Interpolation=Progress[High]>Progress[High-1] ? (P-Progress[High-1])/(Progress[High]-Progress[High-1]) : Fraction;
			const int32 Tick=FMath::Clamp(FMath::RoundToInt(FMath::Lerp(double(OriginalTimes[High-1]),double(OriginalTimes[High]),Interpolation)),LastTick+1,T1-(Right-I));
			Knots[I]->AsObject()->SetNumberField(TEXT("tick"),Tick);
			Times.AddUnique(Tick); LockedKeys.Add(Tick,I); LastTick=Tick;
		}
		Left=Right;
	}
	Times.Sort();
	return true;
}
FMotionChoice SelectMotionModel(const FObject& Local,const FObject& Binding,const FString& Role)
{
	const auto L=Local ? Local->TryGetField(Role):nullptr;
	if (L && L->Type!=EJson::Null) return {L,EMotionModelOrigin::Field};
	const auto B=Binding ? Binding->TryGetField(Role):nullptr;
	return B && B->Type!=EJson::Null ? FMotionChoice{B,EMotionModelOrigin::Binding} : FMotionChoice{};
}
bool FMotionProvider::Supports(const FString& Role, EMotionInput Input) const
{
	const TArray<FValue>* Roles = nullptr;
	if (!Description || !Description->TryGetArrayField(TEXT("roles"), Roles) ||
	    !Roles->ContainsByPredicate([&](const FValue& R) { return R && R->Type == EJson::String && R->AsString() == Role; }))
		return false;
	if (!External) return true;
	const auto Inputs = Object(Description, TEXT("inputs"));
	if (!Inputs) return Input == EMotionInput::Rig;
	return Object(Inputs, Input == EMotionInput::Bone ? TEXT("bone") : TEXT("rig")).IsValid();
}
FMotionRegistryView::FMotionRegistryView()
{
	BuiltIn = {Description(), nullptr};
	Providers.Add(BuiltIn);
}
FMotionRegistryView::~FMotionRegistryView()
{
	if (Registered.IsValid())
	{
		IModularFeatures::Get().OnModularFeatureRegistered().Remove(Registered);
		IModularFeatures::Get().OnModularFeatureUnregistered().Remove(Unregistered);
	}
}
void FMotionRegistryView::Changed(const FName& Type, IModularFeature*)
{
	if (Type==IUeAgentSequenceMotionModel::FeatureName()) Loaded=false;
}
const TArray<FMotionProvider>& FMotionRegistryView::All()
{
	if (!Loaded)
	{
		auto& Features = IModularFeatures::Get();
		if (!Registered.IsValid())
		{
			Registered=Features.OnModularFeatureRegistered().AddRaw(this,&FMotionRegistryView::Changed);
			Unregistered=Features.OnModularFeatureUnregistered().AddRaw(this,&FMotionRegistryView::Changed);
		}
		Providers.SetNum(1);
		ById.Reset();
		for (auto* P : Features.GetModularFeatureImplementations<IUeAgentSequenceMotionModel>(
		         IUeAgentSequenceMotionModel::FeatureName()))
		{
			const int32 Index=Providers.Add({P->Describe(), P});
			FString Id;
			if (Providers[Index].Description->TryGetStringField(TEXT("id"),Id)) ById.FindOrAdd(Id).Add(Index);
		}
		Loaded = true;
	}
	return Providers;
}
const FMotionProvider* FMotionRegistryView::Find(const FString& Id, const FString& Role, EMotionInput Input)
{
	if (Id == TEXT("theory"))
		return BuiltIn.Supports(Role, Input) ? &BuiltIn : nullptr;
	All();
	if (const auto* Entries=ById.Find(Id))
		for (int32 Index:*Entries) if (Providers[Index].Supports(Role,Input)) return &Providers[Index];
	return nullptr;
}
FObject ModelDescription(const FString& Id,const FString& Role)
{
	FMotionRegistryView View;
	const auto* P = View.Find(Id, Role, EMotionInput::Rig);
	return P ? P->Description : nullptr;
}
TArray<FValue> ModelOptions()
{
	FMotionRegistryView View;
	TArray<FValue> Out;
	for (const auto& P : View.All())
	{
		const auto Inputs = Object(P.Description, TEXT("inputs"));
		if (!Inputs || Object(Inputs, TEXT("rig")))
			Out.Add(MakeShared<FJsonValueObject>(P.Description));
	}
	return Out;
}
bool SolveMotion(const FString& Id,const FString& Role,const FObject& Request,FObject& Result,Contract::FDiagnostic& Error)
{
	FMotionRegistryView View;
	const auto* Provider = View.Find(Id, Role, EMotionInput::Rig);
	if (Provider) return SolveMotion(*Provider, Role, Request, Result, Error);
	Error = Contract::FDiagnostic::Failure(TEXT("animation_model_output_invalid"),TEXT("No registered model returned the requested samples."),TEXT("animation_solve"));
	return false;
}
bool SolveMotion(const FMotionProvider& P,const FString& Role,const FObject& Request,FObject& Result,Contract::FDiagnostic& Error)
{
	Result = P.External ? FObject(P.External->Solve(*Request)) : Theory(Request,Role);
	const TArray<FValue>* Issues=nullptr;
	const TArray<FValue>* Samples=nullptr;
	const auto Scope=Object(Request,TEXT("scope"));
	const auto& Ticks=Scope->GetArrayField(TEXT("ticks"));
	if (Result && Result->TryGetArrayField(TEXT("issues"),Issues) && !Issues->IsEmpty())
	{
		FString Message=TEXT("The selected motion model reported an issue."), IssueField;
		if (auto I=(*Issues)[0]->AsObject()) {I->TryGetStringField(TEXT("message"),Message); I->TryGetStringField(TEXT("field"),IssueField);}
		Error=Contract::FDiagnostic::Failure(TEXT("animation_model_issue"),Message,TEXT("animation_solve")); Error.PropertyPath=IssueField;
		if (auto I=(*Issues)[0]->AsObject()) Error.Verification=Object(I,TEXT("evidence"));
		return false;
	}
	if (Result && Result->TryGetArrayField(TEXT("samples"),Samples) && Samples->Num()==Ticks.Num())
	{
		bool Valid=true;
		const int32 Axes=Role==TEXT("timing") ? 1 : Scope->GetIntegerField(TEXT("axes"));
		for (int32 I=0; I<Samples->Num() && Valid; ++I)
		{
			auto S=(*Samples)[I]->AsObject(); double T;
			Valid=S && S->TryGetNumberField(TEXT("tick"),T) && T==Ticks[I]->AsNumber();
			auto Value=Valid ? S->TryGetField(TEXT("value")) : nullptr;
			Valid=Value && (Axes==1 ? Value->Type==EJson::Number : Value->Type==EJson::Array && Value->AsArray().Num()==Axes);
			if (Valid && Axes>1) for(const auto& A:Value->AsArray()) Valid &= A && A->Type==EJson::Number && FMath::IsFinite(A->AsNumber());
			if (Valid && Axes==1) Valid=FMath::IsFinite(Value->AsNumber());
		}
		if (Valid) return true;
	}
	Error=Contract::FDiagnostic::Failure(TEXT("animation_model_output_invalid"),TEXT("The model must return finite values with the requested axes at every requested native tick."),TEXT("animation_solve")); return false;
}
}
