#include "Domains/Animation/BoneAuthoring/Preview/UeAgentPhysicalAttachments.h"
#include "UeAgentAssetEdit.h"
namespace UE::UAI::BoneAuthoring::Dynamics
{
using namespace Input;
namespace Attachment
{
static FTransform ToSI(FTransform T)
{
	T.SetTranslation(T.GetTranslation()*.01);
	return T;
}
static FTransform ToUE(FTransform T)
{
	T.SetTranslation(T.GetTranslation()*100.);
	return T;
}
static FTransform Between(const FTransform& A,const FTransform& B)
{
	const auto R=B.GetRotation().Inverse();
	return FTransform((R*A.GetRotation()).GetNormalized(),R.RotateVector(A.GetTranslation()-B.GetTranslation()));
}
}

void FAttachment::Target(const FScene& Scene,FRational Time,FTransform& Transform,FTwist& Motion) const
{
	if (To>=0)
	{
		Transform=OnB*Scene.Step.World[To];
		Motion=Scene.Step.Velocity[To];
	}
	else if (ComponentSite>=0)
	{
		Scene.Sites[ComponentSite].Sample(Time,Transform,Motion);
		Transform=OnB*Transform;
	}
	else if (!ReferenceTrack.Times.IsEmpty()) ReferenceTrack.Sample(Time,Transform,Motion);
	else { Transform=OnB; Motion={}; }
}

void FAttachments::Approach(const FParticipant& Part,const FScene& Scene,FRational At,FRational End,
	double H,double Horizon,const TMap<FIntVector,double>& Correction,TArray<FObservationRow>& Goals) const
{
	// Minimum squared acceleration to arrive after T with *free* entry
	// velocity. For n equal implicit steps, the last-position row is
	// h^2 [n,n-1,...,1]. Its minimum norm solution gives the first
	// velocity increment -6h(e+T v)/((T+h)(2T+h)). Re-evaluate this on
	// every accepted state and every real retry, including moving frames.
	const auto& W=Scene.Step;
	const auto& Model=Scene.Model;
	for (const auto& L:Links)
	{
		const auto& C=L.Input;
		if (!C.ExplicitLock || C.Keep || !(At<C.Window.Begin)) continue;
		const double T=C.Window.Begin.AsDouble()-At.AsDouble();
		if (T<H*.999999 || T>Horizon || (L.Group>=0 && !Part.Groups[L.Group].Contains(C.Window.Begin))) continue;
		const auto X=L.OnA*W.World[L.From];
		const FVector P=X.GetTranslation();
		FTransform Ref;
		FTwist V;
		L.Target(Scene,At,Ref,V);
		const auto Relative=Attachment::Between(X,Ref);
		const auto U=Ref.GetRotation().Inverse();
		const FVector Angle=RotationLog(Relative.GetRotation()*L.Rest.GetRotation().Inverse());
		const FVector Offset=Relative.GetTranslation()-L.Rest.GetTranslation();
		for (int Spin=0;Spin<=int(C.Orientation);++Spin)
		{
			auto Read=[&](const FTwist& Twist)
			{
				FVector D=U.RotateVector(Spin?Twist.Angular:Twist.At(P));
				if (Spin)
				{
					const double A2=Angle.SizeSquared(),Theta=FMath::Sqrt(A2);
					const double K=A2<1.e-8?1./12.+A2/720.:(1.-.5*Theta/FMath::Tan(.5*Theta))/A2;
					D+=K*(Angle^(Angle^D))-.5*(Angle^D);
				}
				return D;
			};
			const FVector Speed=Read(W.Velocity[L.From])-Read(V);
			const FVector Gap=Spin?Angle:Offset;
			FVector DV=(-6.*H/((T+H)*(2.*T+H)))*(Gap+T*Speed);
			// With two independent remaining increments we can also slow
			// down before capture. Add the final-velocity row to the same
			// discrete least-squares problem. Fade its weight in the last
			// few milliseconds; a real residual speed belongs to the impact.
			if (T>2.*H)
			{
				const auto Stop=(-H/(T*(T+H)))*(6.*Gap+(4.*T-2.*H)*Speed);
				DV+=FMath::Clamp((T-2.*H)/(.25*Horizon),0.,1.)*(Stop-DV);
			}
			for (int K=0;K<3;++K)
			{
				if (!Spin && !(C.Axes&(1<<K))) continue;
				FObservationRow G;
				G.Value=DV[K];
				// The nonlinear correction changes a requested acceleration
				// only on the final interval, never the link's actual rest.
				if (End==C.Window.Begin && !Correction.IsEmpty())
					G.Value+=Correction.FindRef(FIntVector(Owner,int(&L-Links.GetData()),3*Spin+K))/H;
				G.Weight=T;
				W.RelativeColumns(Model,L.From,L.To,[&](int Axis,const FTwist& Motion,double Sign)
				{
					const double S=Sign*Read(Motion)[K];
					if (S!=0.) G.J.Add({Axis,S});
				});
				if (G.J.Num()) Goals.Add(MoveTemp(G));
			}
		}
	}
}

bool FAttachments::Prepare(const FParticipant& Part,FScene& Scene,int Site)
{
	const auto& Rig=Scene.Sites[Site];
	const auto& P=*Part.Program;
	const auto& Tree=P.Skeleton;
	const auto& Def=*Tree.Physical;
	Owner=Site;
	Base=Rig.Base;
	auto Bad=[&](const FString& S) {return Scene.Bad(Rig.Alias,TEXT("participants"),S);};
	for (const auto& C:Part.Contacts)
	{
		auto& Link=Links.AddDefaulted_GetRef();
		Link.Input=C;
		Link.From=Scene.Resolve(Rig.Alias,C.Bone);
		if (Link.From<0) return Bad(TEXT("Contact source is absent from the physical mechanism."));
		Link.OnA=Attachment::ToSI(C.From);
		Link.OnB=Attachment::ToSI(C.Reference.Anchor);
		Link.Rest=Attachment::ToSI(C.Offset);
		if (C.Material) for (const auto& Term:C.Material->Terms)
			Link.Supports.Add(Scene.Resolve(Rig.Alias,Term.Bone));
		switch (C.Reference.Kind)
		{
		case EReferenceKind::SequenceWorld: break;
		case EReferenceKind::Component: Link.ComponentSite=Site; break;
		case EReferenceKind::SameTreeBone:
			Link.To=Scene.Resolve(Rig.Alias,C.Reference.Bone);
			if (Link.To<0) return Bad(TEXT("Contact target bone is absent from the physical mechanism."));
			break;
		default:
			Link.To=Scene.Resolve(C.Reference.Binding,C.Reference.Bone);
			if (Link.To<0)
			{
				auto& Track=Link.ReferenceTrack;
				Track.Mode=EBase::Prescribed;
				for (auto T:Part.Times)
				{
					FTransform X;
					if (!Scene.Snap.ReferenceWorld(C.Reference,Scene.Snap.Times.FindChecked(T),{},X))
						return Bad(TEXT("No measured boundary for ")+C.Reference.Binding);
					Track.Times.Add(T);
					Track.Frames.Add(Attachment::ToSI(X));
				}
			}
			break;
		}
		NeedsProof|=C.ExplicitLock && !C.Keep;
		HasRows|=C.ExplicitLock;
	}
	for (const auto& G:P.Geometry)
	{
		if (G.Kind!=EGeometryRule::SupportAnchor) continue;
		const int B=P.Geometry[G.Support].Bones[2];
		auto& A=Links.AddDefaulted_GetRef();
		A.From=Rig.Nodes.FindChecked(Tree.Bones[B].Frame.Name);
		A.Input.Window={Part.Times[0],Part.Times.Last()};
		A.Input.Axes=7;
		A.Input.Orientation=A.Input.ExplicitLock=true;
		A.Input.Bone=Tree.Bones[B].Frame.Name;
		A.Input.Source=G.Source;
		A.Group=G.Group;
		A.OnA=A.Rest=FTransform::Identity;
		FTransform Ref=G.Anchor;
		if (G.bReferenceAnchor)
		{
			Ref=FTransform::Identity;
			for (int K=B;K>=0;K=Tree.Bones[K].Parent) Ref*=Tree.Bones[K].Frame.ReferenceLocal;
		}
		A.OnB=Attachment::ToSI(Ref);
		if (!G.bWorldAnchor || G.bReferenceAnchor) A.OnB*=Rig.Component;
		HasRows=true;
	}
	// A skeleton-retargeted translation is prescribed by the native player.
	// Carry this identity into the same physical solve as other boundaries.
	for (const auto& Fixed:Part.NativeTranslations)
		for (int I:Def.ByBone[Fixed.Field.Bone])
		{
			const auto& C=Def.Coordinates[I];
			if (C.Component!=Fixed.Field.Component || !C.IsLinear()) continue;
			auto& D=Prescribed.AddDefaulted_GetRef();
			D.Joint=I;
			D.Window={Part.Times[0],Part.Times.Last()};
			D.Values.Init(Fixed.Value.Slide[C.Dimension]*.01,Part.Times.Num());
			HasRows=true;
		}
	for (const auto& K:Part.Retained)
	{
		const auto* B=Tree.IndexByName.Find(K.Bone);
		if (!B) return Bad(TEXT("A retained bone no longer exists."));
		for (int I:Def.ByBone[*B])
		{
			const auto& C=Def.Coordinates[I];
			const bool Quat=Tree.Bones[*B].Frame.Rotation==EJointRotation::Orientation && !C.IsLinear();
			if (ComponentName(Quat ? EJointComponent::Orientation : C.Component)!=K.Component) continue;
			auto& D=Prescribed.AddDefaulted_GetRef();
			D.Joint=I;
			D.Window=K.Window;
			for (const auto T:Part.Times)
			{
				const auto& Sample=Scene.Snap.Times.FindChecked(T).Poses.FindChecked(Rig.Alias);
				const int Track=Part.ToTrack[*B];
				if (!Sample.NativeLocal.IsValidIndex(Track)) return Bad(TEXT("A retained channel needs its actual source track."));
				FPoseResidual Residual;
				FJointCoordinates Q;
				FString Why;
				if (!ReadLocalPose(Tree.Bones[*B].Frame,Sample.NativeLocal[Track],Q,Residual,Why)) return Bad(Why);
				if (Quat) D.Angles.Add(Q.Orientation);
				else D.Values.Add((C.IsLinear() ? Q.Slide : Q.Rotation)[C.Dimension]*C.ToSI());
			}
			HasRows=true;
		}
	}
	return true;
}

bool FAttachments::Certificates(const FParticipant& Part,FScene& Scene,FRational At,TConstArrayView<FJointCoordinates> Pose)
{
	if (!NeedsProof) return true;
	const auto& P=*Part.Program;
	Solve::Hard::FFrame Frame;
	Frame.At=At;
	Frame.ComponentWorld=Attachment::ToUE(Scene.Step.World[Base]);
	for (int I=0;I<Part.Groups.Num();++I) if (Part.Groups[I].Contains(At)) Frame.Influence.ActiveRuleGroups.Add(I);
	for (const auto& S:Part.Signals) Frame.Signals.Add(S.Name,S.Value(At));
	for (const auto& L:Links)
	{
		const auto& C=L.Input;
		if (!C.ExplicitLock || C.Keep || !C.Window.Contains(At) || C.Reference.Kind==EReferenceKind::Component) continue;
		if (C.Reference.Kind==EReferenceKind::ExternalBinding || C.Reference.Kind==EReferenceKind::ExternalBone)
		{
			// An object free to move is never an immutable endpoint certificate.
			if (L.To>=0 && (!Scene.Model.Links[L.To].Path.IsEmpty() || Scene.Model.Links[L.To].Chain>=0)) continue;
			FTransform Ref;
			FTwist V;
			L.Target(Scene,At,Ref,V);
			Frame.ConfirmedReferences.Add(Frame.Contacts.Num(),Attachment::ToUE(Ref));
		}
		Frame.Contacts.Add(C);
	}
	if (!Frame.Contacts.Num()) return true;
	Solve::FGoalPose Entry(P);
	for (int I=0;I<Pose.Num();++I) Entry.Rules.SetPose(I,Pose[I]);
	Solve::Hard::FPlan Plan;
	if (!Solve::Hard::FPlan::Compile(P,Frame,Entry,{},Plan,Scene.Issue)) return false;
	if (!Plan.CertifiedLockConflict) return true;
	const auto& C=*Plan.CertifiedLockConflict;
	Scene.Issue={TEXT("animation_certified_lock_conflict"),C.Detail+TEXT(" / ")+FString::Join(C.OtherSource,TEXT(".")),C.Source};
	Scene.Issue.File=TEXT("animation.hjson");
	return false;
}

FString FAttachments::ErrorAt() const
{
	if (Links.IsValidIndex(WorstLink)) return FString::Join(Links[WorstLink].Input.Source,TEXT("."))+
		FString::Printf(TEXT(".%s_%c"),WorstChannel>=3?TEXT("rotation"):TEXT("position"),TEXT('x')+WorstChannel%3);
	return FString::Printf(TEXT("prescribed[%d]"),WorstAxis);
}

bool FAttachments::Rows(const FParticipant& Part,FScene& Scene,TConstArrayView<int32> Map,
	FRational At,FRational End,double H,bool Trial,TArray<FRow>& Out)
{
	Error=0.;
	if (!Trial) {Incoming.Reset();IncomingKeys.Reset();}
	WorstAxis=WorstLink=WorstChannel=INDEX_NONE;
	const auto& World=Scene.Step;
	const auto& State=Scene.State;
	const auto& Model=Scene.Model;
	for (auto& L:Links)
	{
		const auto& C=L.Input;
		L.Live=C.Window.Contains(At) && (L.Group<0 || Part.Groups[L.Group].Contains(At));
		if (!L.Live) continue;
		const auto X=L.OnA*World.World[L.From];
		FTransform Ref;
		FTwist V;
		L.Target(Scene,Trial?End:At,Ref,V);
		const auto T=Attachment::Between(X,Ref);
		if (!L.Captured && !Trial && C.Keep) { L.Rest=T; L.Captured=true; }
		if (!C.ExplicitLock) continue;
		const auto& U=World.Velocity[L.From];
		const FVector P=X.GetTranslation();
		const auto R=Ref.GetRotation().Inverse();
		const auto DX=T.GetTranslation()-L.Rest.GetTranslation();
		const auto DR=RotationLog(T.GetRotation()*L.Rest.GetRotation().Inverse());
		if (!Trial)
		{
			const int Index=int(&L-Links.GetData());
			if (!LockEntries.Contains(Index))
			{
				auto& Entry=LockEntries.FindOrAdd(Index);
				Entry.Start=At.AsDouble();
				Entry.Step=H;
				Entry.Offset=DX;
				Entry.Relative=R.RotateVector(U.At(P)-V.At(P));
				for (int K=0;K<3;++K) if (!(C.Axes&(1<<K))) Entry.Offset[K]=Entry.Relative[K]=0.;
				if (C.Orientation)
				{
					Entry.Angle=DR;
					Entry.Spin=R.RotateVector(U.Angular-V.Angular);
				}
				Entry.Reached=!PrepareApproach || C.Keep ||
					FMotionResolution::EntryRatio(Entry.Offset.Size(),Entry.Angle.Size())<=1.;
			}
		}
		const auto* IncomingPose=LockEntries.Find(int(&L-Links.GetData()));
		const bool Await=IncomingPose && !IncomingPose->Reached;
		const bool Aim=PrepareApproach && !Trial && !C.Keep && IncomingPose && IncomingPose->Start==At.AsDouble();
		if (Await && !Aim) continue;
		for (int Spin=0;Spin<=int(C.Orientation);++Spin)
		{
			auto Measure=[&](const FTwist& S){return R.RotateVector(Spin?S.Angular:S.At(P));};
			const FVector Actual=Measure(U)-Measure(V);
			FVector Gap=Spin?DR:DX;
			if (!Spin) for (int K=0;K<3;++K) if (!(C.Axes&(1<<K))) Gap[K]=0.;
			if (!Await && Gap.SizeSquared()>Error*Error)
			{
				Error=Gap.Size();
				WorstLink=int32(&L-Links.GetData());
				const FVector A=Gap.GetAbs();
				WorstChannel=Spin*3+(A.X>=FMath::Max(A.Y,A.Z)?0:A.Y>=A.Z?1:2);
			}
			for (int K=0;K<3;++K)
			{
				if (!Spin && !(C.Axes&(1<<K))) continue;
				auto& Row=Out.AddDefaulted_GetRef();
				Row.Category=FRow::ECategory::Lock;
				Row.LockSpin=Spin!=0;
				Row.Bilateral=true;
				World.RelativeColumns(Model,L.From,L.To,[&](int J,const FTwist& Axis,double Sign)
				{ Row.Add(J,Sign*Measure(Axis)[K]); });
				const double Miss=Spin?DR[K]:DX[K];
				if (Aim)
				{
					IncomingKeys.Emplace(Owner,int(&L-Links.GetData()),3*Spin+K);
					auto& Goal=Incoming.AddDefaulted_GetRef();
					Goal.Weight=1.;
					Goal.Value=Miss;
					World.RelativeColumns(Model,L.From,L.To,[&](int J,const FTwist& Motion,double Sign)
					{
						FVector Column=Measure(Motion);
						if (Spin)
						{
							// DR is a left perturbation in the moving reference frame.
							// Use the inverse left Jacobian for the log residual, not
							// the angular velocity identity except at zero rotation.
							const double S=DR.SizeSquared(),Theta=FMath::Sqrt(S);
							const double Kappa=S<1.e-8?1./12.+S/720.:(1.-.5*Theta/FMath::Tan(.5*Theta))/S;
							Column+=Kappa*(DR^(DR^Column))-.5*(DR^Column);
						}
						if (Column[K]!=0.) Goal.J.Add({Model.Axes.Num()+J,Sign*Column[K]});
					});
				}
				// An unreached target is only an incoming residual for the
				// restoration pass. Never bridge a finite distance in one step.
				if (Await) { Out.Pop(EAllowShrinking::No);continue; }
				const double Controlled=Row.Dot(State.V);
				Row.Target=Controlled-Miss/H-(Trial?0.:Actual[K]);
				Row.BoundarySpeed=Controlled-Actual[K];
			}
		}
	}
	const auto& Def=*Part.Program->Skeleton.Physical;
	const int Previous=FMath::Max(0,Algo::UpperBound(Part.Times,At)-1);
	const int Following=FMath::Min(Previous+1,Part.Times.Num()-1);
	for (auto& D:Prescribed)
	{
		// The saved trajectory connects the last free sample to the first
		// explicitly prescribed one. Split the SAME incoming segment at a
		// collision or a feedback cut. Never compress the remaining distance
		// into the very last nanosecond before the prescribed key.
		const bool Entering=At<D.Window.Begin && D.Window.Begin<=Part.Times[Following];
		if (!Entering && !D.Window.Contains(At)) continue;
		const auto& C=Def.Coordinates[D.Joint];
		const int J=Map[D.Joint];
		const auto Goal=Entering?D.Window.Begin:End;
		const int I=Previous;
		const int Next=Following;
		const double Weight=Next==I?0.:FMath::Clamp((Goal.AsDouble()-Part.Times[I].AsDouble())/
			(Part.Times[Next].AsDouble()-Part.Times[I].AsDouble()),0.,1.);
		double Miss;
		if (D.Angles.Num())
		{
			const auto Q=FQuat::Slerp(D.Angles[I],D.Angles[Next],Weight);
			FVector Current=FVector::ZeroVector;
			for (int A:Def.ByBone[C.Bone]) if (!Def.Coordinates[A].IsLinear())
				Current[Def.Coordinates[A].Dimension]=State.Q[Map[A]];
			Miss=RotationLog(ExpRotation(Current)*Q.Inverse())[C.Dimension];
		}
		else Miss=State.Q[J]-FMath::Lerp(D.Values[I],D.Values[Next],Weight);
		auto& Row=Out.AddDefaulted_GetRef();
		Row.Category=FRow::ECategory::Retained;
		Row.Add(J,1.);
		Row.Bilateral=true;
		if (Entering)
		{
			if (!Trial) D.EntryRate=-Miss/(Goal.AsDouble()-At.AsDouble());
			Row.BoundarySpeed=Row.Target=D.EntryRate;
			if (Trial && End<Goal) Miss=H*(State.V[J]-D.EntryRate);
		}
		else Row.BoundarySpeed=Row.Target=(Trial?State.V[J]:0.)-Miss/H;
		if (FMath::Abs(Miss)>Error)
		{
			Error=FMath::Abs(Miss);
			WorstAxis=J;
			WorstLink=INDEX_NONE;
		}
	}
	return true;
}
}
