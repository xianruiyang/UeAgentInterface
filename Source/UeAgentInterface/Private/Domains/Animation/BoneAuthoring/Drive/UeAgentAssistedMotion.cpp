#include "Domains/Animation/BoneAuthoring/Drive/UeAgentAssistedMotion.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactResponse.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Dynamics::Guidance
{
static double Read(const FBarrier& Barrier,TConstArrayView<double> X)
{
	double D=0.;
	for (const auto& E:Barrier.J) D+=X[E.Column]*E.Value;
	return D;
}
static FVector Read(TConstArrayView<TPair<int32,FVector>> Columns,const FSample& Goal,TConstArrayView<double> X)
{
	FVector D(0.);
	for (int I=Goal.Start;I<Goal.Start+Goal.Count;++I) D+=Columns[I].Value*X[Columns[I].Key];
	return D;
}
static void Vec(FJsonObject& J,const TCHAR* Name,const FVector& V)
{
	J.SetArrayField(Name,{MakeShared<FJsonValueNumber>(V.X),MakeShared<FJsonValueNumber>(V.Y),MakeShared<FJsonValueNumber>(V.Z)});
}
static FVector Inertia(const FBody& Body,const FPoint& Center,const FVector& W)
{
	return Center.Basis.RotateVector(Body.Inertia.Apply(Center.Basis.UnrotateVector(W)));
}

// Reference centroidal momentum includes the orbital and spinning
// parts of each moving link. Joint torques alone cannot change their sum.
struct FMomentumFrame
{
	FVector Velocity=FVector::ZeroVector,Angular=FVector::ZeroVector;
	FMomentumFrame(const FModel& M,const FStep& Pose,TConstArrayView<int32> Parts,double Mass)
	{
		FVector Center(0.);
		for (int I:Parts)
		{
			const double W=M.Bodies[I].Mass/Mass;
			Center+=W*Pose.Centers[I].P;
			Velocity+=W*Pose.Centers[I].V;
		}
		for (int I:Parts)
		{
			const auto& Body=M.Bodies[I];
			const auto& C=Pose.Centers[I];
			Angular+=Inertia(Body,C,Pose.Velocity[Body.Bone].Angular)+Body.Mass*((C.P-Center)^C.V);
		}
	}
};
struct FCentroidInertia
{
	FVector Col[3]={FVector::ZeroVector,FVector::ZeroVector,FVector::ZeroVector};
	FCentroidInertia(const FModel& M,const FStep& Pose,TConstArrayView<int32> Parts,const FVector& Center)
	{
		for (int I:Parts)
		{
			const auto& B=M.Bodies[I];
			const auto& C=Pose.Centers[I];
			const FVector R=C.P-Center;
			for (int K=0;K<3;++K)
			{
				FVector Axis(0.); Axis[K]=1.;
				Col[K]+=Inertia(B,C,Axis)+B.Mass*(R^(Axis^R));
			}
		}
	}
	FVector Apply(const FVector& W) const { return W.X*Col[0]+W.Y*Col[1]+W.Z*Col[2]; }
	TOptional<FVector> Solve(const FVector& Torque) const
	{
		const FVector X=Col[1]^Col[2];
		const double Det=Col[0]|X;
		if (!(Det>0.)) return {};
		return FVector(X|Torque,(Col[2]^Col[0])|Torque,(Col[0]^Col[1])|Torque)/Det;
	}
};

int64 FMemory::Bytes() const
{
	int64 N=Anchor.Bones.GetAllocatedSize()+DrivenAcceleration.GetAllocatedSize()+AssistedAxes.GetAllocatedSize()+Shape.GetAllocatedSize()+Motors.GetAllocatedSize()+Gates.GetAllocatedSize()+Protected.GetAllocatedSize();
	for (const auto& R:Protected) N+=R.Row.GetAllocatedSize();
	return N;
}
void FControl::Bind(const FScene& S,int Site,int Num)
{
	Owner=Site;
	Root=S.Sites[Owner].Base;
	RootTree=S.Model.Links[Root].FreeTree;
	Movable=RootTree>=0 && S.Sites[Owner].Mode==EBase::Free && S.Sites[Owner].Skeleton;
	Sensors.SetNum(Num);
	Committed.Gates.SetNum(Num);
	const auto& Model=S.Model;
	FVector C(0.);
	for (int I=0;I<S.Owners.Num();++I) if (S.Owners[I]==Owner)
	{
		const auto& B=Model.Bodies[I];
		if (!(B.Mass>0.) || (Movable && Model.Links[B.Bone].FreeTree!=RootTree)) continue;
		Parts.Add(I); Mass+=B.Mass; C+=B.Mass*S.Step.Centers[I].P;
	}
	if (Mass>0.) C/=Mass;
	double Moment=0.;
	for (int I:Parts)
	{
		const FBody& B=Model.Bodies[I];
		const auto& D=B.Inertia.Diagonal;
		Moment+=B.Mass*(S.Step.Centers[I].P-C).SizeSquared()+.5*(D.X+D.Y+D.Z);
	}
	Length=Mass>0.?FMath::Sqrt(Moment/Mass):0.;
	Movable&=Length>1.e-8;
	Degrees=Model.Axes.Num();
	Scale.Init(0.,Degrees);
	Lengths.Init(0.,Model.Links.Num());
	for (int I=0;I<Model.Links.Num();++I)
	{
		const auto& L=Model.Links[I];
		if (L.Parent>=0) Lengths[I]=L.Rest.GetTranslation().Size();
	}
	// Do not grant a slider the length of its lever for angular error.
	// A massless virtual carrier uses the whole radius of gyration.
	for (int J=0;J<Degrees;++J)
	{
		const auto& A=Model.Axes[J];
		int B=A.Node;
		while (B!=INDEX_NONE && B!=Root) B=Model.Links[B].Parent;
		if (B!=Root) continue;
		InScope.Add(J);
		const double Unit=Lengths[A.Node]>1.e-8?Lengths[A.Node]:Length;
		Scale[J]=A.Slide?Unit*Unit:1.;
	}
}
void FControl::Support(const FScene& S,const FContactLaw& C,const FContactGeometry& G)
{
	Loaded=false; ContactObject=false; Bearing=LoadRatio=0.;
	if (!Movable) return;
	// Build the component on the free side only. A common static floor
	// transmits no feedback from an unrelated character.
	TArray<int,TInlineAllocator<8>> Component;
	Component.Add(Owner);
	auto Side=[&](int I){return S.Owners[G.Proxies[I].Body];};
	for (int K=0;K<Component.Num();++K)
		for (const auto& P:C.History)
		{
			if (P.Impulse<=0. || P.Dt<=0.) continue;
			const int A=Side(P.A),B=Side(P.B);
			if (A==B || (A!=Component[K] && B!=Component[K])) continue;
			const int Other=A==Component[K]?B:A;
			if (S.Sites[Other].Mode==EBase::Free)
			{
				Component.AddUnique(Other);
				if (A==Owner || B==Owner) ContactObject=true;
			}
		}
	double M=0.;
	FVector Reaction(0.);
	for (int I=0;I<S.Owners.Num();++I) if (Component.Contains(S.Owners[I])) M+=S.Model.Bodies[I].Mass;
	for (const auto& P:C.History)
	{
		if (!(P.Dt>0. && P.Impulse>P.Impact)) continue;
		const int A=Side(P.A),B=Side(P.B);
		if (A==B) continue;
		const int Sign=int(Component.Contains(B))-int(Component.Contains(A));
		if (!Sign || S.Sites[Sign>0?A:B].Mode==EBase::Free) continue;
		Loaded=true;
		Reaction+=(double(Sign)/P.Dt)*((P.Impulse-P.Impact)*P.N+P.Shear);
	}
	if (Loaded && M>0.)
	{
		const double Gravity=S.Gravity.SizeSquared();
		LoadRatio=Gravity>1.e-12?FMath::Max(0.,-(Reaction|S.Gravity)/(M*Gravity)):0.;
		Bearing=Smooth((LoadRatio-.02)/.13);
	}
}
void FControl::Invalidate()
{
	Pending=false; Authorized=false; SampleTime=Wake=LastTrial=-1.;
	PlanA=PlanW=Delivered=DeliveredTorque=FVector::ZeroVector;
	NextMotor.Reset(); Samples.Reset(); Barriers.Reset();
}
void FControl::Begin(const FScene& S,const FContactLaw& C,const FContactGeometry& G,
	const Input::FAssistance& Permission,Input::FRational At,double H)
{
	const double Time=At.AsDouble();
	Authorized=Permission.Enabled(At);
	Envelope=Authorized?1.:0.;
	// Permission edges are known exactly. Fade the added drive on
	// the approach, even when the active curve itself continues.
	if (Authorized) for (const auto& Span:Permission.Spans)
	{
		if (Span.Window.Begin>At && !Span.Enable)
		{
			Envelope=Smooth((Span.Window.Begin.AsDouble()-Time-.5*H)/Protection);
			break;
		}
		if (Span.Window.End>At && Span.Enable && !Permission.Default && !Permission.Enabled(Span.Window.End))
		{
			Envelope=Smooth((Span.Window.End.AsDouble()-Time-.5*H)/Protection);
			break;
		}
	}
	Support(S,C,G);
	Pending=false;
	NewForce=false;
	Delivered=DeliveredTorque=FVector::ZeroVector;
	Center=AverageVelocity=FVector::ZeroVector;
	EntryLoad=LoadRatio; EntryBearing=Bearing; EntryCounterpart=ContactObject;
	if (!Authorized || !(H>0.) || !(Mass>0.)) return;
	for (int I:Parts)
	{
		Center+=S.Model.Bodies[I].Mass*S.Step.Centers[I].P;
		AverageVelocity+=S.Model.Bodies[I].Mass*S.Step.Centers[I].V;
	}
	Center/=Mass; AverageVelocity/=Mass;
	Pending=!Committed.Permitted || Time+1.e-10>=Committed.Due;
	if (Loaded && LoadRatio>0. && Committed.LastLoad>=0.)
		Bearing=Smooth((Committed.PressureMean-.02)/.13);
	EntryBearing=Bearing;
	LastTrial=Time;
}

void FControl::BuildBarriers(FScene& S,const FContactLaw& Contacts,const FContactGeometry& Geometry,double H)
{
	Barriers.Reset();
	ImpactDirections=0;
	auto Add=[&](const auto& Entries,FBarrier::EKind Kind,bool Equal,double Gap,double RateLimit)
	{
		FBarrier B;
		B.Kind=Kind; B.Equal=Equal; B.Gap=Gap; B.ContactSpeed=RateLimit;
		for (const auto& E:Entries) if (Scale[E.Column]>0.)
		{
			B.J.Add(E); B.Den+=Scale[E.Column]*E.Value*E.Value;
		}
		if (B.Den>1.e-16) Barriers.Add(MoveTemp(B));
	};
	TBitArray<> Hits(false,S.Rows.Num()),Internal(false,S.Rows.Num());
	for (int Q=0;Q<Contacts.MaterialRows().Num();++Q)
	{
		const auto& Point=Contacts.MaterialRows()[Q];
		const auto& Load=Point.State;
		if (Geometry.Proxies.IsValidIndex(Load.A) && Geometry.Proxies.IsValidIndex(Load.B) &&
			Geometry.Proxies[Load.A].Site==Owner && Geometry.Proxies[Load.B].Site==Owner)
			Internal[Contacts.WitnessRow(Q)]=true;
		if (Point.NewImpact && !Point.Reentry && !Point.Persisted && !Point.Endpoint)
			Hits[Contacts.WitnessRow(Q)]=true;
	}
	for (int I=0;I<S.Rows.Num();++I)
	{
		const auto& R=S.Rows[I];
		if (R.J.IsEmpty() || R.Category==FRow::ECategory::Friction) continue;
		if (R.Category==FRow::ECategory::Contact)
		{
			const bool Impact=Hits[I] && (R.Impact>0. || (R.Arrival && R.Dot(S.State.V)<R.BoundarySpeed));
			const bool Firm=R.Seed>0. || R.Impulse>0. || Impact;
			const int N=Barriers.Num();
			Add(R.J,Impact?FBarrier::Hit:FBarrier::Normal,Impact,Firm?0.:FMath::Max(0.,(R.BoundarySpeed-R.Target)*H),R.BoundarySpeed);
			if (N==Barriers.Num()) continue;
			Barriers.Last().Support=Firm;
			Barriers.Last().Internal=Internal[I];
			if (Impact) ++ImpactDirections;
			if (!Firm || !S.Rows.IsValidIndex(I+2)) continue;
			const auto& U=S.Rows[I+1]; const auto& V=S.Rows[I+2];
			if (U.Category!=FRow::ECategory::Friction || V.Category!=FRow::ECategory::Friction) continue;
			const double A=U.Dot(S.State.V)-U.BoundarySpeed,B=V.Dot(S.State.V)-V.BoundarySpeed;
			const double Length2=A*A+B*B;
			if (Length2>FMath::Square(FRow::ContactRate(H)) && (R.Kinetic || (R.MuStatic>0. &&
				U.Seed*U.Seed+V.Seed*V.Seed>=FMath::Square(.999*R.MuStatic*R.Seed) && R.Seed>0.)))
			{
				TArray<FEntry,TInlineAllocator<16>> DirectionRow;
				const double F=1./FMath::Sqrt(Length2);
				for (auto E:U.J) DirectionRow.Add({E.Column,E.Value*A*F});
				for (auto E:V.J)
				{
					const double D=E.Value*B*F;
					if (auto* T=DirectionRow.FindByPredicate([&](const auto& Term){return E.Column==Term.Column;})) T->Value+=D;
					else DirectionRow.Add({E.Column,D});
				}
				Add(DirectionRow,FBarrier::Slide,true,0.,0.);
			}
		}
		else if (R.Category==FRow::ECategory::Limit && !R.Bilateral)
			Add(R.J,FBarrier::Bound,false,FMath::Max(0.,-H*R.Target),R.Target);
		else Add(R.J,FBarrier::Fixed,true,0.,R.Target);
	}
	for (const auto& Source:Committed.Protected) if (Source.Until+Protection>LastTrial)
	{
		TArray<FEntry,TInlineAllocator<8>> Shape;
		for (const auto& E:Source.Row) Shape.Add({E.Key,E.Value});
		const int N=Barriers.Num();
		Add(Shape,FBarrier::Force,true,0.,0.);
		if (N<Barriers.Num()) Barriers.Last().ProtectionWeight=1.-Smooth((LastTrial-Source.Until)/Protection);
	}
	BarrierCount+=Barriers.Num();
}

// Project a scaled gradient in the same diagonal metric as the task
// majorizer. Maintain separate duals for the box and physical rows. A
// displacement shortened by the trust box is not a collision.
void FControl::Project(TArray<double>& X,bool Speed,int Passes)
{
	BoxDual.Init(0.,Degrees);
	for (auto& B:Barriers) B.Dual=0.;
	for (int Pass=0;Pass<Passes;++Pass)
	{
		double Largest=0.;
		for (auto& B:Barriers)
		{
			if (B.Den<=1.e-20) continue;
			const double Gap=Speed?B.Gap/Horizon:B.Gap;
			const double Previous=B.Dual;
			const double Candidate=Previous-(Read(B,X)+Gap)/B.Den;
			B.Dual=B.ProtectionWeight*(B.Equal?Candidate:FMath::Max(0.,Candidate));
			const double Delta=B.Dual-Previous;
			if (!Delta) continue;
			for (const auto& E:B.J) X[E.Column]+=Delta*E.Value*Mobility[E.Column];
			Largest=FMath::Max(Largest,FMath::Abs(Delta)*FMath::Sqrt(B.Den));
		}
		for (int J:InScope)
		{
			const double Cap=(Speed?.25/Horizon:.25)*FMath::Sqrt(Scale[J]);
			const double FreeValue=X[J]+BoxDual[J];
			const double Clipped=FMath::Clamp(FreeValue,-Cap,Cap);
			Largest=FMath::Max(Largest,FMath::Abs(Clipped-X[J])/FMath::Sqrt(Mobility[J]));
			X[J]=Clipped; BoxDual[J]=FreeValue-Clipped;
		}
		if (Largest<1.e-5) break;
	}
}


// The observation frame is common to both poses. In particular, a parent's
// velocity at the end effector includes the moment arm. A free prop supplies
// no world-frame authorization, even if its instantaneous velocity is zero.
struct FReading
{
	FVector P=FVector::ZeroVector,W=FVector::ZeroVector;
	FQuat Q=FQuat::Identity,R=FQuat::Identity;
	FVector Site=FVector::ZeroVector;
};
static FReading Measure(const FSensor& A,int Node,int Other,const FStep& Step)
{
	const FTransform Site=A.Anchor*Step.World[Node];
	const FTransform Frame=Other>=0?A.Frame*Step.World[Other]:A.Frame;
	FTwist V=Step.Velocity[Node];
	V.Add(Other>=0?Step.Velocity[Other]:A.FrameVelocity,-1.);
	FReading R;
	R.Site=Site.GetTranslation(); R.R=Frame.GetRotation();
	R.P=Frame.InverseTransformPositionNoScale(R.Site);
	R.Q=R.R.Inverse()*Site.GetRotation();
	R.W=R.R.UnrotateVector(A.Angular?V.Angular:V.At(R.Site));
	return R;
}
static FVector Channel(FVector X,uint8 Mask)
{
	for (int I=0;I<3;++I) if (!(Mask&(1<<I))) X[I]=0.;
	return X;
}
static FVector Difference(const FReading& Desired,const FReading& Actual,const FSensor& Sensor,
	const FVector& Previous,bool& Ambiguous)
{
	if (!Sensor.Angular) return Desired.P-Actual.P;
	FVector R=RotationLog(Desired.Q*Actual.Q.Inverse());
	const double A=R.Size();
	if (A>UE_DOUBLE_PI-.35)
	{
		// A quaternion by itself cannot distinguish both sides of pi.
		// Transport the last accepted lifted coordinate, never a trial.
		const double C=Previous|R;
		if (C<-.5*A*A) R*=1.-2.*UE_DOUBLE_PI/A;
		else if (A>UE_DOUBLE_PI-1.e-5 && FMath::Abs(C)<1.e-6) Ambiguous=true;
	}
	return R;
}
static FReading MoveReading(FReading V,double Dt)
{
	V.P+=V.W*Dt;
	V.Q=ExpRotation(V.W*Dt)*V.Q;
	return V;
}
static FReading CommandReading(const FSensor& D)
{
	FReading R;
	R.W=D.Velocity;
	if (D.Angular) R.Q=FQuat(D.Command.X,D.Command.Y,D.Command.Z,D.Command.W).GetNormalized();
	else R.P=FVector(D.Command);
	return R;
}

void FControl::Analyze(FScene& S,const FMotionReference& Ref,FStep& Nominal,
	const FDrive& Drive,const FContactLaw& Contacts,const FContactGeometry& Geometry,TConstArrayView<Diagnostics::FGoalResponse> Observations,
	TConstArrayView<TPair<int32,FVector>> Sensitivity,int TargetOffset,double H)
{
	if (!Pending || Ref.Nodes.IsEmpty()) return;
	++Plans;
	Columns=Sensitivity;
	Samples.Reset();
	SampleTime=LastTrial;
	PredictionError=0.;
	TArray<int> Suspect;
	const bool OK=Ref.Sample(S.Model,SampleTime,Temp,&Suspect);
	Nominal.Kinematics(S.Model,Temp);
	LeadLinear=LeadTorque=FVector::ZeroVector;
	const bool CanLead=OK && Movable && !ContactObject && Mass>0.;
	TOptional<FMomentumFrame> StartMomentum;
	if (CanLead) StartMomentum.Emplace(S.Model,Nominal,Parts,Mass);
	CenterError=CenterRate=FVector::ZeroVector;
	for (int I:Parts)
	{
		const double F=S.Model.Bodies[I].Mass/Mass;
		CenterError+=F*(Nominal.Centers[I].P-S.Step.Centers[I].P);
		CenterRate+=F*(Nominal.Centers[I].V-S.Step.Centers[I].V);
	}
	TArray<FReading> Readings;
	for (const auto& G:Observations)
	{
		const int I=G.Index-TargetOffset;
		const auto& D=Sensors[I];
		if (!D.Trackable || !G.HasReading || G.Band || G.Missing || G.Weight<=0.) continue;
		auto& Y=Samples.AddDefaulted_GetRef();
		Y.Goal=G.Index; Y.Track=I; Y.Start=G.Start; Y.Count=G.Count;
		Y.Angular=D.Angular; Y.Node=G.Node;
		Y.Absolute=G.Reference<0;
		Y.Uncertain=!OK && (Suspect.IsEmpty() || Suspect.ContainsByPredicate([&](int J)
		{
			for (int K=G.Start;K<G.Start+G.Count;++K) if (Sensitivity[K].Key==J) return true;
			return false;
		}));
		Y.End=D.End;
		Y.Weight=FMath::Clamp(G.Weight,0.,1.);
		const double L=Lengths[G.Node]>1.e-7 && !S.Model.Links[G.Node].Axes.IsEmpty()?Lengths[G.Node]:Length;
		Y.Band=D.Angular?.035:FMath::Max(1.e-5,.01*L);
		const auto Real=Measure(D,G.Node,G.Reference,S.Step);
		const FReading Command=CommandReading(D);
		const auto Desired=D.Late?MoveReading(Command,-H):Measure(D,G.Node,G.Reference,Nominal);
		Readings.Add(Real);
		Y.At=Real.Site; Y.Basis=Real.R;
		const auto& Prev=Committed.Gates[D.Preceding<0?I:D.Preceding];
		const FVector Prior=Prev.Lifted+Prev.LogVelocity*FMath::Clamp(SampleTime-Committed.Last,0.,Interval);
		Y.Lifted=Difference(Desired,Real,D,Prior,Y.Uncertain);
		Y.Error=Channel(Y.Lifted,D.Mask);
		Y.LogVelocity=D.Angular?LogRate(Y.Lifted,Desired.W,Real.W):Desired.W-Real.W;
		Y.Rate=Channel(Y.LogVelocity,D.Mask);
		const FReading Predicted=MoveReading(Desired,H);
		Y.AuthorError=Channel(Difference(Command,Predicted,D,FVector::ZeroVector,Y.Uncertain),D.Mask);

		// Lag in the requested direction is not evidence that restoring
		// reference-relative motion would contradict the command.
		const FVector Wanted=Y.Error+Y.AuthorError;
		const double SameWay=(Y.Error|Wanted)/(FMath::Max(Y.Error.Size(),Y.Band)*FMath::Max(Wanted.Size(),Y.Band));
		const double Lag=FMath::Max(0.,Y.AuthorError.Size()/Y.Band-1.);
		Y.Confidence=FMath::Max(FMath::Clamp(SameWay,0.,1.),1./(1.+Lag*Lag));

		Y.BasePoint=Real.P; Y.BaseRotation=Real.Q; Y.BaseRate=Real.W;
		for (int K=0;K<Samples.Num()-1;++K)
		{
			const auto& Z=Samples[K];
			if (Z.Node==Y.Node && Z.Angular==Y.Angular && Z.Absolute==Y.Absolute &&
				Sensors[Z.Track].Reference==D.Reference && Z.Count==Y.Count && Z.At.Equals(Y.At,1.e-8) && Z.Basis.Equals(Y.Basis,1.e-8) &&
				Z.Error.Equals(Y.Error,1.e-8) && Z.Rate.Equals(Y.Rate,1.e-8) && Sensors[Z.Track].Mask==D.Mask)
			{ Y.Duplicate=true; break; }
		}
	}
	for (int K=0;K<3;++K)
	{
		Durations[K]=FMath::Max(0.,FMath::Min(Interval*(1<<K),Ref.Nodes.Last().At.AsDouble()-SampleTime));
		const bool Reliable=Ref.Sample(S.Model,SampleTime+Durations[K],Temp);
		Nominal.Kinematics(S.Model,Temp);
		if (K==1 && Reliable && StartMomentum && Durations[K]>.5*Interval)
		{
			const FMomentumFrame Preview(S.Model,Nominal,Parts,Mass);
			LeadLinear=(Preview.Velocity-StartMomentum->Velocity)/Durations[K];
			LeadTorque=(Preview.Angular-StartMomentum->Angular)/Durations[K];
		}
		Future[K].Reset();
		for (int I=0;I<Samples.Num();++I)
		{
			auto& Y=Samples[I];
			const auto& D=Sensors[Y.Track];
			const auto Desired=D.Late?MoveReading(CommandReading(D),Durations[K]-H):
				Measure(D,Y.Node,D.Reference,Nominal);
			const auto Estimated=MoveReading(Readings[I],Durations[K]);
			const FVector Prior=Y.Lifted+Y.LogVelocity*Durations[K];
			Future[K].Add(Channel(Difference(Desired,Estimated,D,Prior,Y.Uncertain),D.Mask));
		}
	}
	BuildBarriers(S,Contacts,Geometry,H);
	FilterDirection(S);
	Authority(S,Drive);
	Predict(S,Drive,H);
	Classify(S,SampleTime);
}

void FControl::FilterDirection(const FScene& S)
{
	// diag_i = sum_k |(JS)_ki| * ||(JS)_k||_1 is a separable
	// majorizer of the weighted observation Hessian, including mixed
	// rotation/translation. Do not let the last declared target win.
	constexpr double Ridge=1.e-4;
	Mobility.Init(Ridge,Degrees);
	for (auto& Y:Samples)
	{
		for (auto& Part:Y.Blocked) Part=FVector::ZeroVector;
		if (Y.Duplicate || !Y.Count || Y.Uncertain) continue;
		Y.RowWeight=Y.Weight*Y.Confidence/FMath::Square(Y.Band);
		FVector Sum(0.);
		for (int K=Y.Start;K<Y.Start+Y.Count;++K)
		{
			const auto& E=Columns[K];
			Sum+=E.Value.GetAbs()*FMath::Sqrt(Scale[E.Key]);
		}
		for (int K=Y.Start;K<Y.Start+Y.Count;++K)
		{
			const auto& E=Columns[K];
			Mobility[E.Key]+=Y.RowWeight*(Sum|E.Value.GetAbs())*FMath::Sqrt(Scale[E.Key]);
		}
	}
	// An unobserved axis is not an unlimited escape from a joint
	// constraint. Bound the condition of the projection metric only,
	// retaining the original objective and hardware limit.
	const double Typical=1./FMath::Square(.035);
	for (int J=0;J<Degrees;++J) Mobility[J]=Scale[J]/FMath::Max(.25*Typical,Mobility[J]);
	for (auto& B:Barriers)
	{
		B.Den=0.;
		for (auto E:B.J) B.Den+=Mobility[E.Column]*FMath::Square(E.Value);
	}
	MaxConstraintResidual=MaxStationarity=0.;
	auto Fit=[&](bool Speed,TArray<double>& D)
	{
		D.Init(0.,Degrees);
		TArray<double> Gradient,Before;
		for (int Iteration=0;Iteration<10;++Iteration)
		{
			Gradient.Init(0.,Degrees);
			for (const auto& Y:Samples) if (Y.RowWeight>0.)
			{
				const FVector V=Y.RowWeight*((Speed?Y.Rate:Y.Error)-Read(Columns,Y,D));
				for (int K=Y.Start;K<Y.Start+Y.Count;++K)
				{
					const auto& E=Columns[K];
					Gradient[E.Key]+=E.Value|V;
				}
			}
			Before=D;
			for (int J:InScope)
				D[J]+=Mobility[J]*(Gradient[J]-Ridge*D[J]/Scale[J]);
			Project(D,Speed,Iteration<8?4:16);
			double Change=0.;
			for (int J:InScope) Change=FMath::Max(Change,FMath::Abs(D[J]-Before[J])/FMath::Sqrt(Scale[J]));
			const double Factor=Speed?Horizon:1.;
			if (Iteration==9 || Change*Factor<1.e-6)
			{
				MaxStationarity=FMath::Max(MaxStationarity,Change*Factor);
				for (const auto& B:Barriers)
				{
					const double Q=Read(B,D)*Factor+B.Gap;
					if (B.ProtectionWeight==1.) MaxConstraintResidual=FMath::Max(MaxConstraintResidual,B.Equal?FMath::Abs(Q):-Q);
				}
				break;
			}
		}
	};
	Fit(true,Rate);
	Fit(false,Direction);
	TArray<double> Lost[6];
	for (auto& D:Lost) D.Init(0.,Degrees);
	for (const auto& B:Barriers) if (B.Dual!=0.)
		for (auto E:B.J) Lost[B.Kind][E.Column]-=Mobility[E.Column]*E.Value*B.Dual;
	for (auto& Y:Samples)
	{
		const auto Keep=[](const FVector& Desired,const FVector& Allowed)
		{
			return (Desired|Allowed)>0.?Allowed.GetClampedToMaxSize(Desired.Size()):FVector::ZeroVector;
		};
		Y.Use=Keep(Y.Error,Read(Columns,Y,Direction));
		Y.UseRate=Keep(Y.Rate,Read(Columns,Y,Rate));
		Y.Projection=Y.Error-Y.Use;
		Y.TrustClip=Read(Columns,Y,BoxDual);
		Y.Residual=Y.Projection-Y.TrustClip;
		for (int K=0;K<6;++K)
		{
			Y.Blocked[K]=Read(Columns,Y,Lost[K]);
			Y.Residual-=Y.Blocked[K];
		}
	}
}

static bool UnitColumn(TArray<double>& V,const TArray<TArray<double>>& Q,double Cut)
{
	for (int Pass=0;Pass<2;++Pass)
		for (const auto& Column:Q)
		{
			const double D=Dot(V,Column);
			for (int I=0;I<V.Num();++I) V[I]-=D*Column[I];
		}
	const double Magnitude=FMath::Sqrt(Dot(V,V));
	if (!(Magnitude>Cut)) return false;
	for (auto& X:V) X/=Magnitude;
	return true;
}

void FControl::Authority(const FScene& S,const FDrive& Drive)
{
	WholeBasis.Reset(); WholeRank=0;
	if (!Movable) return;
	TArray<int> Active;
	for (int I=0;I<Samples.Num();++I)
	{
		auto& Y=Samples[I];
		if (Y.Absolute && !Y.Duplicate && !Y.Uncertain && Y.End>SampleTime)
			Active.Add(I);
	}
	if (Active.IsEmpty()) return;
	// Orthogonal complement of the internal structural columns on measured
	// axes. Only absolute observations enter. A stopped hinge remains a
	// structural column; saturation cannot manufacture world authority.
	TArray<TArray<double>> Shape;
	TArray<double> V;
	for (const auto& Motor:Drive.Motors)
	{
		V.Init(0.,3*Active.Num());
		for (auto G:Motor.Gears)
		{
			if (S.Model.Axes[G.Coordinate].Node==Root || Scale[G.Coordinate]==0. || S.Step.Prescribed[G.Coordinate]) continue;
			for (int I=0;I<Active.Num();++I)
			{
				const auto& Y=Samples[Active[I]];
				for (int J=Y.Start;J<Y.Start+Y.Count;++J)
					if (Columns[J].Key==G.Coordinate)
						for (int K=0;K<3;++K) V[3*I+K]+=G.Ratio*Columns[J].Value[K]*FMath::Sqrt(Y.Weight)/Y.Band;
			}
		}
		if (UnitColumn(V,Shape,1.e-10)) Shape.Add(V);
	}
	TArray<TArray<double>> U;
	U.SetNum(3*Active.Num());
	double Peak=0.;
	for (int I=0;I<Active.Num();++I)
	{
		const auto& Y=Samples[Active[I]];
		const auto& D=Sensors[Y.Track];
		for (int K=0;K<3;++K) for (int A=0;A<6;++A)
		{
			FVector Axis(0.); Axis[A%3]=1.;
			const FVector SpinAxis=A>=3?Axis/Length:FVector::ZeroVector;
			const FVector X=Y.Angular?SpinAxis:(A<3?Axis:(SpinAxis^(Y.At-Center)));
			const double Value=Channel(Y.Basis.UnrotateVector(X),D.Mask)[K]*FMath::Sqrt(Y.Weight)/Y.Band;
			Peak=FMath::Max(Peak,FMath::Abs(Value));
			U[3*I+K].Add(Value);
		}
	}
	for (const auto& Q:Shape)
		for (int A=0;A<6;++A)
		{
			double D=0.;
			for (int I=0;I<U.Num();++I) D+=U[I][A]*Q[I];
			for (int I=0;I<U.Num();++I) U[I][A]-=D*Q[I];
		}
	if (Peak==0.) return;
	for (auto& X:U) if (UnitColumn(X,WholeBasis,Peak*(Committed.Rank?5.e-6:1.e-5))) WholeBasis.Add(MoveTemp(X));
	WholeRank=WholeBasis.Num();
}


// Freeze one real active set. Obtain all motor directions and the active
// row responses in panels on the integrator's mass factor. Impact samples
// are not extrapolated as sustained pressure.
void FControl::Predict(FScene& S,const FDrive& Drive,double H)
{
	Free=S.Step.Net;
	for (int J=0;J<Degrees;++J) Free[J]+=H*S.Tau[J];
	S.Step.PrescribedVelocity(S.Model,S.State,S.Rows,Free);
	Range.SetNum(Drive.Motors.Num());
	Lower.SetNum(Range.Num()); Upper.SetNum(Range.Num());
	Actuators.Reset();
	for (int M=0;M<Range.Num();++M)
	{
		const auto& Motor=Drive.Motors[M];
		const double Used=Drive.Actual[M];
		Range[M]=FMath::Max(Drive.High[M],-Drive.Low[M]);
		Lower[M]=Drive.Low[M]-Used;
		Upper[M]=Drive.High[M]-Used;
		if (Range[M]<=0. || Drive.Fractions.ContainsByPredicate([M](auto E){return E.Motor==M;}) ||
			!Motor.Gears.ContainsByPredicate([&](auto E){return Scale[E.Coordinate]>0. && !S.Step.Prescribed[E.Coordinate];})) continue;
		Actuators.Add(M);
	}
	LiveRows.Reset();
	for (int I=0;I<S.Rows.Num();++I)
	{
		const auto& R=S.Rows[I];
		if (R.J.IsEmpty()) continue;
		if (R.Category==FRow::ECategory::Limit && (R.Seed>0. || R.Bilateral || R.Dot(Free)<R.Target)) LiveRows.Add(I);
		if (R.Category!=FRow::ECategory::Contact || R.Arrival || R.Impact>0. || (R.Seed<=0. && R.Impulse<=0.)) continue;
		LiveRows.Add(I);
		for (int K=1;K<=2 && !R.Kinetic && S.Rows.IsValidIndex(I+K);++K)
			if (S.Rows[I+K].Category==FRow::ECategory::Friction) LiveRows.Add(I+K);
	}
	const int N=Actuators.Num(),P=LiveRows.Num();
	Response.SetNum(N+P);
	for (auto& R:Response) R.Init(0.,Degrees);
	for (int I=0;I<N;++I)
		for (auto E:Drive.Motors[Actuators[I]].Gears) Response[I][E.Coordinate]+=E.Ratio;
	for (int I=0;I<P;++I)
		for (auto E:S.Rows[LiveRows[I]].J) Response[N+I][E.Column]+=E.Value;
	S.Step.SolvePanel(S.Model,Response);
	Products+=Response.Num()+1;
	for (auto& Y:Samples)
	{
		for (int I=0;I<N;++I)
			Y.Freedom=FMath::Max(Y.Freedom,Read(Columns,Y,Response[I]).Size()*Range[Actuators[I]]);
	}
	Reactions.Init(0.,P*(1+N));
	PressureRows=P;
	// Unilateral rows use a projected multiplier. Differentiate only the
	// final supported branch; never pin a separating normal or a sliding
	// tangent. A finite slope preserves the compliance of a loaded surface.
	for (int Pass=0;Pass<5;++Pass) for (int I=0;I<P;++I)
	{
		const auto& R=S.Rows[LiveRows[I]];
		const auto& V=Response[N+I];
		const double K=R.Category==FRow::ECategory::Contact?FMath::Max(0.,R.SoftSlope):0.;
		const double D=R.Dot(V)+K;
		if (D<=1.e-14) continue;
		double& L=Reactions[I];
		const double Prev=L;
		L+=(R.Target-R.Dot(Free)-K*L)/D;
		if (R.Category==FRow::ECategory::Friction)
		{
			int Base=I-1;
			if (Base>=0 && S.Rows[LiveRows[Base]].Category==FRow::ECategory::Friction) --Base;
			const double Cap=Base<0?0.:S.Rows[LiveRows[Base]].MuStatic*Reactions[Base];
			// Both tangents consume one Coulomb disk. A square bound would
			// overstate diagonal grip by up to sqrt(2).
			const int Other=2*Base+3-I;
			if (Base<0 || !LiveRows.IsValidIndex(Other) || S.Rows[LiveRows[Other]].Category!=FRow::ECategory::Friction)
			{
				L=Prev;
				continue;
			}
			const double T=Reactions[Other];
			const double Norm=FMath::Sqrt(T*T+L*L);
			if (Norm>Cap && Norm>0.)
			{
				const double Factor=Cap/Norm;
				L*=Factor; Reactions[Other]*=Factor;
				const auto& U=Response[N+Other];
				for (int J=0;J<Degrees;++J) Free[J]+=U[J]*(Reactions[Other]-T);
			}
		}
		else if (!R.Bilateral) L=FMath::Max(0.,L);
		if (Prev!=L) for (int J=0;J<Degrees;++J) Free[J]+=V[J]*(L-Prev);
	}
	for (int Pass=0;Pass<3;++Pass) for (int I=0;I<P;++I)
	{
		const auto& R=S.Rows[LiveRows[I]];
		const auto& V=Response[N+I];
		if (!R.Bilateral && R.Category!=FRow::ECategory::Friction && Reactions[I]<=0.) continue;
		if (R.Category==FRow::ECategory::Friction)
		{
			int Base=I-1;
			if (Base>=0 && S.Rows[LiveRows[Base]].Category==FRow::ECategory::Friction) --Base;
			if (Base<0 || !LiveRows.IsValidIndex(Base+2) || Reactions[Base]<=0. ||
				FMath::Square(Reactions[Base+1])+FMath::Square(Reactions[Base+2])>=
				FMath::Square(.999*S.Rows[LiveRows[Base]].MuStatic*Reactions[Base])) continue;
		}
		const double K=R.Category==FRow::ECategory::Contact?FMath::Max(0.,R.SoftSlope):0.;
		const double D=R.Dot(V)+K;
		if (D<=1.e-14) continue;
		for (int A=0;A<N;++A)
		{
			double& L=Reactions[(A+1)*P+I];
			const double Delta=(-R.Dot(Response[A])-K*L)/D;
			L+=Delta;
			if (Delta!=0.) for (int J=0;J<Degrees;++J) Response[A][J]+=V[J]*Delta;
		}
	}
	BaseAcceleration.SetNum(Degrees);
	for (int J=0;J<Degrees;++J) BaseAcceleration[J]=(Free[J]-S.State.V[J])/H;
	Effect.SetNum(Samples.Num()*N);
	for (int I=0;I<Samples.Num();++I)
	{
		auto& Y=Samples[I];
		Y.FreeMotion=Read(Columns,Y,BaseAcceleration);
		const FVector Nrm=(Y.Use.Size()>1.e-8?Y.Use:Y.UseRate).GetSafeNormal();
		double Capacity=0.;
		for (int A=0;A<N;++A)
		{
			const int M=Actuators[A];
			auto& X=Effect[I*N+A];
			X=Read(Columns,Y,Response[A]);
			Y.Capacity=FMath::Max(Y.Capacity,X.Size()*Range[M]);
			const double DotN=Nrm|X;
			Capacity+=FMath::Max3(DotN*Lower[M],DotN*Upper[M],0.);
		}
		Y.BrakingScale=Capacity;
		// Constant-acceleration continuation is valid only to the next
		// velocity update. From there damp the tangent extrapolation;
		// the future desired poses themselves are always resampled.
		const double T=FMath::Min(H,Interval);
		for (int K=0;K<3;++K)
		{
			const double D=FMath::Min(Durations[K],FMath::Max(0.,Y.End-SampleTime));
			const double Dt=FMath::Min(D,T);
			const FVector Z=Y.FreeMotion*Dt*(D-.5*Dt);
			const double F=Durations[K]>0.?D/Durations[K]:0.;
			const FVector FutureGap=FMath::Lerp(Y.Error,Future[K][I],F);
			Y.Look[K]=FutureGap-Y.Projection-(Y.Rate-Y.UseRate)*D-Z;
		}
	}
}

void FControl::Classify(const FScene& S,double Time)
{
	Next.Init(FGate{},Sensors.Num());
	MaxRisk=BodyRisk=0.; NextCross=-1.;
	const double Dt=Committed.Last<0.?Interval:FMath::Max(0.,Time-Committed.Last);
	for (auto& Y:Samples)
	{
		if (Y.Duplicate) continue;
		const int Previous=Sensors[Y.Track].Preceding;
		FGate& W=Next[Y.Track]; W=Committed.Gates[Previous<0?Y.Track:Previous];
		W.Lifted=Y.Lifted; W.LogVelocity=Y.LogVelocity;
		const double D=Y.Use.Size()/Y.Band;
		Y.SignedSpeed=(Y.Use|Y.UseRate)/(Y.Band*FMath::Max(Y.Use.Size(),.1*Y.Band));
		const double Forward=FMath::Max(0.,Y.SignedSpeed*Y.Band);
		Y.Brake=D+(Y.BrakingScale>0.?Forward*Forward/(2.*Y.BrakingScale*Y.Band):0.);
		double V=D,T=0.;
		if (D>=1.) Y.Cross=Time;
		for (int K=0;K<3;++K)
		{
			const double Value=Y.Look[K].Size()/Y.Band;
			const double End=FMath::Min(Durations[K],FMath::Max(0.,Y.End-Time));
			if (Value>1. && V<=1. && Y.Cross<0.) Y.Cross=Time+T+(End-T)*(1.-V)/(Value-V);
			Y.Risk=FMath::Max(Y.Risk,Value);
			V=Value; T=End;
		}
		W.Forecast=Y.Look[0]+Y.Projection;
		W.ForecastAt=Time+Durations[0];
		const bool Growing=Y.SignedSpeed>0. || Y.Risk>D+.2;
		const bool Returning=V<.6 && Y.Risk<=FMath::Max(1.,D);
		W.On=D>1. && !Returning?W.On+Dt:0.;
		W.Off=D<.5 && Y.Risk<.8?W.Off+Dt:0.;
		const bool Emergency=(Y.Risk>=2. && Growing) || (Forward>0. && Y.Brake>1. && Y.Risk>1.);
		Y.Allowed=!Y.Uncertain && (Y.Capacity>1.e-10 || (Y.Absolute && WholeRank>0));
		if (!Y.Allowed) { W.Active=false; W.Level=0.; }
		else if (Emergency) W.Active=true;
		else if (Returning || W.Off>=.3*Horizon) W.Active=false;
		else if ((Y.Risk>1.25 && Growing) || W.On>=.2*Horizon) W.Active=true;
		const double Target=W.Active?Y.Weight*Y.Confidence*Smooth(FMath::Max(D,Y.Risk)-.5):0.;
		W.Level+=(Target-W.Level)*(1.-FMath::Exp(-Dt/((Target>W.Level?.12:.4)*Horizon)));
		Y.Level=W.Level*Smooth((Y.End-Time)/Protection);
		MaxRisk=FMath::Max(MaxRisk,Y.Risk);
		W.Excluded=Y.Projection;
		// Keep current implicit damping between decisions. The correction
		// for a protected direction must never become a held speed command.
		W.Slip=(Y.Rate-Y.UseRate).GetClampedToMaxSize(.35*Y.Band/Horizon);
		W.Track=Y.Allowed && !Y.Duplicate;
		if (Y.Absolute) BodyRisk=FMath::Max(BodyRisk,Y.Risk);
		if (Y.Cross>=0. && (NextCross<0. || Y.Cross<NextCross)) NextCross=Y.Cross;
	}
}



// The unassisted allocation already contains all ordinary tracking,
// passive return and deliberate effort. The optimizer can spend only the
// signed remainder. Quantities in this solve are SI or dimensionless.
void FControl::Plan(FScene& S,const FDrive& Drive,double H)
{
	const int N=Actuators.Num();
	const int D=Samples.Num();
	NextMotor.Init(0.,Drive.Motors.Num());
	PlanA=PlanW=FVector::ZeroVector;
	NextShape.Reset();
	NextCarrier=INDEX_NONE; CarrierBudget=0.; NextAuthorityEnd=-1.;
	if (!D) return;
	const double Dt=Committed.Last<0.?Interval:FMath::Max(LastTrial-Committed.Last,0.);
	const double Slew=FMath::Clamp(4.*Dt/ResponseTime,0.,1.);
	const double A0=Length/(ResponseTime*ResponseTime);
	TArray<FVector> Goal,Loss;
	TArray<double> W;
	Goal.SetNum(D); Loss.SetNum(D); W.SetNum(D);
	double Sum=0.,ExternalWeight=0.;
	const double TrackTime=Horizon;
	for (int I=0;I<D;++I)
	{
		const auto& Y=Samples[I];
		// Fit the acceleration at three future knots. The known left
		// speed belongs to the scene; an impact is never a motor request.
		const double Band=Y.Band/TrackTime/TrackTime;
		const FVector Accel=Y.FreeMotion;
		FVector Trend(0.);
		double Span=0.;
		for (int K=0;K<3;++K)
		{
			const double T=Durations[K];
			if (T<=1.e-6 || SampleTime+T>Y.End+1.e-9) continue;
			const double P=T/TrackTime;
			const FVector Dest=Future[K][I]-Y.Error-Y.Rate*T;
			Trend+=2.*P*Dest/(T*T);
			Span+=P;
		}
		if (Span>0.) Trend/=Span;
		const double Radius=Y.Angular?1.:Length;
		const double Limit=Radius*12./FMath::Square(ResponseTime);
		const FVector Change=(Trend+4.*(Y.Use+TrackTime*Y.UseRate)/FMath::Square(TrackTime)).GetClampedToMaxSize(Limit);
		Goal[I]=Change-Accel.GetClampedToMaxSize(Limit*.5);
		W[I]=Y.Duplicate || Y.Uncertain?0.:(Y.Level/(Band*Band));
		if (Y.Absolute) ExternalWeight=FMath::Max(ExternalWeight,Y.Level);
		Sum+=W[I];
	}
	if (!(Sum>0.)) return;
	TArray<double> X,Prev,Lo,Hi,Diagonal;
	X.Init(0.,N); Prev.Init(0.,N);
	Lo.SetNum(N); Hi.SetNum(N); Diagonal.Init(0.,N);
	Loss=Goal;
	for (int A=0;A<N;++A)
	{
		const int M=Actuators[A];
		const double Unit=Range[M];
		Prev[A]=Committed.Motors.IsValidIndex(M)?Committed.Motors[M]/Unit:0.;
		Lo[A]=FMath::Max(Lower[M]/Unit,FMath::Min(0.,Prev[A]-Slew));
		Hi[A]=FMath::Min(Upper[M]/Unit,FMath::Max(0.,Prev[A]+Slew));
		// A correction at an unrelated passive joint cannot be a
		// substitute for a direct effort on an explicitly selected port.
		double D2=.06;
		for (int I=0;I<D;++I) D2+=W[I]*Effect[I*N+A].SizeSquared()*Unit*Unit;
		Diagonal[A]=D2;
	}
	auto Internal=[&]()
	{
		for (int Pass=0;Pass<10;++Pass)
		{
			double Change=0.;
			for (int K=0;K<N;++K)
			{
				const int A=(Pass&1)?N-1-K:K;
				const double Unit=Range[Actuators[A]];
				double Grad=.05*Prev[A]-.06*X[A];
				for (int I=0;I<D;++I) Grad+=Unit*W[I]*(Loss[I]|Effect[I*N+A]);
				const double V=FMath::Clamp(X[A]+Grad/Diagonal[A],Lo[A],Hi[A]);
				const double Delta=V-X[A];
				if (Delta==0.) continue;
				Change=FMath::Max(Change,FMath::Abs(Delta));
				X[A]=V;
				for (int I=0;I<D;++I) Loss[I]-=Effect[I*N+A]*(Unit*Delta);
			}
			if (Change<1.e-4) break;
		}
	};
	auto Phi=[&](bool Absolute)
	{
		double Value=0.;
		for (int I=0;I<D;++I) if (!Absolute || Samples[I].Absolute) Value+=W[I]*Loss[I].SizeSquared();
		return Value;
	};
	Internal();
	const double Before=Phi(true);
	const double Total=Phi(false);
	MotorScore=Total; ExtraScore=Total;
	// Reject unsupported whole-tree work and uncertain coupling to a
	// free prop. Do not manufacture a supporting force on the prop.
	if (Bearing>0. && WholeRank && Committed.Confirmed && Committed.Rank==WholeRank &&
		!ContactObject && ExternalWeight>0. && Before>.1)
	{
		const double Budget=Bearing*ExternalWeight*Committed.Trust;
		TArray<double> Coeff;
		Coeff.Init(0.,WholeRank);
		TArray<FVector> Basis;
		Basis.SetNumZeroed(WholeRank*D);
		const TArray<double> X1=X;
		const auto L1=Loss;
		for (int B=0;B<WholeRank;++B)
		{
			const auto& U=WholeBasis[B];
			const FVector A(U[0],U[1],U[2]),W0(U[3],U[4],U[5]);
			for (int I=0;I<D;++I)
			{
				const auto& Y=Samples[I];
				if (!Y.Absolute) continue;
				const FVector Q=Y.Angular?W0/Length:A+(W0^(Y.At-Center))/Length;
				Basis[B*D+I]=Channel(Y.Basis.UnrotateVector(Q*A0),Sensors[Y.Track].Mask);
			}
		}
		for (int Pass=0;Pass<4;++Pass)
		{
			for (int B=0;B<WholeRank;++B)
			{
				const auto& U=WholeBasis[B];
				const double Old=((Committed.Acceleration|FVector(U[0],U[1],U[2]))+
					Length*(Committed.Alpha|FVector(U[3],U[4],U[5])))/A0;
				double G=.15*Old-.65*Coeff[B],Q=.65;
				for (int I=0;I<D;++I)
				{
					G+=W[I]*(Basis[B*D+I]|Loss[I]);
					Q+=W[I]*Basis[B*D+I].SizeSquared();
				}
				const double Target=FMath::Clamp(Coeff[B]+G/Q,FMath::Min(0.,Old-Slew),FMath::Max(0.,Old+Slew));
				const double Delta=Target-Coeff[B];
				for (int I=0;I<D;++I) Loss[I]-=Basis[B*D+I]*Delta;
				Coeff[B]=Target;
			}
			const double Magnitude=FMath::Sqrt(Dot(Coeff,Coeff));
			if (Magnitude>Budget)
				for (int B=0;B<WholeRank;++B)
				{
					const double Delta=Coeff[B]*(Budget/Magnitude-1.);
					for (int I=0;I<D;++I) Loss[I]-=Basis[B*D+I]*Delta;
					Coeff[B]+=Delta;
				}
		}
		const double NextScore=Phi(true);
		if (NextScore<Before*.95 && Phi(false)<=Total)
		{
			ExtraScore=Phi(false);
			for (int B=0;B<WholeRank;++B)
			{
				const auto& U=WholeBasis[B];
				PlanA+=FVector(U[0],U[1],U[2])*(A0*Coeff[B]);
				PlanW+=FVector(U[3],U[4],U[5])*(A0*Coeff[B]/Length);
			}
		}
		else { X=X1; Loss=L1; }
	}
	// The decision clock schedules fresh feedback, it does not close
	// the authored interval. Maintain the previous accepted authority
	// to the first real owner boundary, including the refreshing step.
	if (WholeRank>0)
	{
		for (const auto& Y:Samples) if (Y.Absolute && !Y.Uncertain && !Y.Duplicate && Y.End>LastTrial)
			NextAuthorityEnd=NextAuthorityEnd<0.?Y.End:FMath::Min(NextAuthorityEnd,Y.End);
	}
	// Translate the observable rigid motion to the mass centre before
	// computing a wrench. A carrier can lie an arbitrary distance from
	// the centre. Its linear feedback includes omega x (carrier-C).
	// A local joint or an unconstrained attitude never authorizes this.
	if (WholeRank==6 && Committed.Rank==6 && !ContactObject && ExternalWeight>0.)
	{
		const FSample* P=nullptr;
		const FSample* R=nullptr;
		for (const auto& Y:Samples) if (Y.Absolute && !Y.Uncertain && !Y.Duplicate &&
			Sensors[Y.Track].Mask==7 && S.Model.Links[Y.Node].Path.Num()==6)
		{
			if (Y.Angular) R=&Y; else P=&Y;
		}
		if (P && R && P->Node==R->Node)
		{
			const double Limit=Length/FMath::Square(CarrierTime)*FMath::Min(P->Weight,R->Weight);
			const double Ramp=FMath::Min(1.,FMath::Max(ExternalWeight,Smooth((LastTrial-Committed.SupportedAt)/Protection)));
			// Controller preview uses reference momentum only. It neither
			// attributes a start impulse to a motor nor authorizes flight.
			PlanA=PlanW=FVector::ZeroVector;
			NextCarrier=R->Node; CarrierBudget=Limit*Ramp;
			NextAuthorityEnd=FMath::Min(P->End,R->End);
		}
	}
	// Losing external support removes the resultant, not the ability to
	// redistribute momentum inside a driven assembly. The rigid field
	// and the shape field have separate expiry and evidence.
	if (Movable && !ContactObject)
	{
		// Only fully observed parent-relative rows with a real driven
		// coordinate participate. The shape policy never creates an
		// axis on a passive joint, a retained track or a free prop.
		NextShape.Init(FVector::ZeroVector,Degrees);
		for (const auto& T:Drive.Signals)
		{
			if (T.EffortOnly || T.RateOnly || T.Secondary || !Next.IsValidIndex(T.Track)) continue;
			const auto& V=Sensors[T.Track];
			const auto& Gate=Next[T.Track];
			if (!Gate.Track || V.Mask!=7 || V.Node<0 || V.Late ||
				V.Reference<0 || V.Reference!=S.Model.Links[V.Node].Parent) continue;
			const auto& Port=Drive.Ports[T.Port];
			for (int I=T.First;I<T.Last;++I)
			{
				const auto& Col=Drive.Observations[I];
				const int J=Col.Axis;
				if (!Col.Authorized || S.Step.Prescribed[J] || S.Model.Axes[J].Node!=V.Node ||
					S.Model.Axes[J].Slide==T.Angular || Gate.Level<NextShape[J].X ||
					!Port.Projection[J].ContainsByPredicate([&](auto P){return Actuators.Contains(P.Motor);})) continue;
				NextShape[J]=FVector(Gate.Level,V.End,0.);
			}
		}
	}
	for (int I=0;I<N;++I) NextMotor[Actuators[I]]=X[I]*Range[Actuators[I]];
}

// For a multi-axis observation minimise the mismatch in M + D. An
// unactuated or saturated coordinate prescribes effort, not motion.
// [M+D  M_:A; M_A:  0] [z;lambda] = [0;bound_A - (M a)_A].
// The motor change is M(a+z). Fixed axes can transmit reactions.
static bool LimitedInertia(const FScene& S,const FDrive& D,const FCoupledControl& C,int Offset,
	TConstArrayView<int> Scope,TConstArrayView<int> PortAt,TConstArrayView<double> Authority,
	TConstArrayView<double> Shape,TArray<double>& Effort)
{
	const FModel& Model=S.Model;
	const FStep& Step=S.Step;
	const int N=Shape.Num();
	TArray<double> Lo,Hi,M,Want;
	TArray<int8> Side;
	Lo.Init(0.,N); Hi.Init(0.,N); Side.Init(0,N);
	M.SetNumUninitialized(Model.Slots);
	const double H=Step.FactoredStep;
	Want.Init(0.,N);
	for (int I:Scope)
	{
		const auto& A=Model.Axes[I];
		const auto& Path=Model.Links[A.Node].Path;
		for (int J:Path)
		{
			if (J>I) break;
			const auto& B=Model.Axes[J];
			const int Slot=A.Offset+B.Depth;
			double K;
			if (Step.ArticulatedActive)
			{
				const auto& X=Step.CompositeColumn[I]; const auto& Y=Step.Columns[J];
				K=(X.Linear|Y.Linear)+(X.Angular|Y.Angular);
			}
			else K=Step.LeftMass[Slot];
			if (I==J) K+=H*(A.D+Step.CatchGain(I)+H*A.K);
			M[Slot]=K;
			Want[I]+=K*Shape[J];
			if (J<I) Want[J]+=K*Shape[I];
		}
		if (PortAt[I]<0) continue;
		const auto& Access=D.Ports[PortAt[I]].Projection[I];
		if (Access.Num()!=1) return false;
		const auto& P=Access[0];
		const auto& U=C.All[Offset+P.Motor];
		const auto& Motor=D.Motors[P.Motor];
		if (Motor.Gears.Num()!=1 || Motor.Gears[0].Coordinate!=I) return false;
		if (!(U.Rating>0. && U.Low<U.High) || P.Factor==0. ||
			D.Fractions.ContainsByPredicate([&](auto E){return E.Motor==P.Motor;})) continue;
		const double Base=D.Actual[P.Motor]/U.Rating;
		const double Width=.9*FMath::Sqrt(Authority[I])/P.Factor;
		const double X=Width*(U.Low-Base),Y=Width*(U.High-Base);
		Lo[I]=FMath::Min(0.,FMath::Min(X,Y));
		Hi[I]=FMath::Max(0.,FMath::Max(X,Y));
	}
	for (int I:Scope) if (!Step.Prescribed[I])
		Side[I]=Hi[I]<=Lo[I]?-1:Want[I]>Hi[I]?1:Want[I]<Lo[I]?-1:0;
	// A pure kinetic metric treats a rotation about a slender branch
	// as expendable. Add a same-joint cross-axis scale to the error of
	// observed weak directions only. Compare like units, never metres
	// and radians. This changes no rating, inertia or mechanical limit.
	TArray<double> Improve;
	Improve.Init(0.,N);
	for (int I:Scope) if (Authority[I]>0.)
	{
		const auto& A=Model.Axes[I];
		const double Own=M[A.Offset+A.Depth];
		double Peak=Own;
		for (int J:Model.Links[A.Node].Axes)
		{
			const auto& B=Model.Axes[J];
			if (B.Slide==A.Slide) Peak=FMath::Max(Peak,M[B.Offset+B.Depth]);
		}
		// Normalise using the ratio of axial and transverse inertia.
		// Equalising both makes the controller spend the whole swing
		// budget on a very light axis. The geometric mean still gives
		// each active direction a say, without inverting its weakness.
		Improve[I]=Authority[I]*FMath::Max(0.,FMath::Sqrt(FMath::Max(0.,Peak*Own))-Own);
	}
	struct FPairBlock
	{
		double A,B,C,D;
		FPairBlock Transpose() const {return {A,C,B,D};}
		FPairBlock operator*(const FPairBlock& R) const
		{
			return {A*R.A+B*R.C,A*R.B+B*R.D,C*R.A+D*R.C,C*R.B+D*R.D};
		}
		FVector2d operator*(const FVector2d& X) const {return {A*X.X+B*X.Y,C*X.X+D*X.Y};}
		void operator-=(const FPairBlock& R) {A-=R.A;B-=R.B;C-=R.C;D-=R.D;}
	};
	TArray<FPairBlock> Scratch;
	TArray<FVector2d> Z;
	Scratch.SetNumUninitialized(Model.Slots);
	Z.SetNumUninitialized(N);
	for (int Pass=0;Pass<7;++Pass)
	{
		// Group an acceleration and its effort multiplier at the same
		// node. Each pivot has one positive direction and, only for a
		// saturated motor, one negative direction. Inactive multipliers
		// are isolated unit rows. No fill outside the ancestral path.
		for (int I:Scope)
		{
			const auto& A=Model.Axes[I];
			const auto& Path=Model.Links[A.Node].Path;
			const bool Free=!Step.Prescribed[I];
			Z[I]={0.,Side[I]?(Side[I]<0?Lo[I]:Hi[I])-Want[I]:0.};
			for (int J:Path)
			{
				if (J>I) break;
				const int Slot=A.Offset+Model.Axes[J].Depth;
				const double K=Free && !Step.Prescribed[J]?M[Slot]:0.;
				Scratch[Slot]={K,Side[J]?K:0.,Side[I]?K:0.,0.};
			}
			auto& Pivot=Scratch[A.Offset+A.Depth];
			Pivot.A+=Free?Improve[I]:1.;
			if (!Side[I]) Pivot.D=-1.;
		}
		for (int L=Scope.Num()-1;L>=0;--L)
		{
			const int I=Scope[L];
			const auto& Axis=Model.Axes[I];
			const auto& Path=Model.Links[Axis.Node].Path;
			auto* Row=Scratch.GetData()+Axis.Offset;
			auto& Diag=Row[Axis.Depth];
			const double Det=Diag.A*Diag.D-Diag.B*Diag.C;
			if (!(Det<0.) || !FMath::IsFinite(Det)) return false;
			Diag={Diag.D/Det,-Diag.B/Det,-Diag.C/Det,Diag.A/Det};
			for (int J:Path)
			{
				if (J>=I) break;
				const auto& B=Model.Axes[J];
				const auto F=Row[B.Depth].Transpose()*Diag;
				Z[J]-=F*Z[I];
				auto* Dest=Scratch.GetData()+B.Offset;
				for (int K:Path)
				{
					if (K>J) break;
					const int Dp=Model.Axes[K].Depth;
					Dest[Dp]-=F*Row[Dp];
				}
			}
		}
		for (int I:Scope)
		{
			const auto& A=Model.Axes[I];
			const auto* Row=Scratch.GetData()+A.Offset;
			for (int J:Model.Links[A.Node].Path)
			{
				if (J>=I) break;
				Z[I]-=Row[Model.Axes[J].Depth]*Z[J];
			}
			Z[I]=Row[A.Depth]*Z[I];
		}
		Effort=Want;
		for (int I:Scope)
		{
			const auto& A=Model.Axes[I];
			const double* Row=M.GetData()+A.Offset;
			for (int J:Model.Links[A.Node].Path)
			{
				if (J>I) break;
				const double K=Row[Model.Axes[J].Depth];
				Effort[I]+=K*Z[J].X;
				if (J<I) Effort[J]+=K*Z[I].X;
			}
		}
		bool Changed=false;
		for (int I:Scope) if (Hi[I]>Lo[I])
		{
			if (!FMath::IsFinite(Effort[I])) return false;
			if (!Side[I])
			{
				if (Effort[I]>Hi[I]+1.e-9) Side[I]=1;
				else if (Effort[I]<Lo[I]-1.e-9) Side[I]=-1;
				else continue;
			}
			else if (-Side[I]*Z[I].Y>1.e-9) Side[I]=0;
			else continue;
			Changed=true;
		}
		if (!Changed) break;
	}
	for (int I:Scope) Effort[I]=FMath::Clamp(Effort[I],Lo[I],Hi[I]);
	return true;
}

// A sequence of fully specified relative motions also describes the
// displacement and orientation at the other end. When a local fold is
// blocked, minimize loss of that *composed* motion without prescribing
// a new world pin. Split at a fork, a passive link or a partial target.
void FControl::RecoverReach(const FScene& S,const FDrive& D,const FStep& Desired)
{
	if (!Pending || !Degrees || NextShape.Num()!=Degrees || ContactObject) return;
	const bool Old=Committed.Shape.Num()==Degrees;
	const bool LoadedRow=Barriers.ContainsByPredicate([](const FBarrier& B){return B.Internal;});
	if (NextCarrier<0 && !LoadedRow && (!Old || !Committed.Shape.ContainsByPredicate([](const FVector& V){return V.Z!=0.;}))) return;
	const auto& Links=S.Model.Links;
	TArray<int> Children,Slot;
	Children.Init(-1,Links.Num()); Slot.Init(-1,Degrees);
	for (int J:InScope) if (NextShape[J].Y>LastTrial && NextShape[J].Y>0.)
		Children[S.Model.Axes[J].Node]=0;
	for (int I=0;I<Links.Num();++I)
	{
		const int A=Links[I].Parent;
		if (Children[I]>=0 && A>=0 && Children[A]>=0) ++Children[A];
		if (Children[I]>=0 && A>=0 && Children[A]<0)
		{
			// A passive gap ends a branch even if a different child
			// happens to have a contiguous, fully authored channel.
			int P=A;
			while (P>=0 && Children[P]<0) P=Links[P].Parent;
			if (P>=0) Children[P]+=2;
		}
	}
	const double Dt=Committed.Last<0.?Interval:FMath::Max(0.,LastTrial-Committed.Last);
	TArray<int> Axes;
	TArray<double> Bias,Base,Unit,InverseRows,V;
	struct FSide
	{
		TArray<double,TInlineAllocator<12>> N,Direction;
		double Deficit=0.,Lambda=0.,Den=0.;
	};
	TArray<FSide> Pressure;
	for (int End=0;End<Links.Num();++End)
	{
		if (Children[End]<0 || Children[End]==1) continue;
		Axes.Reset();
		int B=End;
		double Span=0.;
		do
		{
			for (int J:Links[B].Axes)
				if (NextShape[J].Y>LastTrial && NextShape[J].Y>0. && !UntrustedAxes.Contains(J)) Axes.Add(J);
			const int Up=Links[B].Parent;
			if (Up<0 || Children[Up]!=1) break;
			Span+=Lengths[B];
			B=Up;
		} while (true);
		if (!(Span>1.e-8) || Axes.Num()<2) continue;
		const int N=Axes.Num();
		Unit.SetNumUninitialized(N); Base.SetNumUninitialized(N);
		for (int I=0;I<N;++I)
		{
			const int J=Axes[I]; Slot[J]=I;
			Unit[I]=FMath::Sqrt(Scale[J]);
			Base[I]=FMath::Clamp((Temp.Q[J]-S.State.Q[J])/Unit[I],-.7,.7);
		}
		Pressure.Reset();
		for (const auto& Row:Barriers) if (Row.Internal)
		{
			auto& Plane=Pressure.AddDefaulted_GetRef();
			Plane.N.Init(0.,N);
			for (const auto& E:Row.J) if (Slot[E.Column]>=0)
				Plane.N[Slot[E.Column]]+=Unit[Slot[E.Column]]*E.Value;
			Plane.Deficit=-Row.Gap;
			double Square=0.;
			for (int I=0;I<N;++I)
			{
				Plane.Deficit-=Plane.N[I]*Base[I];
				Square+=Plane.N[I]*Plane.N[I];
			}
			if (Square<1.e-16) Pressure.Pop(EAllowShrinking::No);
		}
		const bool Anchored=Barriers.ContainsByPredicate([&](const FBarrier& Row)
		{
			if (Row.Internal || !Row.Support) return false;
			for (const auto& E:Row.J) if (Slot[E.Column]>=0 && FMath::Abs(E.Value)>1.e-8) return true;
			return false;
		});
		for (int J:Axes) Slot[J]=-1;
		Bias.Init(0.,N);
		// Recompose the endpoint through its measured parent when the
		// whole path is authored, up to a presently observed rigid frame.
		// This cancels common carrier drift in the task, not in the body
		// state. A passive link breaks this inference. No pin is created.
		const FVector Tip=Desired.World[End].GetTranslation();
		FVector Travel(0.),Turn(0.);
		const int Parent=Links[B].Parent;
		if (!Anchored && NextCarrier>=0 && Parent>=0 && NextAuthorityEnd>LastTrial)
		{
			int Head=Parent;
			while (Head>=0 && Head!=NextCarrier)
			{
				const auto& Link=Links[Head];
				// Rigid intermediate frames have no independent coordinates.
				// Traversing one must not consume a control or break its path.
				if (Children[Head]<0 && (!Link.Axes.IsEmpty() || Link.Map>=0)) break;
				Head=Link.Parent;
			}
			if (Head==NextCarrier)
			{
				const auto& Frame=Desired.World[Parent];
				const auto& Current=S.Step.World[Parent];
				const FQuat Diff=Frame.GetRotation()*Current.GetRotation().Inverse();
				const FVector ToTip=Tip-Current.GetTranslation();
				const FVector Delta=Diff.RotateVector(ToTip)-(Tip-Frame.GetTranslation());
				// The branch is authored relative to a moving parent. Differentiate
				// the same rigid change of frame as the position correction. If
				// observation waits for position error alone, a fast branch can
				// already be resting on the scene before the next decision.
				const auto& RealV=S.Step.Velocity[Parent];
				const auto& WantV=Desired.Velocity[Parent];
				const FVector TipV=Desired.Velocity[End].At(Tip);
				const FVector ErrorW=WantV.Angular-Diff.RotateVector(RealV.Angular);
				const FVector DeltaV=Diff.RotateVector(TipV-RealV.At(Current.GetTranslation()))+
					(ErrorW^Diff.RotateVector(ToTip))-TipV+WantV.At(Frame.GetTranslation());
				const double Lead=FMath::Min(Interval,NextAuthorityEnd-LastTrial);
				const FVector Drift=Delta+(Lead*DeltaV).GetClampedToMaxSize(.08*Span);
				const FVector Here=S.Step.World[End].GetTranslation();
				const FVector Missing=Diff.RotateVector(Tip-Here);
				const FVector Left=Missing+Lead*((ErrorW^Missing)+Diff.RotateVector(TipV-S.Step.Velocity[End].At(Here)));
				const double LeftOver=FMath::Clamp((Left|Drift)/FMath::Max(1.e-12,Drift.SizeSquared()),0.,1.);
				const double Use=.7*LeftOver*Smooth(Drift.Size()/(.045*Span))*Smooth((NextAuthorityEnd-LastTrial)/Protection);
				Travel=Use*Drift.GetClampedToMaxSize(.18*Span);
				Turn=Use*(RotationLog(Diff)+Lead*ErrorW).GetClampedToMaxSize(.25);
			}
		}
		const bool Adjust=!Travel.IsNearlyZero(1.e-6) || Pressure.ContainsByPredicate([](const auto& P){return P.Deficit>1.e-6;});
		if (Adjust)
		{
			// Q = I + J' J. Six rank-one updates represent Q^-1 as
			// I - sum(v_i v_i'). Memory and work linear in branch length.
			InverseRows.Reset();
			auto Apply=[&](TConstArrayView<double> X,auto& Y)
			{
				Y.Reset(); Y.Append(X.GetData(),N);
				for (int K=0;K<InverseRows.Num();K+=N)
				{
					double R=0.;
					for (int I=0;I<N;++I) R+=X[I]*InverseRows[K+I];
					for (int I=0;I<N;++I) Y[I]-=R*InverseRows[K+I];
				}
			};
			TArray<double,TInlineAllocator<12>> RHS; RHS.Init(0.,N);
			TArray<double,TInlineAllocator<12>> Z;
			V.SetNumUninitialized(N);
			for (int K=0;K<6;++K)
			{
				for (int I=0;I<N;++I)
				{
					const auto& Col=Desired.Columns[Axes[I]];
					V[I]=Unit[I]*(K<3?Col.At(Tip)[K]*(16./Span):Col.Angular[K-3]*2.);
					RHS[I]+=V[I]*(K<3?Travel[K]*(16./Span):Turn[K-3]*2.);
				}
				Apply(V,Z);
				double Den=1.;
				for (int I=0;I<N;++I) Den+=Z[I]*V[I];
				const double Normalize=1./FMath::Sqrt(FMath::Max(1.,Den));
				for (double X:Z) InverseRows.Add(X*Normalize);
			}
			Apply(RHS,Bias);
			for (auto& P:Pressure)
			{
				Apply(P.N,P.Direction);
				for (int I=0;I<N;++I) P.Den+=P.N[I]*P.Direction[I];
			}
			// Displacement proposal only. The real velocity contacts, joint
			// stops, motor limits and support budget still govern this step.
			for (int K=0;K<6;++K)
			{
				double Peak=0.;
				for (auto& P:Pressure) if (P.Den>1.e-18)
				{
					double Residual=P.Deficit;
					for (int I=0;I<N;++I) Residual-=Bias[I]*P.N[I];
					const double Change=FMath::Max(-P.Lambda,Residual/P.Den);
					P.Lambda+=Change;
					Peak=FMath::Max(Peak,FMath::Abs(Change)*P.Den);
					for (int I=0;I<N;++I) Bias[I]+=Change*P.Direction[I];
				}
				if (Peak<1.e-6) break;
			}
		}
		double Extent=0.;
		for (double X:Bias) Extent=FMath::Max(Extent,FMath::Abs(X));
		// Keep short secondary branches from folding to cancel a small
		// change of their supporting frame. The local pose is authored too.
		const double Budget=.12+.43*Smooth(Span/Length);
		const double ScaleToChart=Extent>Budget?Budget/Extent:1.;
		const double Alpha=1.-FMath::Exp(-Dt/(Horizon*(Adjust?.18:.7)));
		for (int I=0;I<N;++I)
		{
			const int J=Axes[I];
			const double Prev=Old?Committed.Shape[J].Z:0.;
			const double X=FMath::Lerp(Prev,Unit[I]*ScaleToChart*Bias[I],Alpha);
			if (FMath::Abs(X)<1.e-5*Unit[I]) continue;
			NextShape[J].Z=X;
			NextShape[J].X=FMath::Max(NextShape[J].X,Smooth(FMath::Abs(X)/(.035*Unit[I])));
		}
	}
	for (const auto& T:D.Signals) if (!T.Secondary && !T.RateOnly && !T.EffortOnly &&
		Next.IsValidIndex(T.Track) && Next[T.Track].Track)
	{
		auto& Gate=Next[T.Track];
		for (int I=T.First;I<T.Last;++I)
		{
			const auto& Col=D.Observations[I];
			const int J=Col.Axis;
			if (Col.Authorized && S.Model.Axes[J].Node==Sensors[T.Track].Node && NextShape[J].Z!=0.)
				Gate.Level=FMath::Max(Gate.Level,NextShape[J].X);
		}
	}
}

// Add a parallel impedance on an existing observation. Port.Projection
// already converts SI effort to a fraction of the motor's rated effort.
// Use the allocator's implicit end velocity, including contact reactions,
// for both drives. Never hold a raw torque between controller updates.
bool FControl::Actuate(FScene& S,FDrive& D,FCoupledControl& C,const FMotionReference& Guide,FStep& Desired,double End)
{
	UsedMotor.Reset();
	Impedance.Reset(D.Signals.Num());
	if (!Authorized) return false;
	const auto& Gates=Pending?Next:Committed.Gates;
	const auto& Feed=Pending?NextMotor:Committed.Motors;
	if (Feed.Num()!=D.Motors.Num()) return false;
	const int Offset=C.All.IndexOfByPredicate([&](const auto& M){return M.Owner==&D;});
	if (Offset<0) return false;
	// Interpolate the same bounded trajectory as the prediction. Holding
	// (command minus guide) from the last planning instant gives a
	// spurious acceleration at every decision boundary.
	TArray<int> Unreliable;
	const bool Clean=Guide.Sample(S.Model,End,Temp,&Unreliable);
	Desired.Kinematics(S.Model,Temp);
	RecoverReach(S,D,Desired);
	const auto& Reach=Pending?NextShape:Committed.Shape;
	TArray<double> Cap;
	Cap.Init(0.,D.Motors.Num());
	for (const auto& Task:D.Signals)
	{
		if (Task.Secondary || Task.EffortOnly || Task.RateOnly || !Gates.IsValidIndex(Task.Track)) continue;
		const auto& Gate=Gates[Task.Track];
		if (!Gate.Track || Gate.Level<=0.) continue;
		const double Level=Envelope*Gate.Level*Smooth((Sensors[Task.Track].End-LastTrial)/Protection);
		if (!(Level>0.)) continue;
		const auto& Target=Sensors[Task.Track];
		if (!Target.Trackable || Target.Node<0) continue;
		if (!Clean && (Unreliable.IsEmpty() || Unreliable.ContainsByPredicate([&](int Col)
		{
			for (int K=Task.First;K<Task.Last;++K) if (D.Observations[K].Axis==Col) return true;
			return false;
		}))) continue;
		const auto& Port=D.Ports[Task.Port];
		double Denom=0.;
		for (int J=Task.First;J<Task.Last;++J)
		{
			const auto& Col=D.Observations[J];
			if (Col.Authorized) Denom+=Col.J.SizeSquared()*Scale[Col.Axis];
		}
		if (Denom<1.e-16) continue;
		const int First=C.Returns.Num();
		for (int J=Task.First;J<Task.Last;++J)
		{
			const auto& Col=D.Observations[J];
			if (!Col.Authorized) continue;
			const int Axis=Col.Axis;
			const double Inertia=S.Step.ResponseMass[Axis];
			if (!(Inertia>0.) || S.Step.Prescribed[Axis]) continue;
			const double W=4.74/Horizon;
			// The collective inertia request already carries the full
			// subtree. Do not turn that inertia ratio into an additional
			// directional gain on a fully observed local motor. In a
			// rotated chart it amplifies the wrong component at saturation.
			const bool Shaping=NewForce && Target.Reference>=0 && Target.Reference==S.Model.Links[Target.Node].Parent &&
				Target.Mask==7 && Committed.Shape.IsValidIndex(Axis) && Committed.Shape[Axis].X>0.;
			const double Gain=Shaping?1.:FMath::Min(8.,FMath::Sqrt(FMath::Max(1.,S.Step.Diagonal[Axis]/Inertia)));
			const double Metric=Level*Scale[Axis]/Denom*(Task.Angular?3.:1.);
			for (const auto& Map:Port.Projection[Axis])
			{
				const int M=Map.Motor;
				const auto& A=C.All[Offset+M];
				if (!(A.Low<A.High) || D.Fractions.ContainsByPredicate([M](auto E){return E.Motor==M;})) continue;
				const double Factor=Map.Factor*Metric*Gain*Inertia;
				C.Returns.Add({Offset+M,(Factor*W*W)*Col.J,(Factor*1.92*W)*Col.J});
				Cap[M]+=FMath::Abs(Map.Factor)*Level*Inertia*W*W*.035*FMath::Sqrt(Scale[Axis]);
			}
		}
		if (First==C.Returns.Num()) continue;
		auto& Term=Impedance.Add_GetRef(Task);
		const auto Left=Measure(Target,Target.Node,Target.Reference,S.Step);
		const auto Right=Target.Late?CommandReading(Target):Measure(Target,Target.Node,Target.Reference,Desired);
		bool Ambiguous=false;
		Term.Error=Channel(Difference(Right,Left,Target,Gate.Lifted,Ambiguous),Target.Mask);
		if (Ambiguous) { C.Returns.SetNum(First,EAllowShrinking::No); Impedance.Pop(EAllowShrinking::No); continue; }
		// Project out only the still incident component. A change of
		// direction, or closing the old gap, must not create a reverse goal.
		const double Den=Gate.Excluded.SizeSquared();
		FVector OffsetQ(0.);
		if (Target.Reference>=0 && Target.Reference==S.Model.Links[Target.Node].Parent &&
			Target.Mask==7 && !Target.Late && Reach.Num()==Degrees && !ContactObject)
			for (int I=Task.First;I<Task.Last;++I)
			{
				const auto& Col=D.Observations[I];
				if (Col.Authorized && S.Model.Axes[Col.Axis].Node==Target.Node)
					OffsetQ+=Col.J*Reach[Col.Axis].Z;
			}
		if (!OffsetQ.IsZero()) Term.Error+=OffsetQ;
		else if (Den>1.e-14)
			Term.Error-=Gate.Excluded*FMath::Clamp((Term.Error|Gate.Excluded)/Den,0.,1.);
		Term.Rate=Channel(Right.W-Left.W,Target.Mask)-Gate.Slip;
		const double A=Term.Error.SizeSquared(),T=.5*FMath::Sqrt(A);
		const double Coefficient=A<1.e-8?1./12.+A/720.:(1.-T/FMath::Tan(T))/A;
		C.Channels.Add({First,C.Returns.Num(),&D,&Term,Coefficient});
		const auto& Link=S.Model.Links[Target.Node];
		if (Target.Reference==Link.Parent && Target.Reference>=0 && !ContactObject && Target.Mask==7 &&
			Term.Last-Term.First>1 && Term.Last-Term.First<=3 && !Target.Late)
		{
			// A local drive is diagonal only in its mechanical response
			// basis.  A saturated coordinate cannot cancel the acceleration
			// due to the others. Protect the actual multi-axis velocity.
			FCoupledControl::FLocalControl Block;
			const double Dt=End-LastTrial,Omega=2.6/Horizon;
			Block.Goal=(Term.Error-Term.Speed*Dt)*Omega+Term.Rate;
			Block.Weight=Level;
			Block.Unit=Term.Angular?1.:Length;
			for (int K=Term.First;K<Term.Last;++K)
			{
				const auto& Col=D.Observations[K];
				const int J=Col.Axis;
				const auto& Map=Port.Projection[J];
				if (Map.Num()!=1 || !Col.Authorized || S.Step.Prescribed[J] || S.Model.Axes[J].Node!=Target.Node) continue;
				const int Motor=Map[0].Motor;
				const int Id=Motor+Offset;
				const auto& G=D.Motors[Motor].Gears;
				if (G.Num()!=1 || G[0].Coordinate!=J || C.All[Id].Low>=C.All[Id].High ||
					D.Fractions.ContainsByPredicate([Motor](auto F){return F.Motor==Motor;})) continue;
				const int Slot=Block.Count++;
				Block.Motor[Slot]=Id; Block.Axis[Slot]=J;
				Block.J[Slot]=Col.J;
				Block.Before[Slot]=C.Active[Id];
			}
			if (Block.Count==Term.Last-Term.First && !C.Local.ContainsByPredicate([&](const auto& B)
			{
				for (int J=0;J<B.Count;++J) for (int K=0;K<Block.Count;++K)
					if (B.Motor[J]==Block.Motor[K]) return true;
				return false;
			})) C.Local.Add(Block);
		}
	}
	if (Impedance.IsEmpty()) return false;
	UsedMotor=D.Actual;
	// Only local, observable shape rows may request the inertia term.
	// Two channels attached to one joint share a column, rather than
	// counting its descendant inertia twice.
	if (!ContactObject && S.Step.SupportedCholesky.IsEmpty())
	{
		TArray<double> Shape,AuthorityAxis;
		TArray<int> PortAt;
		Shape.Init(0.,Degrees); AuthorityAxis.Init(0.,Degrees); PortAt.Init(INDEX_NONE,Degrees);
		const double Dt=End-LastTrial;
		const double Omega=1.6/Horizon;
		for (const auto& Term:Impedance)
		{
			const auto& Sensor=Sensors[Term.Track];
			const auto& Gate=Gates[Term.Track];
			const double Level=Envelope*Envelope*Gate.Level*Smooth((Sensor.End-LastTrial)/Protection);
			if (Sensor.Reference<0 || Sensor.Node==Root || Level<=0.) continue;
			const auto& Link=S.Model.Links[Sensor.Node];
			if (Sensor.Reference!=Link.Parent) continue;
			const FVector Demand=(Term.Error-Dt*Term.Speed)*FMath::Square(Omega)+Term.Rate*(1.6*Omega);
			for (int I=Term.First;I<Term.Last;++I)
			{
				const auto& Col=D.Observations[I];
				const int J=Col.Axis;
				if (!Col.Authorized || S.Step.Prescribed[J] || S.Model.Axes[J].Node!=Sensor.Node ||
					Col.J.SizeSquared()<1.e-10 || S.Model.Axes[J].Slide==Term.Angular || Level<=AuthorityAxis[J]) continue;
				const double Limit=FMath::Sqrt(Scale[J])*FMath::Square(Omega)*.25;
				Shape[J]=FMath::Sqrt(Level)*FMath::Clamp((Col.J|Demand)/FMath::Max(1.,Col.J.SizeSquared()),-Limit,Limit);
				AuthorityAxis[J]=Level; PortAt[J]=Term.Port;
			}
		}
		// M is the same mass used in the accepted interval. Its long,
		// collective modes have a very different stiffness from the
		// reciprocal of a single-joint mobility.
		TArray<double> Effort;
		const bool Balanced=LimitedInertia(S,D,C,Offset,InScope,PortAt,AuthorityAxis,Shape,Effort);
		if (!Balanced && S.Step.ArticulatedActive) S.Step.AppliedInertia(S.Model,Shape,Effort);
		else if (!Balanced)
		{
			Effort.Init(0.,Degrees);
			for (int I:InScope)
			{
				const auto& Axis=S.Model.Axes[I];
				const auto& Path=S.Model.Links[Axis.Node].Path;
				const double* Coeff=S.Step.LeftMass.GetData()+Axis.Offset;
				for (int J:Path)
				{
					if (J>I) break;
					const double K=Coeff[S.Model.Axes[J].Depth];
					Effort[I]+=K*Shape[J];
					if (I!=J) Effort[J]+=K*Shape[I];
				}
			}
		}
		for (int J:InScope) if (PortAt[J]>=0)
			for (const auto& Projector:D.Ports[PortAt[J]].Projection[J])
			{
				const int M=Projector.Motor;
				if (D.Fractions.ContainsByPredicate([M](auto E){return E.Motor==M;})) continue;
				const auto& A=C.All[Offset+M];
				if (!(A.Low<A.High && A.Rating>0.)) continue;
				const double Used=D.Actual[M]/A.Rating;
				const double X=Projector.Factor*Effort[J];
				C.Input[Offset+M]+=Balanced?X:FMath::Clamp(FMath::Sqrt(AuthorityAxis[J])*X,.75*(A.Low-Used),.75*(A.High-Used));
			}
	}
	for (int M=0;M<Cap.Num();++M)
	{
		const double Rating=C.All[Offset+M].Rating;
		if (Rating>0.) C.Input[Offset+M]+=Envelope*FMath::Clamp(Feed[M]/Rating,-Cap[M],Cap[M]);
	}
	return true;
}

// Whole-tree work is a separate external port. Re-evaluate moment arms
// from the current accepted state, never a transform override.
// Redistribute part of the *same* assistance budget across explicitly
// driven directions. This is a game force on massive bodies, never another
// actuator, kinematic constraint, or displacement of a material witness.
// The rigid projection below removes its total force AND its total moment.
double FControl::Redistribute(const FScene& S,const FContactLaw& C,const FContactGeometry& G,double H,double Budget)
{
	if (Committed.Shape.Num()!=Degrees || !(Budget>0.)) return 0.;
	const auto& Model=S.Model;
	const auto& Step=S.Step;
	// Use the same 95% critical settling horizon as the tracking
	// impedance. For a linear reference solve the position and rate
	// feedback implicitly at t+h, not one lagged force per solver step.
	const double K=4.74/Horizon;
	const double D=K/FMath::Square(1.+H*K);
	TArray<double>& Motion=AppliedAxes;
	Motion.Init(0.,Degrees);
	bool Any=false;
	TArray<double> Radius;
	RequestSamples.SetNumZeroed(Degrees);
	Radius.Init(0.,Degrees);
	for (int J:InScope)
	{
		const FVector Access=Committed.Shape[J];
		if (Access.X<=0. || LastTrial>=Access.Y || UntrustedAxes.Contains(J)) continue;
		const double Error=Temp.Q[J]+Access.Z-S.State.Q[J];
		const double Span=FMath::Sqrt(Scale[J]);
		if (!Model.Axes[J].Slide && FMath::Abs(Error)>UE_DOUBLE_PI) continue;
		const double SpeedError=Temp.V[J]-S.State.V[J];
		const double Trend=Committed.DrivenAcceleration.IsValidIndex(J)?Committed.DrivenAcceleration[J]:0.;
		// Track the acceleration of the guide while the same powered
		// channel is active at both ends. The motor's delivered part
		// must not be supplied a second time.
		const double RequestedChange=UseGuideRate && LastTrial+H<=Access.Y ?
			(EndRate.V[J]-Temp.V[J])/H:0.;
		const double Need=FMath::Sign(RequestedChange)*FMath::Max(0.,FMath::Abs(RequestedChange)-
			FMath::Max(0.,FMath::Sign(RequestedChange)*Trend));
		const double Goal=Need+D*(K*Error+(2.+K*H)*SpeedError);
		// A saturated actuator can still produce the wrong acceleration
		// because of all the other axes carried by the same tree. Restore
		// only the opposed part of a currently requested movement. This
		// observer never measures impacts, locks, gravity, or passive loads.
		const double Base=.24*K*K*Span;
		const double Opposed=FMath::Clamp(-FMath::Sign(Goal)*Trend,0.,2.*Base)*Smooth(FMath::Abs(Goal)/Base);
		const double Max=Base+Opposed;
		const double Request=FMath::Clamp(Goal+FMath::Sign(Goal)*Opposed,-Max,Max)*Access.X*Smooth((Access.Y-LastTrial)/Protection);
		// Retain only accepted history, in the mechanical coordinates.
		// Withdraw a denied direction immediately. Never continue an
		// impulse with its old sign after release or an intent reversal.
		const double Old=Committed.AssistedAxes.IsValidIndex(J)?Committed.AssistedAxes[J]:0.;
		const double Rise=4.*Max*H/Protection;
		// Project a fraction of this request, never a new acceleration
		// inside the motor's full envelope. A zero or reversing request
		// must not become a fresh drive into a stop via another limb.
		Radius[J]=FMath::Clamp(Request,FMath::Min(0.,Old-Rise),FMath::Max(0.,Old+Rise));
		RequestSamples[J]={Error,SpeedError,Goal,Radius[J]};
		if (Radius[J]==0.) continue;
		Motion[J]=1.;
		Any=true;
	}
	if (!Any) return 0.;

	// a = diag(slewed request) x, 0 <= x <= 1. Protect actual
	// material-space rows in x, including opposing contributions.
	// Active faces grow monotonically. The origin is always feasible.
	TArray<double> Normal,Basis,RowUnit,Open;
	Normal.Init(0.,Degrees);
	auto Yield=[&](bool Equal)
	{
		RowUnit.Init(0.,Degrees);
		double Value=0.,Square=0.;
		for (int J:InScope)
		{
			const double Dn=Normal[J]*Radius[J];
			RowUnit[J]=Dn;
			Value+=Motion[J]*Dn;
			Square+=Dn*Dn;
		}
		if (Square<1.e-18) return;
		if (!Equal && Value>=-1.e-10)
		{
			Open.Append(RowUnit);
			return;
		}
		if (!Allocation::Protect(Basis,RowUnit)) return;
		double Drop=0.;
		for (int J:InScope) Drop+=Motion[J]*RowUnit[J];
		for (int J:InScope) Motion[J]-=Drop*RowUnit[J];
	};
	for (const auto& Q:Committed.Protected) if (Q.Until>LastTrial)
	{
		for (auto Pair:Q.Row) Normal[Pair.Key]=Pair.Value;
		Yield(true);
		for (auto Pair:Q.Row) Normal[Pair.Key]=0.;
	}
	for (const auto& P:C.History)
	{
		if (P.Impulse<=0.) continue;
		const int A=G.Proxies[P.A].Site,B=G.Proxies[P.B].Site;
		if (A!=Owner && B!=Owner) continue;
		// External support is allowed to take a different share of
		// load. Internal regions must not be squeezed together.
		if (A!=B) continue;
		for (int J:InScope) Normal[J]=0.;
		auto Add=[&](int Node,FVector X,double Weight,int Prefix)
		{
			for (int J:MakeArrayView(Model.Links[Node].Path).RightChop(Prefix))
				Normal[J]+=Weight*(P.N|Step.Columns[J].At(X));
			Step.DependentColumns(Model,Node,[&](int J,const FTwist& Axis,double Gain)
			{
				Normal[J]+=Weight*Gain*(P.N|Axis.At(X));
			});
		};
		// A common rigid motion cannot compress its own materials.
		// Use the same application point and relative columns as contact.
		FContactLaw::VisitMaterial(S,G.Proxies[P.A],G.Proxies[P.B],P.Interface,P.Skin,Add);
		Yield(false);
	}
	// A later normal may have consumed the outward part of a
	// separating request. Revisit only such rows; rank grows on every
	// successful correction. Scaling the feasible ray preserves all
	// homogeneous constraints and the original pointwise envelopes.
	bool Changed=true;
	while (Changed)
	{
		Changed=false;
		for (int I=0;I<Open.Num();I+=Degrees)
		{
			double V=0.;
			for (int J:InScope) V+=Open[I+J]*Motion[J];
			if (V>=-1.e-10) continue;
			RowUnit.Reset(); RowUnit.Append(Open.GetData()+I,Degrees);
			if (!Allocation::Protect(Basis,RowUnit)) continue;
			double Drop=0.;
			for (int J:InScope) Drop+=Motion[J]*RowUnit[J];
			for (int J:InScope) Motion[J]-=Drop*RowUnit[J];
			Changed=true;
		}
		// Setting a component to zero after projection could re-open
		// an incident normal. Add the violated face to the same basis.
		for (int AxisIndex:InScope) if (Motion[AxisIndex]<-1.e-10)
		{
			RowUnit.Init(0.,Degrees);
			RowUnit[AxisIndex]=1.;
			if (!Allocation::Protect(Basis,RowUnit)) continue;
			double Drop=0.;
			for (int J:InScope) Drop+=Motion[J]*RowUnit[J];
			for (int J:InScope) Motion[J]-=Drop*RowUnit[J];
			Changed=true;
		}
	}
	double Stretch=1.;
	for (int J:InScope) Stretch=FMath::Max(Stretch,FMath::Abs(Motion[J]));
	for (int J:InScope) Motion[J]=Radius[J]*(FMath::Max(0.,Motion[J])/Stretch);
	// Slew is a property of the requested acceleration, upstream of
	// the shared work and RMS budgets. Feeding back gain * request
	// instead would attenuate it once per subdivision (g^n), even for
	// a constant intention. Keep the projected, bounded request only.
	RequestedAxes=Motion;

	TArray<FTwist> Field;
	Field.SetNum(Parts.Num());
	FVector MassSum(0.),Moment(0.);
	for (int L=0;L<Parts.Num();++L)
	{
		const int I=Parts[L];
		const auto& B=Model.Bodies[I];
		const auto& X=Step.Centers[I];
		const FVector R=X.P-Center;
		auto& V=Field[L];
		for (int J:Model.Links[B.Bone].Path) V.Add(Step.Columns[J],Motion[J]);
		Step.DependentColumns(Model,B.Bone,[&](int J,const FTwist& Axis,double Gain){V.Add(Axis,Gain*Motion[J]);});
		V.Linear=V.At(X.P);
		MassSum+=B.Mass*V.Linear;
		Moment+=Inertia(B,X,V.Angular)+B.Mass*(R^V.Linear);
	}
	const auto Removed=FCentroidInertia(Model,Step,Parts,Center).Solve(Moment);
	if (!Removed) return 0.;
	const FVector SpinOffset=Removed.GetValue();
	const FVector Mean=MassSum/Mass;
	double Size=0.;
	for (int L=0;L<Parts.Num();++L)
	{
		const int I=Parts[L];
		const auto& B=Model.Bodies[I];
		const auto& X=Step.Centers[I];
		auto& V=Field[L];
		V.Linear-=Mean+(SpinOffset^(X.P-Center));
		V.Angular-=SpinOffset;
		Size+=B.Mass*V.Linear.SizeSquared()+(V.Angular|Inertia(B,X,V.Angular));
	}
	if (!(Size>1.e-18)) return 0.;
	const double RMS=FMath::Sqrt(Size/Mass);
	const double Gain=FMath::Min(1.,Budget/RMS);
	for (int J:InScope) Motion[J]*=Gain;
	for (int L=0;L<Parts.Num();++L)
	{
		const auto& B=Model.Bodies[Parts[L]];
		const auto& X=Step.Centers[Parts[L]];
		Applied[L].Force+=Gain*B.Mass*Field[L].Linear;
		Applied[L].Moment+=Gain*Inertia(B,X,Field[L].Angular);
	}
	return RMS*Gain;
}

void FControl::Load(FScene& S,const FContactLaw& Contacts,const FContactGeometry& Geometry,double H,const FMotionReference& Guide,FStep& Desired)
{
	Power=Work=Balance=FieldRms=0.;
	Applied.Reset(); AppliedAxes.Reset(); RequestedAxes.Reset(); UntrustedAxes.Reset();
	Braking=false; BrakePower=BrakeVertical=0.;
	ActAcceleration=ActAlpha=FVector::ZeroVector;
	RateEffort.Reset();
	if (!Authorized || !Committed.Permitted || !Movable || ContactObject) return;
	const bool CanCarry=Loaded && Bearing>0. && LastTrial+1.e-10<Committed.AuthorityEnd;
	const bool CanShape=Committed.Shape.Num()==Degrees &&
		Committed.Shape.ContainsByPredicate([this](const FVector& V){return V.X>0. && V.Y>LastTrial;});
	// Re-evaluate from the current sample. Due only triggers analysis
	// below; clearing the shape field here used to reset its slew
	// history once every control tick, depending on adaptive rounding.
	const bool MeasuredFrame=CanCarry && Committed.Carrier>=0 && Committed.CarrierLimit>0. &&
		Committed.Rank==6;
	const double GapTime=LastTrial-Committed.AnchorAt;
	const bool Coast=!CanCarry && !Loaded && Committed.Carrier>=0 && Committed.CarrierLimit>0. &&
		Committed.Rank==6 && Committed.AnchorAt>=0. && GapTime>=0. && GapTime<ResponseTime &&
		Committed.Carrier==Committed.AnchorRoot && LastTrial+H<Committed.AuthorityEnd && S.Gravity.SizeSquared()>1.e-12;
	if (!Coast && !CanShape && !MeasuredFrame && (!CanCarry || (Committed.Acceleration.IsZero() && Committed.Alpha.IsZero()))) return;
	const double E0=Mass*FMath::Square(Length/CarrierTime);
	const double Available=FMath::Min(1.,Committed.Charge+H/(4.*CarrierTime))*E0;
	const double MaxPower=FMath::Min(E0/CarrierTime,Available/H);
	FVector A=Committed.Acceleration,W=Committed.Alpha;
	if (!CanCarry) A=W=FVector::ZeroVector;
	// A decision authorizes a channel and its budget. Do not hold a
	// stale velocity error while the integrator changes step duration.
	const int Node=Committed.Carrier;
	bool Clean=Guide.Sample(S.Model,LastTrial,Temp,&UntrustedAxes);
	Clean|=!UntrustedAxes.IsEmpty();
	const FCentroidInertia Tensor(S.Model,S.Step,Parts,Center);
	auto Lever=[&](const FVector& Direction)
	{
		const double Norm2=Direction.SizeSquared();
		if (Norm2<1.e-18) return Length;
		const double R2=(Direction|Tensor.Apply(Direction))/(Mass*Norm2);
		return FMath::Sqrt(FMath::Max(R2,1.e-6*Length*Length));
	};
	FVector FlightL(0.);
	if (MeasuredFrame)
	{
		Desired.Kinematics(S.Model,Temp);
		FVector Target(0.),Speed(0.);
		for (int I:Parts)
		{
			const double F=S.Model.Bodies[I].Mass/Mass;
			Target+=F*Desired.Centers[I].P;
			Speed+=F*Desired.Centers[I].V;
		}
		// Feed-forward is the required change of momentum, not the
		// acceleration of the root link (internal swing can change that
		// with no external torque). Feedback uses the live attitude.
		const double K=4.74/CarrierTime;
		const double RealGain=2.+K*H;
		const double FactorPD=K/FMath::Square(1.+K*H);
		const FVector E=RotationLog(Desired.World[Node].GetRotation()*S.Step.World[Node].GetRotation().Inverse());
		const FVector V=Desired.Velocity[Node].Angular-S.Step.Velocity[Node].Angular;
		const auto Left=FMomentumFrame(S.Model,S.Step,Parts,Mass);
		const auto Right=FMomentumFrame(S.Model,Desired,Parts,Mass);
		const FVector DeltaL=(Right.Angular-Left.Angular)*(FactorPD*RealGain);
		// A rotation has the same available work as a translation of
		// equal RMS travel. Its moment arm is directional (a spin about
		// the long axis is not an end-over-end turnover).
		const double AvailableAccel=FMath::Min(Committed.CarrierLimit,Bearing*Length/FMath::Square(CarrierTime));
		auto Arrive=[&](const FVector& Error,double Capacity)
		{
			const double Delayed=Capacity*(.5*Interval);
			const double SpeedCap=FMath::Sqrt(Delayed*Delayed+Capacity*Error.Size())-Delayed;
			return (K*Error).GetClampedToMaxSize(RealGain*SpeedCap);
		};
		const FVector Command=Committed.FeedLinear+FactorPD*(Arrive(Target-Center,AvailableAccel)+RealGain*(Speed-AverageVelocity));
		FVector Angular=Committed.FeedTorque+.5*DeltaL+Tensor.Apply(FactorPD*(Arrive(E,AvailableAccel/Lever(E))+.5*RealGain*V));
		// Use feedback from sustained bearing, never collision impulses.
		// If the surface already supplies some requested acceleration,
		// do not command that part again. Limit the influence of a
		// delayed load on directions in which the target is already met.
		auto BearingShare=[](const FVector& Requested,const FVector& Sustained)
		{
			return FMath::Clamp((Requested|Sustained)/FMath::Max(1.e-16,Sustained.SizeSquared()),-.8,.8);
		};
		const FVector Down=S.Gravity.GetSafeNormal();
		const FVector Tangent=FVector::VectorPlaneProject(Committed.BearingForce,Down)/Mass;
		A=Command-BearingShare(Command,Tangent)*Tangent-.84*S.Gravity;
		Angular-=BearingShare(Angular,Committed.BearingMoment)*Committed.BearingMoment;
		W=Tensor.Solve(Angular).Get(FVector::ZeroVector);
	}
	// When an observed stance briefly unloads, a game author may
	// still be asking for the very same rigid frame. Use the last
	// loaded material point *in the reference* to distinguish this
	// from deliberately moving away from the supporting surface.
	// No lift, position servo, replacement contact or propulsion.
	else if (Coast && Clean && UntrustedAxes.IsEmpty())
	{
		Desired.Kinematics(S.Model,Temp);
		const FVector Up=-S.Gravity.GetSafeNormal();
		const double Gap=Committed.AnchorNormal|(Committed.Anchor.Position(Desired.World)-Committed.AnchorPlane);
		const double Band=.5*S.Gravity.Size()*CarrierTime*CarrierTime;
		const double Near=Smooth((Band-FMath::Max(0.,Gap))/(.5*Band));
		const double Gain=Near*Smooth((ResponseTime-GapTime)/Protection)*3./(CarrierTime+3.*H);
		const FMomentumFrame Left(S.Model,S.Step,Parts,Mass),Right(S.Model,Desired,Parts,Mass);
		FlightL=Left.Angular;
		const FVector Excess=FVector::VectorPlaneProject(Left.Velocity-Right.Velocity,Up);
		const FVector Twist=Tensor.Solve(Left.Angular-Right.Angular).Get(FVector::ZeroVector);
		// The available speed in the error direction also bounds the
		// brake. Do not drive through zero to match a reversed request.
		auto Dissipate=[&](const FVector& V,const FVector& P,const FVector& Momentum)
		{
			return -Gain*V*FMath::Clamp((V|P)/FMath::Max(1.e-18,V|Momentum),0.,1.);
		};
		A=Dissipate(Excess,Left.Velocity,Excess);
		W=Dissipate(Twist,Left.Angular,Tensor.Apply(Twist));
		Braking=!A.IsNearlyZero() || !W.IsNearlyZero();
	}
	// Never cancel the entire support on which the correction relies.
	const double G=S.Gravity.SizeSquared();
	if (G>1.e-12)
	{
		const double Lift=-(A|S.Gravity)/G;
		if (Lift>.86) A+=S.Gravity*(Lift-.86);
	}
	// Measure both the ceiling and slew with this same inertia.
	const double Radius=Length;
	auto Size2=[&](){return A.SizeSquared()+FMath::Max(0.,W|Tensor.Apply(W))/Mass;};
	if (CanCarry || Braking)
	{
		const double Ceiling=(Braking?1.:Bearing)*Length/FMath::Square(CarrierTime);
		const double CarryLimit=(MeasuredFrame || Braking)?FMath::Min(Committed.CarrierLimit,Ceiling):Ceiling;
		const double Norm=MeasuredFrame?FMath::Sqrt(Size2()):
			FMath::Sqrt(A.SizeSquared()+W.SizeSquared()*Radius*Radius);
		if (Norm>CarryLimit)
		{
			const double Q=CarryLimit/Norm;
			A*=Q; W*=Q;
		}
	}
	// Measure slew in physical time from the last *delivered* acceleration.
	// Retractions toward zero are always possible after a loss of authority.
	// An isolated unloaded numerical sample closes the port,
	// but does not erase the actuator slew state. Resume only within
	// one sensing interval, with the present load, budget and command.
	const bool Resume=CanCarry && MeasuredFrame && Committed.SlewAt>=0. &&
		LastTrial-Committed.SlewAt<Interval && Committed.SlewCarrier==Node;
	const double StepRatio=4.*(H+(Resume?FMath::Max(0.,LastTrial-Committed.SlewAt):0.))/CarrierTime;
	const double Increase=StepRatio*Length/(CarrierTime*CarrierTime);
	const double SpinRise=Increase/((MeasuredFrame || Braking)?Lever(W-(Resume?Committed.SlewAngular:Committed.AppliedAngular)):Length);
	for (int D=0;D<3;++D)
	{
		const double U=Resume?Committed.SlewLinear[D]:Committed.AppliedLinear[D];
		const double V=Resume?Committed.SlewAngular[D]:Committed.AppliedAngular[D];
		A[D]=FMath::Clamp(A[D],FMath::Min(0.,U-Increase),FMath::Max(0.,U+Increase));
		W[D]=FMath::Clamp(W[D],FMath::Min(0.,V-SpinRise),FMath::Max(0.,V+SpinRise));
	}
	if (Braking)
	{
		A=FVector::VectorPlaneProject(A,S.Gravity.GetSafeNormal());
		if ((A|AverageVelocity)>=0.) A=FVector::ZeroVector;
		if ((W|FlightL)>=0.) W=FVector::ZeroVector;
	}
	FVector Required(0.);
	Applied.SetNumZeroed(Parts.Num());
	double Whole=(MeasuredFrame || Braking)?Size2():A.SizeSquared()+W.SizeSquared()*Length*Length;
	if (CanShape && Clean)
	{
		const double Limit=Length/FMath::Square(CarrierTime);
		// Share a single mass-metric budget between the common and
		// zero-resultant parts. Do not starve a corrective direction
		// precisely when the rigid request happens to be saturated.
		const double Residual=FMath::Sqrt(FMath::Max(0.,Limit*Limit-Whole));
		UseGuideRate=Guide.Sample(S.Model,LastTrial+H,EndRate);
		FieldRms=Redistribute(S,Contacts,Geometry,H,FMath::Max(.55*Limit,Residual));
		if (Whole>0. && FieldRms>Residual)
		{
			const double Share=FMath::Sqrt(FMath::Max(0.,Limit*Limit-FieldRms*FieldRms)/Whole);
			A*=Share; W*=Share;
			Whole*=Share*Share;
		}
	}
	for (int K=0;K<Parts.Num();++K)
	{
		const int I=Parts[K];
		const auto& B=S.Model.Bodies[I];
		const auto& X=S.Step.Centers[I];
		const FVector Offset=X.P-Center;
		auto& L=Applied[K];
		L.Force+=B.Mass*(A+(W^Offset));
		const FVector Torque=Inertia(B,X,W);
		L.Moment+=Torque;
		Required+=Torque+B.Mass*(Offset^(W^Offset));
		Power+=(L.Force|X.V)+(L.Moment|S.Step.Velocity[B.Bone].Angular);
	}
	const double Max=Whole+FieldRms*FieldRms;
	if (Max<1.e-20) return;
	Generalized.Init(0.,Degrees);
	TArray<double> CarryInertia;
	CarryInertia.Init(0.,Degrees);
	double Factor=FMath::Min(Envelope,Length/(CarrierTime*CarrierTime*FMath::Sqrt(Max)));
	if (FMath::Abs(Power)>MaxPower) Factor=FMath::Min(Factor,.95*MaxPower/FMath::Abs(Power));
	for (int K=0;K<Parts.Num();++K)
	{
		const int I=Parts[K];
		const auto& X=S.Step.Centers[I];
		auto& L=Applied[K];
		L.Force*=Factor; L.Moment*=Factor;
		S.Loads[I].Force+=L.Force;
		S.Loads[I].Moment+=L.Moment;
		Delivered+=L.Force; DeliveredTorque+=L.Moment+((X.P-Center)^L.Force);
		// Accumulate the virtual work using the actual moment arms of
		// the loaded bodies, including prescribed and moving roots.
		const auto& Body=S.Model.Bodies[I];
		for (int J:S.Model.Links[Body.Bone].Path)
		{
			const auto& Axis=S.Step.Columns[J];
			const FVector Arm=Axis.At(X.P);
			CarryInertia[J]+=Body.Mass*Arm.SizeSquared()+(Inertia(Body,X,Axis.Angular)|Axis.Angular);
			Generalized[J]+=(L.Force|Axis.At(X.P))+(L.Moment|Axis.Angular);
		}
		S.Step.DependentColumns(S.Model,Body.Bone,[&](int J,const FTwist& Axis,double WeightAtAxis)
		{
			Generalized[J]+=WeightAtAxis*((L.Force|Axis.At(X.P))+(L.Moment|Axis.Angular));
		});
	}
	FieldRms*=Factor;
	for (double& V:AppliedAxes) V*=Factor;
	Power*=Factor;
	Work=Power*H;
	ActAcceleration=A*Factor; ActAlpha=W*Factor;
	if (Braking)
	{
		// The instantaneous common-mode work is distinct from the
		// powered zero-resultant field and the implicit joint rates.
		BrakePower=Mass*(ActAcceleration|AverageVelocity)+(ActAlpha|FlightL);
		BrakeVertical=Mass*(ActAcceleration|S.Gravity.GetSafeNormal());
	}
	Balance=FMath::Max((Delivered-A*(Factor*Mass)).Size(),(DeliveredTorque-Factor*Required).Size());
	NewForce=Factor>0.;
	// A displacement can be within bounds and still deflect an entire
	// chain as the support comes on. Integrate finite velocity feedback
	// *with* the unilateral rows. The only request is the part left by
	// the previous direction/impact projection. There is no root drive.
	if (NewForce && FieldRms>0. && !RequestedAxes.IsEmpty())
	{
		auto& TrackingRows=S.Step.RateLaw;
		if (TrackingRows.IsEmpty()) TrackingRows.Init(FVector2d::ZeroVector,Degrees);
		const double Omega=4.74/Horizon;
		double BoundPower=0.;
		for (int J:InScope)
		{
			const auto Access=Committed.Shape[J];
			if (!(Access.X>0. && LastTrial<Access.Y) || UntrustedAxes.Contains(J)) continue;
			const double InertiaAtAxis=CarryInertia[J];
			if (InertiaAtAxis<=0.) continue;
			const double D=InertiaAtAxis*Omega*Access.X*Smooth((Access.Y-LastTrial)/Protection);
			const double Target=S.State.V[J]+RequestedAxes[J]/(2.*Omega);
			TrackingRows[J]={D,Target};
			// max_v 0.5 b*(u-v)*(v_in+v) = b*(u+v_in)^2/8
			BoundPower+=D*FMath::Square(Target+S.State.V[J])*.125;
		}
		const double Reserve=FMath::Max(0.,MaxPower-FMath::Abs(Power));
		const double Share=BoundPower>0.?FMath::Min(Factor,Reserve/BoundPower):0.;
		for (int J:InScope) TrackingRows[J].X*=Share;
	}
}

void FControl::Commit(FScene& S,const FContactLaw& C,const FContactGeometry& Geometry,
	FStep& After,const FState& Left,const FDrive& Drive,double Time,double H)
{
	auto& M=Committed;
	if (!Authorized)
	{
		if (M.Permitted)
		{
			M.Permitted=false; M.Gates.Init(FGate{},Sensors.Num());
			M.Motors.Reset(); M.Last=M.Due=-1.; M.Acceleration=M.Alpha=FVector::ZeroVector;
			M.DrivenAcceleration.Reset(); M.Shape.Reset(); M.AssistedAxes.Reset(); M.Carrier=INDEX_NONE; M.CarrierLimit=0.; M.AuthorityEnd=-1.;
			M.AppliedLinear=M.AppliedAngular=FVector::ZeroVector;
			M.SlewAt=-1.; M.SlewCarrier=INDEX_NONE;
			M.AnchorAt=-1.; M.AnchorRoot=INDEX_NONE; M.Anchor.Bones.Reset();
			M.FeedLinear=M.FeedTorque=FVector::ZeroVector;
			M.BearingForce=M.BearingMoment=FVector::ZeroVector;
			M.LastLoad=-1.; M.PressureMean=M.Support=0.;
			M.Rank=M.Confirmed=0;
			Invalidate();
		}
		M.Charge=FMath::Min(1.,M.Charge+H/(4.*CarrierTime));
		return;
	}
	if (Pending)
	{
		// A forecast is evaluated exactly once, against its own accepted
		// right endpoint, in the measurement frame of the same task.
		// It includes the original actuation, known forces and current
		// reactions. Changes made by this decision remain observable.
		After.Kinematics(S.Model,S.State);
		PredictionError=0.;
		double RateError=0.;
		int Covered=0;
		for (const auto& Y:Samples)
		{
			if (Y.Duplicate || Y.Uncertain || Y.End+1.e-9<Time) continue;
			auto D=Sensors[Y.Track];
			if (D.Reference<0)
			{
				D.Frame.SetTranslation(D.Frame.GetTranslation()+H*D.FrameVelocity.At(D.Frame.GetTranslation()));
				D.Frame.SetRotation(ExpRotation(H*D.FrameVelocity.Angular)*D.Frame.GetRotation());
			}
			const FReading Real=Measure(D,Y.Node,D.Reference,After);
			FReading Estimated;
			Estimated.P=Y.BasePoint; Estimated.Q=Y.BaseRotation;
			Estimated.W=Y.BaseRate+Y.FreeMotion*H;
			Estimated=MoveReading(Estimated,H);
			bool Ambiguous=false;
			const auto Miss=Channel(Difference(Estimated,Real,D,FVector::ZeroVector,Ambiguous),D.Mask);
			if (Ambiguous) continue;
			PredictionError=FMath::Max(PredictionError,Miss.Size()/Y.Band);
			RateError=FMath::Max(RateError,Channel(Estimated.W-Real.W,D.Mask).Size()/Y.Band);
			++Covered;
		}
		if (Covered)
		{
			if (!M.Compared)
			{
				M.FirstForecastAt=SampleTime; M.FirstSuccessorAt=Time;
				M.FirstError=PredictionError; M.FirstRateError=RateError;
			}
			++M.Compared;
			M.LastError=PredictionError;
			M.MaxPredictionError=FMath::Max(M.MaxPredictionError,PredictionError);
			M.MaxRateError=FMath::Max(M.MaxRateError,RateError);
		}
		++M.Plans;
		for (int I=0;I<Next.Num();++I)
			if (M.Gates[I].Active!=Next[I].Active) ++M.Transitions;
		M.Gates=Next;
		M.Motors=NextMotor; M.Acceleration=PlanA; M.Alpha=PlanW;
		M.Shape=NextShape;
		M.Carrier=NextCarrier; M.CarrierLimit=CarrierBudget; M.AuthorityEnd=NextAuthorityEnd;
		const bool Lead=NextCarrier>=0 && LastTrial+Durations[1]<=M.AuthorityEnd+1.e-9;
		M.FeedLinear=Lead?LeadLinear:FVector::ZeroVector;
		M.FeedTorque=Lead?LeadTorque:FVector::ZeroVector;
		M.Predicted=MaxRisk;
		M.Confirmed=WholeRank==M.Rank?M.Confirmed+1:1;
		M.Rank=WholeRank;
		M.Last=LastTrial; M.Due=LastTrial+Interval;
		if (M.RiskAt<0. && NextCross>=0.) M.RiskAt=NextCross;
		for (const auto& Y:Samples)
		{
			M.PeakOffset=FMath::Max(M.PeakOffset,Y.Error.Size()/Y.Band);
			if (M.ActiveAt<0. && Y.Level>0.) M.ActiveAt=SampleTime;
		}
		M.Permitted=true;
	}
	if (NewForce)
	{
		for (int J:InScope) Power+=.5*Generalized[J]*(S.State.V[J]-Left.V[J]);
		if (!S.Step.RateLaw.IsEmpty())
		{
			RateEffort.Init(0.,Degrees);
			for (int J:InScope)
			{
				const double Force=S.Step.ReactionEffort(J,S.State.V[J]);
				Power+=.5*Force*(Left.V[J]+S.State.V[J]);
				RateEffort[J]=Force;
			}
		}
		Work=H*Power;
		M.LastPower=Power; M.LastBalance=Balance;
	}
	const double Limit=Mass*FMath::Square(Length/CarrierTime);
	if (Limit>0.) M.Charge=FMath::Max(0.,FMath::Min(1.,M.Charge+H/(4.*CarrierTime))-FMath::Abs(Work)/Limit);
	if (NewForce)
	{
		if (!ActAcceleration.IsZero() || !ActAlpha.IsZero()) ++M.AssistedSteps;
		else ++M.ShapeOnlySteps;
		if (Braking && (!ActAcceleration.IsZero() || !ActAlpha.IsZero())) ++M.BrakeSteps;
		M.LinearImpulse+=Delivered*H;
		M.AngularImpulse+=DeliveredTorque*H;
		M.PeakPower=FMath::Max(M.PeakPower,FMath::Abs(Power));
		M.PeakForce=FMath::Max(M.PeakForce,Delivered.Size());
		M.PeakTorque=FMath::Max(M.PeakTorque,DeliveredTorque.Size());
		M.FieldPeak=FMath::Max(M.FieldPeak,FieldRms);
		M.MaxBalance=FMath::Max(M.MaxBalance,Balance);
		M.Positive+=FMath::Max(0.,Work);
		M.Negative+=FMath::Min(0.,Work);
	}
	bool Corrected=false;
	for (int J=0;J<UsedMotor.Num();++J)
	{
		const double U=Drive.Actual[J]-UsedMotor[J];
		UsedMotor[J]=U;
		if (U==0.) continue;
		Corrected=true;
		double Speed=0.;
		for (const auto& E:Drive.Motors[J].Gears) Speed+=E.Ratio*.5*(S.State.V[E.Coordinate]+Left.V[E.Coordinate]);
		M.MotorWork+=U*Speed*H;
		const double Cap=FMath::Max(Drive.High[J],-Drive.Low[J]);
		if (Cap>0.) M.MotorRatio=FMath::Max(M.MotorRatio,FMath::Abs(Drive.Actual[J])/Cap);
	}
	if (Corrected) ++M.InternalSteps;
	M.Protected.RemoveAll([Time](const auto& E){return E.Until+Protection<=Time;});
	for (int Q=0;Q<C.MaterialRows().Num();++Q)
	{
		const auto& Point=C.MaterialRows()[Q];
		if (!Point.NewImpact || Point.Reentry || Point.Persisted || Point.Endpoint) continue;
		const auto& R=S.Rows[C.WitnessRow(Q)];
		if (R.Impact<=0.) continue;
		FProtection P;
		P.Generation=Point.State.IncidentGeneration;
		double N=0.;
		for (auto E:R.J) if (Scale[E.Column]>0.)
		{
			P.Row.Emplace(E.Column,E.Value); N+=Scale[E.Column]*E.Value*E.Value;
		}
		if (N<1.e-16) continue;
		for (auto& E:P.Row) E.Value/=FMath::Sqrt(N);
		const auto Same=[&](const FProtection& O)
		{
			if (P.Generation && P.Generation==O.Generation) return true;
			double D=0.;
			for (auto E:O.Row) for (auto F:P.Row) if (E.Key==F.Key) D+=Scale[E.Key]*E.Value*F.Value;
			return FMath::Abs(D)>.985;
		};
		if (M.Protected.ContainsByPredicate(Same)) continue;
		P.Until=Time+Protection;
		M.Protected.Add(MoveTemp(P)); M.Due=FMath::Min(M.Due,FMath::Max(Time,M.Last+Interval*.25)); ++M.ProtectedEvents;
	}
	if (NewForce)
	{
		const FVector Diff=(ActAcceleration-M.AppliedLinear)/H,SpinDiff=(ActAlpha-M.AppliedAngular)/H;
		const double Rise=FMath::Max(Diff.GetAbsMax(),Length*SpinDiff.GetAbsMax());
		M.PeakLoadSlope=FMath::Max(M.PeakLoadSlope,Rise);
	}
	else if (!M.AppliedLinear.IsZero() || !M.AppliedAngular.IsZero()) ++M.Withdrawals;
	M.AppliedLinear=ActAcceleration; M.AppliedAngular=ActAlpha;
	if (Loaded && EntryBearing>0. && !ContactObject && M.Carrier>=0 && M.Rank==6 && LastTrial<M.AuthorityEnd)
	{
		M.SlewAt=Time; M.SlewCarrier=M.Carrier;
		M.SlewLinear=ActAcceleration; M.SlewAngular=ActAlpha;
	}
	else if (ContactObject || M.Carrier<0 || M.Rank!=6 || LastTrial>=M.AuthorityEnd) M.SlewAt=-1.;
	if (NewForce && FieldRms>0.) M.AssistedAxes=RequestedAxes;
	else M.AssistedAxes.Reset();
	if (NewForce && M.Shape.Num()==Degrees && !ContactObject)
	{
		TArray<double> Accel;
		Accel.Init(0.,Degrees);
		for (int I=0;I<Drive.Motors.Num();++I)
		{
			if (!Drive.Actual.IsValidIndex(I) || Drive.Actual[I]==0.) continue;
			if (Drive.Fractions.ContainsByPredicate([I](auto F){return F.Motor==I;})) continue;
			for (const auto& E:Drive.Motors[I].Gears) Accel[E.Coordinate]+=E.Ratio*Drive.Actual[I];
		}
		S.Step.Solve(S.Model,Accel);
		if (M.DrivenAcceleration.Num()!=Degrees) M.DrivenAcceleration.Init(0.,Degrees);
		const double Mix=1.-FMath::Exp(-H/(.12*Horizon));
		for (int J:InScope)
		{
			auto& A=M.DrivenAcceleration[J];
			if (M.Shape[J].X<=0. || M.Shape[J].Y<=Time) A=0.;
			else A+=Mix*(Accel[J]-A);
		}
	}
	else M.DrivenAcceleration.Reset();
	Support(S,C,Geometry);
	FVector Wrench(0.),Moment(0.);
	double Strongest=0.;
	const FLoadPatch* Pad=nullptr;
	if (ContactObject || M.Carrier<0 || M.Carrier!=M.AnchorRoot || Time>=M.AuthorityEnd) M.AnchorAt=-1.;
	if (Loaded && !ContactObject)
	{
		for (const auto& P:C.History)
		{
			if (!(P.ConfirmedForce>0.) || P.Impact>0. || P.Impulse<=0. || P.Dt<=0.) continue;
			const int A=Geometry.Proxies[P.A].Site,B=Geometry.Proxies[P.B].Site;
			const int Orientation=int(B==Owner)-int(A==Owner);
			if (!Orientation || S.Sites[Orientation>0?A:B].Mode==EBase::Free) continue;
			const double Sustained=FMath::Min(P.ConfirmedForce,P.Impulse/P.Dt);
			const FVector Force=(Sustained*Orientation)*(P.N+P.Shear/P.Impulse);
			Wrench+=Force; Moment+=(P.Interface-Center)^Force;
			const double Lift=-Orientation*(P.N|S.Gravity);
			if (S.Sites[Orientation>0?A:B].Mode==EBase::Fixed && Lift>0. && Sustained*Lift>Strongest)
			{
				Strongest=Sustained*Lift;
				Pad=&P;
			}
		}
	}
	if (Pad && M.Carrier>=0 && M.Rank==6)
	{
		const bool Right=Geometry.Proxies[Pad->B].Site==Owner;
		M.Anchor=Pad->Skin[int(Right)];
		if (M.Anchor.Bones.IsEmpty())
			M.Anchor.Bones.Add({Geometry.Proxies[Right?Pad->B:Pad->A].Node,Right?Pad->LocalB:Pad->LocalA,1.});
		M.AnchorNormal=Right?Pad->N:-Pad->N;
		M.AnchorPlane=Pad->Interface;
		M.AnchorAt=Time;
		M.AnchorRoot=M.Carrier;
	}
	const double MixBearing=Loaded && !ContactObject?1.-FMath::Exp(-H/Interval):1.;
	M.BearingForce+=(Wrench-M.BearingForce)*MixBearing;
	M.BearingMoment+=(Moment-M.BearingMoment)*MixBearing;
	const bool HasLoad=Loaded && LoadRatio>0.;
	const double Pressure=FMath::Min(2.,LoadRatio);
	// Use elapsed seconds, including low-pressure samples. The filter
	// cannot license a load after separation or in unsupported flight.
	if (M.LastLoad<0. || Time-M.LastLoad>Interval) M.PressureMean=Pressure;
	else M.PressureMean+=(Pressure-M.PressureMean)*(1.-FMath::Exp(-H/(.35*Interval)));
	if (HasLoad) M.LastLoad=Time;
	Bearing=HasLoad?Smooth((M.PressureMean-.02)/.13):0.;
	if (Bearing>0.)
	{
		if (M.SupportedAt<0.) M.SupportedAt=Time;
		M.PressureSeconds+=H;
	}
	else if (M.Support>0.) ++M.PressureLost;
	if (Bearing>0. && M.Support==0.) M.Due=FMath::Min(M.Due,FMath::Max(Time,M.Last+.25*Interval));
	if (!Loaded || Time-M.LastLoad>Interval) M.Acceleration=M.Alpha=FVector::ZeroVector;
	M.Support=Bearing; M.PeakSupport=FMath::Max(M.PeakSupport,LoadRatio);
}

void FControl::Report(FJsonObject& Out) const
{
	const auto& M=Committed;
	Out.SetNumberField(TEXT("reference_length_m"),Length);
	Out.SetNumberField(TEXT("mass_kg"),Mass);
	Out.SetNumberField(TEXT("accepted_plans"),M.Plans);
	Out.SetNumberField(TEXT("computed_plans"),double(Plans));
	Out.SetNumberField(TEXT("response_products"),double(Products));
	Out.SetNumberField(TEXT("barriers"),double(BarrierCount));
	Out.SetNumberField(TEXT("first_forecast_crossing_s"),M.RiskAt);
	Out.SetNumberField(TEXT("first_eligible_s"),M.ActiveAt);
	Out.SetNumberField(TEXT("first_external_support_s"),M.SupportedAt);
	Out.SetNumberField(TEXT("external_support_s"),M.PressureSeconds);
	Out.SetNumberField(TEXT("peak_support_ratio"),M.PeakSupport);
	Out.SetNumberField(TEXT("support_lost"),M.PressureLost);
	Out.SetNumberField(TEXT("protected_events"),M.ProtectedEvents);
	Out.SetNumberField(TEXT("transitions"),M.Transitions);
	Out.SetNumberField(TEXT("peak_motor_fraction"),M.MotorRatio);
	Out.SetNumberField(TEXT("peak_offset_bands"),M.PeakOffset);
	Out.SetNumberField(TEXT("first_prediction_error_bands"),M.FirstError);
	Out.SetNumberField(TEXT("max_prediction_error_bands"),M.MaxPredictionError);
	Out.SetNumberField(TEXT("compared_successors"),M.Compared);
	Out.SetNumberField(TEXT("first_prediction_from_s"),M.FirstForecastAt);
	Out.SetNumberField(TEXT("first_prediction_to_s"),M.FirstSuccessorAt);
	Out.SetNumberField(TEXT("first_rate_error_bands_s"),M.FirstRateError);
	Out.SetNumberField(TEXT("max_rate_error_bands_s"),M.MaxRateError);
	Out.SetNumberField(TEXT("max_carrier_change_m_s3"),M.PeakLoadSlope);
	Out.SetNumberField(TEXT("withdrawals"),M.Withdrawals);
	Out.SetNumberField(TEXT("internal_steps"),M.InternalSteps);
	Out.SetNumberField(TEXT("external_steps"),M.AssistedSteps);
	Out.SetNumberField(TEXT("shape_only_steps"),M.ShapeOnlySteps);
	Out.SetNumberField(TEXT("unload_brake_steps"),M.BrakeSteps);
	Out.SetNumberField(TEXT("positive_j"),M.Positive);
	Out.SetNumberField(TEXT("negative_j"),M.Negative);
	Out.SetNumberField(TEXT("motor_delta_work_j"),M.MotorWork);
	Out.SetNumberField(TEXT("max_balance_error"),M.MaxBalance);
	Out.SetNumberField(TEXT("peak_force_n"),M.PeakForce);
	Out.SetNumberField(TEXT("peak_torque_nm"),M.PeakTorque);
	Out.SetNumberField(TEXT("peak_power_w"),M.PeakPower);
	Out.SetNumberField(TEXT("peak_distribution_m_s2"),M.FieldPeak);
	Out.SetNumberField(TEXT("energy_fraction"),M.Charge);
	Vec(Out,TEXT("impulse_ns"),M.LinearImpulse);
	Vec(Out,TEXT("angular_impulse_nms"),M.AngularImpulse);
}

void FControl::Record(FJsonObject& Out,const FModel& Model,const FStep& Real,const FState& State,
	const FMotionReference& Reference,double Time,const FDrive& Drive,const TArray<FString>& Names) const
{
	Out.SetNumberField(TEXT("sample_s"),SampleTime);
	Out.SetNumberField(TEXT("rank"),Committed.Rank);
	// The impulse belongs to the interval entered on the left.
	// Post-step support can already have released at its right end.
	Out.SetNumberField(TEXT("entry_support_ratio"),EntryLoad);
	Out.SetNumberField(TEXT("entry_support_weight"),EntryBearing);
	Out.SetBoolField(TEXT("entry_free_counterpart"),EntryCounterpart);
	Out.SetNumberField(TEXT("support_ratio"),LoadRatio);
	Out.SetNumberField(TEXT("support_weight"),Committed.Support);
	Out.SetNumberField(TEXT("available_work_fraction"),Committed.Charge);
	Out.SetBoolField(TEXT("unload_brake"),Braking);
		if (Braking)
		{
			Out.SetNumberField(TEXT("unload_brake_power_w"),BrakePower);
			Out.SetNumberField(TEXT("unload_brake_gravity_n"),BrakeVertical);
		}
	Out.SetNumberField(TEXT("risk_bands"),Committed.Predicted);
	Out.SetNumberField(TEXT("gates"),Committed.Transitions);
	Out.SetNumberField(TEXT("barrier_count"),Barriers.Num());
	Out.SetNumberField(TEXT("impact_directions"),Committed.Protected.Num());
	Out.SetNumberField(TEXT("pressure_rows"),PressureRows);
	Out.SetNumberField(TEXT("authority_end_s"),Committed.AuthorityEnd);
	if (Committed.Carrier>=0)
	{
		Vec(Out,TEXT("preview_linear_m_s2"),Committed.FeedLinear);
		Vec(Out,TEXT("preview_torque_nm"),Committed.FeedTorque);
	}
	Out.SetNumberField(TEXT("next_decision_s"),Committed.Due);
	Out.SetNumberField(TEXT("prediction_error_bands"),Committed.LastError);
	Out.SetNumberField(TEXT("projection_update"),MaxStationarity);
	Out.SetNumberField(TEXT("projection_infeasibility"),MaxConstraintResidual);
	Out.SetBoolField(TEXT("permitted"),Committed.Permitted);
	Out.SetBoolField(TEXT("free_counterpart"),ContactObject);
	Vec(Out,TEXT("linear_m_s2"),ActAcceleration);
	Out.SetNumberField(TEXT("internal_cost"),MotorScore);
	Out.SetNumberField(TEXT("external_cost"),ExtraScore);
	Out.SetNumberField(TEXT("extra_power_w"),Power);
	Vec(Out,TEXT("extra_force_n"),Delivered);
	Vec(Out,TEXT("extra_torque_nm"),DeliveredTorque);
	Out.SetNumberField(TEXT("distribution_m_s2"),FieldRms);
	Out.SetNumberField(TEXT("permission_factor"),Envelope);
	if (NewForce)
	{
		// A bounded summary identifies where assistance acts. The full
		// per-mass forces are already in the mechanical replay.
		double Sum=0.,Max=0.;
		int Winner=INDEX_NONE;
		for (int I=0;I<Applied.Num();++I)
		{
			const auto& L=Applied[I];
			const double Score=FMath::Sqrt(L.Force.SizeSquared()+L.Moment.SizeSquared()/(Length*Length));
			if (Score>Max) {Max=Score;Winner=I;}
			Sum+=Score;
		}
		Out.SetNumberField(TEXT("load_magnitude_sum_n"),Sum);
		if (Winner>=0)
		{
			const int Node=Model.Bodies[Parts[Winner]].Bone;
			if (Names.IsValidIndex(Node)) Out.SetStringField(TEXT("dominant_load_node"),Names[Node]);
			Vec(Out,TEXT("dominant_force_n"),Applied[Winner].Force);
			Vec(Out,TEXT("dominant_moment_nm"),Applied[Winner].Moment);
		}
	}
	auto Delta=MakeShared<FJsonObject>();
	for (int I=0;I<UsedMotor.Num();++I)
	{
		const auto& Gear=Drive.Motors[I].Gears;
		const int Axis=Gear.Num()==1?Gear[0].Coordinate:INDEX_NONE;
		if (UsedMotor[I]==0. && (!Drive.BeforeSurface.IsValidIndex(I) || Drive.BeforeSurface[I]==Drive.Actual[I]) && !(NewForce && AppliedAxes.IsValidIndex(Axis) && AppliedAxes[Axis]!=0.)) continue;
		auto D=MakeShared<FJsonObject>();
		D->SetNumberField(TEXT("before"),Drive.Actual[I]-UsedMotor[I]);
		D->SetNumberField(TEXT("delta"),UsedMotor[I]);
		D->SetNumberField(TEXT("after"),Drive.Actual[I]);
		if (Drive.BeforeSurface.IsValidIndex(I)) D->SetNumberField(TEXT("before_surface"),Drive.BeforeSurface[I]);
		D->SetNumberField(TEXT("requested"),Drive.RequestedMotor[I]);
		D->SetNumberField(TEXT("min"),Drive.Low[I]); D->SetNumberField(TEXT("max"),Drive.High[I]);
		if (Axis>=0)
		{
			const int J=Axis;
			if (Committed.Shape.IsValidIndex(J))
			{
				D->SetNumberField(TEXT("shape_authority"),Committed.Shape[J].X);
				D->SetNumberField(TEXT("shape_end_s"),Committed.Shape[J].Y);
				if (Committed.Shape[J].Z!=0.) D->SetNumberField(TEXT("composed_offset"),Committed.Shape[J].Z);
			}
			if (NewForce && AppliedAxes.IsValidIndex(J))
			{
				D->SetNumberField(TEXT("distributed_acceleration"),AppliedAxes[J]);
				if (RequestedAxes.IsValidIndex(J))
				{
					D->SetNumberField(TEXT("projected_acceleration"),RequestedAxes[J]);
					if (RequestSamples.IsValidIndex(J))
					{
						const auto& X=RequestSamples[J];
						D->SetNumberField(TEXT("entry_error"),X.Position);
						D->SetNumberField(TEXT("entry_rate_error"),X.Speed);
						D->SetNumberField(TEXT("tracking_acceleration"),X.Servo);
						D->SetNumberField(TEXT("slewed_acceleration"),X.BeforeProjection);
					}
				}
			}
			if (NewForce && Generalized.IsValidIndex(J))
				D->SetNumberField(TEXT("load_coordinate_effort"),Generalized[J]);
			if (NewForce && RateEffort.IsValidIndex(J) && RateEffort[J]!=0.)
				D->SetNumberField(TEXT("rate_feedback_effort"),RateEffort[J]);
		}
		Delta->SetObjectField(Drive.Motors[I].Id,D);
	}
	Out.SetObjectField(TEXT("motor_delta"),Delta);
	Vec(Out,TEXT("angular_rad_s2"),ActAlpha);
	if (Real.World.IsValidIndex(Root))
	{
		Vec(Out,TEXT("actual_base_m"),Real.World[Root].GetTranslation());
		Vec(Out,TEXT("actual_base_w"),Real.Velocity[Root].Angular);
	}
	TArray<TSharedPtr<FJsonValue>> Goals;
	for (const auto& Y:Samples)
	{
		if (Y.Duplicate) continue;
		auto O=MakeShared<FJsonObject>();
		O->SetNumberField(TEXT("goal"),Y.Goal);
		O->SetStringField(TEXT("node"),Names[Y.Node]);
		O->SetStringField(TEXT("unit"),Y.Angular?TEXT("rad"):TEXT("m"));
		O->SetBoolField(TEXT("absolute"),Y.Absolute);
		O->SetNumberField(TEXT("band"),Y.Band);
		O->SetNumberField(TEXT("risk_bands"),Y.Risk);
		O->SetNumberField(TEXT("cross_s"),Y.Cross);
		O->SetNumberField(TEXT("weight"),Y.Level);
		O->SetNumberField(TEXT("motor_free"),Y.Freedom);
		O->SetNumberField(TEXT("motor_supported"),Y.Capacity);
		O->SetNumberField(TEXT("braking"),Y.BrakingScale);
		O->SetStringField(TEXT("eligibility"),Y.Uncertain?TEXT("reference_uncertain"):Y.Capacity>1.e-10?TEXT("actuator"):
			!Y.Absolute?TEXT("relative_only"):!WholeRank?TEXT("unobserved_global"):!Committed.Support?TEXT("no_support"):TEXT("supported"));
		Vec(*O,TEXT("command_minus_reference"),Y.AuthorError);
		Vec(*O,TEXT("error"),Y.Error);
		Vec(*O,TEXT("rate"),Y.Rate);
		Vec(*O,TEXT("usable"),Y.Use);
		Vec(*O,TEXT("projected_out"),Y.Projection);
		const TCHAR* Sources[]={TEXT("joint_bound"),TEXT("fixed"),TEXT("surface"),TEXT("impact"),TEXT("slide"),TEXT("recovery")};
		for (int K=0;K<6;++K) if (Y.Blocked[K].SizeSquared()>1.e-14) Vec(*O,Sources[K],Y.Blocked[K]);
		if (Y.TrustClip.SizeSquared()>1.e-14) Vec(*O,TEXT("trust_box"),Y.TrustClip);
		Vec(*O,TEXT("fit_residual"),Y.Residual);
		Vec(*O,TEXT("usable_rate"),Y.UseRate);
		Vec(*O,TEXT("predicted_error"),Y.Look[0]);
		Goals.Add(MakeShared<FJsonValueObject>(O));
	}
	Out.SetArrayField(TEXT("observations"),MoveTemp(Goals));
}
}
