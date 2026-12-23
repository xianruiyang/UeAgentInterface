#include "Domains/Animation/BoneAuthoring/Pose/UeAgentRelationPose.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentJointProjection.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentHardLinear.h"

#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneFollowProfile.h"

namespace UE::UAI::BoneAuthoring::Relations
{
using RuleCompiler::ReadScalar;
using RuleCompiler::WriteScalar;
namespace
{
double Value(const FPose& X,const FVariable& V)
{
	const auto& P=X[V.Key.Bone];
	if (V.Key.Component==EJointComponent::Orientation) return FMath::RadiansToDegrees(P.Orientation.ToRotationVector()[V.Axis]);
	return ReadScalar(P,V.Key.Component);
}
void Increment(FPose& X,const FVariable& V,double Dx)
{
	auto& P=X[V.Key.Bone];
	if (V.Key.Component==EJointComponent::Orientation)
	{
		FVector D=FVector::ZeroVector; D[V.Axis]=FMath::DegreesToRadians(Dx);
		P.Orientation=(FQuat::MakeFromRotationVector(D)*P.Orientation).GetNormalized();
	}
	else WriteScalar(P,V.Key.Component,ReadScalar(P,V.Key.Component)+Dx);
}
double Norm(TConstArrayView<double> R)
{
	double S=0.; for (double X:R) S+=X*X; return S;
}
}

FPoseProblem::FPoseProblem(const Dynamics::FParticipant& P)
	: Actor(P),Program(*P.Program),State(Program),Tree(Program.Skeleton) {}

bool FPoseProblem::Initialize(const Input::FInputSnapshot& Snap,AssetEdit::FIssue& Issue)
{
	const auto* Frozen=Snap.Bindings.Find(Actor.Clip->Alias);
	const auto* Time=Actor.Times.IsEmpty()?nullptr:Snap.Times.Find(Actor.Times[0]);
	const auto* Original=Time?Time->Poses.Find(Actor.Clip->Alias):nullptr;
	auto Bad=[&](FString Why){
		Issue={TEXT("animation_relation_input"),MoveTemp(Why),Actor.Relations[0].Key};return false;
	};
	if (!Frozen || !Original || !Actor.Mesh) return Bad(TEXT("The bound pose or its observed mesh is missing."));
	const int Count=Tree.Bones.Num();
	Ownership.Init(0,Count);
	Q.SetNum(Count);
	TArray<FTransform> Local;
	FString Why;
	for (int B=0;B<Count;++B)
	{
		const auto& F=Tree.Bones[B].Frame;
		const int Track=Actor.ToTrack[B];
		Local.Add(F.ReferenceLocal);
		const auto& Base=(!Frozen->bReferenceBase && Original->NativeLocal.IsValidIndex(Track))?Original->NativeLocal[Track]:F.ReferenceLocal;
		FPoseResidual Residual;
		if (!ReadLocalPose(F,Base,Q[B],Residual,Why)) return Bad(Why);
	}
	if (!Tree.BuildComponentPose(Local,Ref,Why)) return Bad(Why);
	TBitArray<> Active(false,Count);
	for (const auto& Request:Actor.Relations)
	{
		auto& G=Geometry.AddDefaulted_GetRef();
		if (!G.Build(Request,Tree,Ref,*Actor.Mesh)) return Bad(TEXT("No attributable cross section or shared reference frame on these selections."));
		for (const auto& Side:Request.Sides)
			for (const auto& Member:Side.Members.Members)
				for (int B=Member.Bone;B!=INDEX_NONE && B!=G.Common;B=Tree.Bones[B].Parent) Active[B]=true;
		Option.Add(0);
	}
	for (int I=0;I<Actor.Groups.Num();++I) State.SetGroup(I,Actor.Groups[I].Contains(Actor.Times[0]));
	for (int I=0;I<Actor.Signals.Num();++I) State.SetSignal(I,Actor.Signals[I].Value(Actor.Times[0]));
	if (!Project(Q,Issue)) return false;
	Rest=Q;
	for (int B=0;B<Count;++B) if (Active[B])
	{
		const auto& Frame=Tree.Bones[B].Frame;
		for (int j=0;j<int(EJointComponent::ScaleX);++j)
		{
			const auto Axis=EJointComponent(j);
			if (!Frame.IsOpen(Axis)) continue;
			const FRuleScalar Key{B,Axis};
			if (Program.Derived.ContainsByPredicate([&](const FDerivedCoordinate& D){return D.Target==Key;})) continue;
			const auto* I=State.GetIntervals().Find(Key);
			if (I && I->Upper && I->Lower && *I->Upper-*I->Lower<1.e-7) continue;
			if (Actor.Retained.ContainsByPredicate([&](const auto& R){return R.Bone==Frame.Name && R.Component==ComponentName(Axis) && R.Window.Contains(Actor.Times[0]);})) continue;
			if (Actor.NativeTranslations.ContainsByPredicate([&](const auto& X){return X.Field.Bone==B;}) && Axis>=EJointComponent::SlideX) continue;
			double K=.5;
			if (Actor.Follow)
			{
				const auto* Default=Actor.Follow->Stiffness.Find(Key);
				K=Default?*Default:Actor.Follow->DefaultStiffness;
				for (const auto& Span:Actor.Follow->Spans)
					if (Span.Field==Key && Span.Window.Contains(Actor.Times[0]) && Span.Stiffness) K=*Span.Stiffness;
			}
			for (int k=0;k<(Axis==EJointComponent::Orientation?3:1);++k)
				Variables.Add({Key,k,Axis>=EJointComponent::SlideX?1.:12.,.065+.16*K});
			Ownership[B]|=uint16(1)<<j;
		}
	}
	Subtree.SetNum(Count);
	for (const auto& V:Variables)
	{
		const int Pivot=V.Key.Bone;
		auto& Mask=Subtree[Pivot];
		if (Mask.Num()) continue;
		Mask.Init(false,Count);
		for (int B=Pivot;B<Count;++B)
			Mask[B]=B==Pivot || (Tree.Bones[B].Parent>=0 && Mask[Tree.Bones[B].Parent]);
	}
	for (int i=0;i<Geometry.Num();++i)
		if (!Surfaces.AddDefaulted_GetRef().Build(*this,i)) return Bad(TEXT("A material region has an unresolved skin influence."));
	for (const auto& D:Program.Derived) Ownership[D.Target.Bone]|=uint16(1)<<int(D.Target.Component);
	return Pose(Q,Issue);
}

bool FPoseProblem::Project(FPose& X,AssetEdit::FIssue& Issue)
{
	return RuleCompiler::ProjectJointLimits(Program, State, X, HardError, Issue);
}

bool FPoseProblem::Pose(const FPose& ValueIn,AssetEdit::FIssue& Issue)
{
	FK.SetNum(Tree.Bones.Num());
	FString Why;
	for (int i=0;i<Tree.Bones.Num();++i)
	{
		const auto& B=Tree.Bones[i];
		if (!BuildLocalPose(B.Frame,ValueIn[i],FK[i],Why))
		{
			Issue={TEXT("animation_relation_coordinates"),Why,Actor.Relations[0].Key};return false;
		}
		if (B.Parent!=INDEX_NONE) FK[i]=FK[i]*FK[B.Parent];
	}
	return true;
}

void FPoseProblem::Partials(const FPose& X,TArray<double>& R) const
{
	R.Reset();
	for (const auto& G:Goals)
	{
		const FVector Current=G.Direction?FK[G.Bone].TransformVectorNoScale(G.Local):FK[G.Bone].TransformPosition(G.Local);
		const FVector E=(Current-G.Target)*G.Weight;
		R.Add(E.X);R.Add(E.Y);R.Add(E.Z);
	}
	for (const auto& G:Rows)
	{
		const double Delta=G.Gap(FK)-G.Distance;
		R.Add((G.Contact?Delta:.5*(Delta-FMath::Sqrt(Delta*Delta+.0004)))*G.Weight);
	}
	for (const auto& V:Variables) R.Add((Value(X,V)-Value(Rest,V))*V.Comfort/V.Radius);
}

bool FPoseProblem::Optimize(int Steps,AssetEdit::FIssue& Issue)
{
	using namespace Solve::Hard;
	const int N=Variables.Num();
	TArray<double> Base,Trial,Jac,H,G,Zero;
	Zero.Init(0.,N);
	FPose Test;
	double Damping=Rows.IsEmpty()?.0002:.0001;
	const double Bound=Rows.IsEmpty()?1.4:.32;
	if (!Pose(Q,Issue)) return false;
	Partials(Q,Base);Cost=Norm(Base);
	if (!N) return true;
	const int M=Base.Num();
	Jac.SetNumUninitialized(N*M);H.SetNumUninitialized(N*N);G.SetNumUninitialized(N);
	for (int Step=0;Step<Steps;++Step)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		++Iterations;
		// A change of a single joint moves its descendants by one common rigid
		// increment. Apply that increment to each influence, not just its dominant
		// owner. No full-tree rebuild and no full residual evaluation per column.
		Test=Q;
		if (!Pose(Q,Issue)) return false;
		for (int a=0;a<N;++a)
		{
			const auto& V=Variables[a];
			const int Pivot=V.Key.Bone;
			constexpr double Delta=.00015;
			Increment(Test,V,Delta*V.Radius);
			FTransform Shift;
			FString Reason;
			const auto& Node=Tree.Bones[Pivot];
			if (!BuildLocalPose(Node.Frame,Test[Pivot],Shift,Reason)) return false;
			if (Node.Parent>=0) Shift=Shift*FK[Node.Parent];
			const auto& Now=FK[Pivot];
			const auto DW=(Shift.GetRotation()*Now.GetRotation().Inverse()).GetNormalized();
			const auto DX=Shift.GetLocation()-Now.GetLocation();
			const auto& Down=Subtree[Pivot];
			auto Move=[&](FVector X,bool Direction=false)
			{
				if (Direction) return DW.RotateVector(X)-X;
				const FVector R=X-Now.GetLocation();
				return DX+DW.RotateVector(R)-R;
			};
			auto SkinStep=[&](const FBindingPoint& X)
			{
				FVector R=FVector::ZeroVector;
				for (const auto& P:X.Blend)
					if (Down[P.Index]) R+=P.Weight*Move(FK[P.Index].TransformPosition(P.Offset));
				return R;
			};
			double* Column=&Jac[a*M];
			FMemory::Memzero(Column,M*sizeof(double));
			int j=0;
			for (const auto& T:Goals)
			{
				if (Down[T.Bone])
				{
					const auto X=T.Direction?FK[T.Bone].TransformVectorNoScale(T.Local):FK[T.Bone].TransformPosition(T.Local);
					const auto D=Move(X,T.Direction)*(T.Weight/Delta);
					Column[j]=D.X;Column[j+1]=D.Y;Column[j+2]=D.Z;
				}
				j+=3;
			}
			for (const auto& T:Rows)
			{
				const double D=T.Axis|(SkinStep(T.A)-SkinStep(T.B));
				if (T.Contact) Column[j]=D*T.Weight/Delta;
				else if (FMath::Abs(D)>1.e-15)
				{
					const double X=T.Gap(FK)-T.Distance+D;
					const double E=.5*(X-FMath::Sqrt(X*X+.0004))*T.Weight;
					Column[j]=(E-Base[j])/Delta;
				}
				++j;
			}
			for (int b=0;b<N;++b)
			{
				const auto& U=Variables[b];
				if (U.Key.Bone==Pivot)
					Column[j+b]=(Value(Test,U)-Value(Q,U))*U.Comfort/(Delta*U.Radius);
			}
			Test[Pivot]=Q[Pivot];
			double Dot=0.;
			for (int i=0;i<M;++i) Dot+=Column[i]*Base[i];
			G[a]=Dot;
			for (int b=0;b<=a;++b)
			{
				const double* Other=&Jac[b*M];
				double Sum=0.;
				for (int i=0;i<M;++i) Sum+=Column[i]*Other[i];
				H[a*N+b]=H[b*N+a]=Sum;
			}
			H[a*N+a]+=FMath::Max(Rows.IsEmpty()?.02:1.1,Damping*H[a*N+a]);
		}
		// Solve in the native independent coordinates. Move bound rows into the
		// active set rather than repeatedly requesting an outward step at a stop.
		TArray<FLinearRow> Active;
		for (int i=0;i<N;++i)
		{
			const auto& V=Variables[i];
			const auto* Range=State.GetIntervals().Find(V.Key);
			if (!Range) continue;
			const double Now=Value(Q,V);
			auto Add=[&](double Sign,double Gap){
				auto& R=Active.AddDefaulted_GetRef();
				R.A.Add({i,Sign});R.B=-FMath::Max(0.,Gap/V.Radius);
			};
			if (Range->Lower) Add(1.,Now-*Range->Lower);
			if (Range->Upper) Add(-1.,*Range->Upper-Now);
		}
		// Track the tangent of coupled joint envelopes while their controlling
		// coordinates move. Independent box bounds alone would project an entire
		// tangent step back onto the old face at every iteration.
		for (int Row=0;Row<Program.Rules.Num();++Row)
		{
			const auto& Rule=Program.Rules[Row];
			const auto& Measure=State.GetRows()[Row];
			if (Rule.Kind!=EConstraintKind::Region || !Measure.bActive || Measure.Measured<.44) continue;
			FLinearRow Region;
			Region.B=-FMath::Max(0.,1.-Measure.Measured);
			for (int a=0;a<N;++a)
			{
				const auto& V=Variables[a];
				if (!Rule.Axes.ContainsByPredicate([&](int Index){return Program.Expressions[Index].Scalar==V.Key;})) continue;
				const double StepSize=.00001;
				Increment(Test,V,V.Radius*StepSize);
				State.SetPose(V.Key.Bone,Test[V.Key.Bone]);
				FConstraintValue Up;
				const bool Got=State.EvaluateRule(Row,Up,Issue);
				Test[V.Key.Bone]=Q[V.Key.Bone];
				State.SetPose(V.Key.Bone,Q[V.Key.Bone]);
				if (!Got) return false;
				const double Coefficient=(Measure.Measured-Up.Measured)/StepSize;
				if (FMath::Abs(Coefficient)>1.e-7) Region.A.Add({a,Coefficient});
			}
			if (Region.A.Num()) Active.Add(MoveTemp(Region));
		}
		// Activate near-surface unilateral rows on the actual material anchors.
		// Trial step zero stays feasible. At an already negative distance the
		// penalty first supplies the separating motion, not an infeasible RHS.
		const int Offset=3*Goals.Num();
		for (int J=0;J<Rows.Num();++J)
		{
			const auto& P=Rows[J];
			if (P.Contact || P.Weight<40. || P.Distance<=0.) continue;
			const int I=Offset+J;
			const double E=Base[I]/P.Weight;
			if (E>=-1.e-9) continue;
			const double Delta=E-.0001/E;
			const double Slope=.5*(1.-Delta/FMath::Sqrt(Delta*Delta+.0004));
			if (Slope<.01 || Delta<-.04) continue;
			auto& Plane=Active.AddDefaulted_GetRef();
			Plane.B=-FMath::Max(.001,Delta+.006);
			for (int a=0;a<N;++a)
			{
				const double Coefficient=Jac[a*M+I]/(P.Weight*Slope);
				if (FMath::Abs(Coefficient)>1.e-6) Plane.A.Add({a,Coefficient});
			}
			if (!Plane.A.Num()) Active.Pop(EAllowShrinking::No);
		}
		FQPSolution D;
		if (ActiveSet(H,G,Active,Zero,2*N+4,D)!=EQP::Optimal &&
			ActiveSet(H,G,{},Zero,1,D)!=EQP::Optimal) break;
		double Max=0.;
		for (double X:D.X) Max=FMath::Max(Max,FMath::Abs(X));
		if (Max<1.e-5) break;
		bool Improved=false;
		for (int Attempt=0;Attempt<2 && !Improved;++Attempt)
		{
			if (Attempt)
			{
				// Projection onto a dependent bound can invalidate a tangent step.
				// Retry a diagonally scaled descent in the remaining coordinates.
				Max=0.;
				for (int i=0;i<N;++i)
				{
					D.X[i]=-G[i]/H[i*N+i];
					Max=FMath::Max(Max,FMath::Abs(D.X[i]));
				}
			}
			if (Max<1.e-8) break;
			const double First=FMath::Min(1.,Bound/Max);
			for (double Alpha=First;Alpha>=First/4096.;Alpha*=.5)
		{
			Test=Q;
			for (int i=0;i<N;++i) Increment(Test,Variables[i],D.X[i]*Variables[i].Radius*Alpha);
			AssetEdit::FIssue Invalid;
			if (!Project(Test,Invalid) || HardError>1.e-5 || !Pose(Test,Invalid)) continue;
			Partials(Test,Trial);
			const double New=Norm(Trial);
			if (New+1.e-7*FMath::Max(1.,Cost)>=Cost) continue;
			Swap(Base,Trial);Swap(Q,Test);Cost=New;Improved=true;
			break;
		}
		}
		if (!Improved)
		{
			if (!Project(Q,Issue)) return false;
			Damping*=25.;
			if (Damping>100.) break;
		}
		else Damping=FMath::Max(.00001,Damping*.54);
	}
	return Pose(Q,Issue);
}

bool FPoseProblem::ClearApproach(AssetEdit::FIssue& Issue)
{
	// Preserve the relative transforms of a formed group, including every
	// distal coordinate. Search only the shared pose of each group and
	// available upstream joints. A failed trial cannot replace the seed.
	if (Geometry.IsEmpty()) return true;
	TArray<FRelationSkin> Bodies;
	TSet<int> Movable;
	for (int i=0;i<Geometry.Num();++i)
	{
		if (!Bodies.AddDefaulted_GetRef().Build(*this,i,true)) return false;
		for (const auto& Side:Geometry[i].Sides)
			for (int B=Side.Root;B>=0 && B!=Geometry[i].Common;B=Tree.Bones[B].Parent) Movable.Add(B);
	}
	auto Measure=[&]()
	{
		double L=0.;
		Rows.Reset();
		for (auto& S:Bodies) L+=S.Sample(*this,Rows,0.,0.).Length;
		return L;
	};
	const double Original=Measure();
	if (Original<=0.) return true;
	const auto Held=FK;
	const auto Closed=Q;
	int Refits=0,Missing=MAX_int32;
	const auto Distal=Variables.FilterByPredicate([&](auto& V){return !Movable.Contains(V.Key.Bone);});
	TGuardValue<TArray<FVariable>> Selection(Variables,Variables.FilterByPredicate([&](auto& V){return Movable.Contains(V.Key.Bone);}));
	TGuardValue<FPose> Preferred(Rest,Closed);
	TGuardValue<TArray<FPointGoal>> Previous(Goals,TArray<FPointGoal>{});
	auto Best=Q;
	double Remaining=Original;
	double BestScore=Remaining*100.;
	TArray<FVector> Delta;
	TArray<FQuat> Turning;Turning.Init(FQuat::Identity,Geometry.Num());
	Delta.Init(FVector::ZeroVector,Geometry.Num());
	// Dilation of the meeting frame is independent of local topology. First
	// try a different swivel at zero displacement, then translate the group
	// along the incoming plane. Use the surface test, not projection distance,
	// to decide whether a configuration is clear.
	for (int Pass=0;Pass<6 && (Remaining>0. || Missing>0) && Refits<4;++Pass)
	{
		for (int Mode=0;Mode<4 && (Remaining>0. || Missing>0) && Refits<4;++Mode)
		{
			Q=Closed;
			TArray<FVector> Shift;
			TArray<FQuat> Tilt;
			for (const auto& G:Geometry)
			{
				const FVector Depth=(G.Center-Ref[G.Common].GetLocation()).GetSafeNormal();
				Shift.Add((Depth+G.Forward*(Mode>=2?.09:0.))*G.Thickness*(1.6*Pass));
				const auto Direction=(G.Forward+Depth*((Mode%2?.22:0.)+(Mode>=2?.24:0.))).GetSafeNormal();
				Tilt.Add(FQuat::FindBetweenNormals(G.Forward,Direction));
			}
			for (int Stage=0;Stage<3;++Stage)
			{
				Goals.Reset();
				const double W=Stage==0?3.:Stage==1?25.:190.;
				for (int i=0;i<Geometry.Num();++i)
				{
					const auto& G=Geometry[i];
					const auto Depth=(G.Center-Ref[G.Common].GetLocation()).GetSafeNormal();
					for (int k=0;k<2;++k)
					{
						const int B=G.Sides[k].Root;
						const int J=G.Incoming[k];
						const double Size=FMath::Max(G.Thickness,G.Sides[k].Length);
						Goals.Add({B,FVector::ZeroVector,G.Center+Shift[i]+Tilt[i].RotateVector(Held[B].GetLocation()-G.Center),W});
						for (const auto Axis:{FVector::XAxisVector,FVector::YAxisVector,FVector::ZAxisVector})
							Goals.Add({B,Axis*Size,Tilt[i].RotateVector(Held[B].TransformVectorNoScale(Axis*Size)),W,true});
						if (J<0 || J==G.Common) continue;
						const int P=Tree.Bones[J].Parent;
						if (P<0 || P==G.Common) continue;
						const auto Outward=k?-G.Normal:G.Normal;
						const double Length=FVector::Distance(Ref[J].GetLocation(),Ref[P].GetLocation());
						const double Open=Mode<2?.20:.38;
						const auto Pivot=Held[J].GetLocation()+Length*(Depth*.23+Open*Outward)+Shift[i]*.52;
						Goals.Add({J,FVector::ZeroVector,Pivot,Stage==2?0.:1.});
						Goals.Add({P,FVector::ZeroVector,Held[P].GetLocation()+Length*(Depth*.12+G.Forward*.10),Stage==2?0.:.74});
					}
				}
				if (!Project(Q,Issue) || !Optimize(Stage==0?16:14,Issue)) return false;
			}
			double Drift=0.;
			for (const auto& A:Goals) if (A.Weight>10.)
			{
				const auto& T=FK[A.Bone];
				const auto Value=A.Direction?T.TransformVectorNoScale(A.Local):T.TransformPosition(A.Local);
				Drift=FMath::Max(Drift,FVector::Distance(Value,A.Target));
			}
			const double Body=Measure();
			if (Drift>.025*Geometry[0].Thickness || HardError>1.e-6) continue;
			if (Body>Remaining || (Body==Remaining && Body>0.)) continue;
			// A trial swivel can temporarily move a dependent bound. Recompose
			// from the accepted distal state and evaluate the bound at the
			// destination, never accumulate clips from rejected intermediate poses.
			for (int B=0;B<Q.Num();++B) if (!Movable.Contains(B)) Q[B]=Closed[B];
			if (!Project(Q,Issue) || !Pose(Q,Issue)) return false;
			bool Clear=false;
			int Absent=MAX_int32;
			FPose Closest;
			const int Corrections=Body<=.001?24:0;
			if (Corrections) ++Refits;
			TGuardValue<TArray<FVariable>> Branches(Variables,Distal);
			Goals.Reset();
			for (int i=0;i<Geometry.Num();++i)
			{
				const auto& G=Geometry[i];
				for (const auto& Side:G.Sides)
					for (const auto& S:Side.Strands)
						for (int j=S.Base;j<S.Bones.Num();++j)
						{
							const int B=S.Bones[j];
							const FVector EndPoint=j+1<S.Bones.Num()?Ref[S.Bones[j+1]].GetLocation():S.Tip;
							const FVector Tip=Ref[B].InverseTransformPosition(EndPoint);
							Goals.Add({B,Tip,G.Center+Shift[i]+Tilt[i].RotateVector(Held[B].TransformPosition(Tip)-G.Center),4.});
						}
			}
			for (int Step=0;Step<=Corrections;++Step)
			{
				Rows.Reset();
				Clear=true;
				int Hits=0, Lost=0;
				for (auto& S:Surfaces)
				{
					const bool Facing=Actor.Relations[S.Relation].Pattern==EPattern::Fit;
					const auto Status=S.Sample(*this,Rows,145.,Step>0 && !Facing?4.5:0.,false,Facing);
					if (Facing)
					{
						// Keep support rows in the transported frame.
						const int j=S.Relation;
						auto& G=Geometry[j];
						TGuardValue<FVector> Origin(G.Center,G.Center+Shift[j]);
						TGuardValue<FVector> Forward(G.Forward,Tilt[j].RotateVector(G.Forward));
						TGuardValue<FVector> Normal(G.Normal,Tilt[j].RotateVector(G.Normal));
						TGuardValue<FVector> Across(G.Across,Tilt[j].RotateVector(G.Across));
						S.FaceSupports(*this,Rows,0.);
					}
					Hits+=Status.Crossings;
					if (Status.Crossings>0) {Clear=false;continue;}
					const auto Areas=S.Coverage(S.Scale*.11,this,&Rows,Facing?0.:(Step<14?10.:22.));
					for (int i=0;i<Areas.Num();++i)
						if ((S.Parts[i].Terminal || (Facing && S.Parts[i].Strand<0)) && Areas[i].Total>0. && Areas[i].Covered<=0.) {Clear=false;++Lost;}
				}
				if (!Hits && Lost<Absent) {Closest=Q;Absent=Lost;}
				if (Step==Corrections || Clear) break;
				if (!Optimize(2,Issue)) return false;
			}
			Rows.Reset();
			// Prefer the least intersecting configuration. A single uncovered tip
			// is an outstanding soft goal, not a reason to discard a clear body.
			if (Closest.IsEmpty()) continue;
			const double Score=Body*100.+Drift+Absent*.4;
			if (Score<BestScore)
			{
				BestScore=Score;Best=MoveTemp(Closest);Remaining=Body;Missing=Absent;Delta=Shift;Turning=Tilt;
			}
		}
	}
	Q=MoveTemp(Best);
	for (int i=0;i<Geometry.Num();++i)
	{
		Geometry[i].Center+=Delta[i];
		Geometry[i].Normal=Turning[i].RotateVector(Geometry[i].Normal);
		Geometry[i].Forward=Turning[i].RotateVector(Geometry[i].Forward);
		Geometry[i].Across=Turning[i].RotateVector(Geometry[i].Across);
	}
	Rows.Reset();
	return Project(Q,Issue) && Pose(Q,Issue);
}

bool FPoseProblem::Refine(int Rounds,AssetEdit::FIssue& Issue)
{
	// Move the two fans into their passages before following the closing arc.
	// Re-evaluate material witnesses after each trust step. Never start with
	// embedded branches and infer the desired side from the shortest way out.
	auto Aim=[&](double Alpha)
	{
		Goals.Reset();
		for (int i=0;i<Geometry.Num();++i)
		{
			auto& G=Geometry[i];
			const bool Weave=Actor.Relations[i].Pattern==EPattern::Interleave;
			const double Open=FMath::Max(0.,1.-Alpha*1.38);
			const double Drape=FMath::SmoothStep(.68,1.,Alpha);
			G.Goals(Actor.Relations[i],Option[i],Ref,Goals,1.-.67*Open,
				G.Thickness*Open*(Weave?4.5:2.),Drape);
		}
	};
	Aim(0.);
	const TArray<FPointGoal> Entry=Goals;
	// First place the parents. Large changes of chain configuration during
	// passage otherwise jam several branches against the wrong side of a rim.
	Goals.RemoveAll([&](const auto& P){
		for (const auto& G:Geometry)
			for (int k=0;k<2;++k)
				if (G.Sides[k].Root==P.Bone || G.Incoming[k]==P.Bone) return false;
		return true;
	});
	if (!Optimize(32,Issue)) return false;
	Goals=Entry;
	if (!Optimize(36,Issue)) return false;
	const int Approach=Rounds*2/3;
	FPose Best=Q;
	double BestCost=DBL_MAX;
	TArray<FPairRow> History;
	for (int Step=0;Step<=Rounds;++Step)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		const double Alpha=FMath::Min(1.,double(Step)/Approach);
		Aim(Alpha);
		Rows.Reset();
		double Violation=0.,Gap=0.;
		for (auto& Surface:Surfaces)
		{
			const bool Facing=Actor.Relations[Surface.Relation].Pattern==EPattern::Fit;
			// Use the common frame for approach only. Once sections face
			// each other, retain the signed plane, but also measure and
			// separate actual material pairs and close opposing patches.
			const bool Seat=Facing && Step>=Approach;
			const auto S=Surface.Sample(*this,Rows,Seat?150.:48.+Alpha*48.,Step<Approach?0.:(Facing?6.:9.),false,Facing && !Seat);
			if (Facing)
				Gap+=Surface.FaceSupports(*this,Rows,FMath::Max(0.,1.-Alpha*1.38));
			if (Step>=Approach)
				{
					const auto Areas=Surface.Coverage(Surface.Scale*.11,this,&Rows,Facing?18.:9.);
					for (int i=0;i<Areas.Num();++i)
					{
						const auto& P=Surface.Parts[i];
						const auto& M=Areas[i];
						if (M.Total>0. && (Facing ? !P.Offset : P.Terminal))
							Gap+=Surface.Scale*FMath::Max(0.,1.-M.Covered/(.035*M.Total));
					}
				}
			if (Alpha>.44) Gap+=2.5*Surface.Passages(*this,Rows,6.);
			Violation+=S.Length+S.Deficit*5.+S.Crossings*.015;
			Gap+=S.Distance+S.Largest;
			if (Step>=Approach)
			{
				const auto& G=Geometry[Surface.Relation];
				const auto D=FK[G.Sides[0].Root].GetLocation()-FK[G.Sides[1].Root].GetLocation();
				Gap+=D.Size()*2.;
			}
		}
		if (Step>=Approach)
		{
			double Shape=0.;
			for (const auto& G:Goals)
				Shape+=FVector::DistSquared(G.Direction?FK[G.Bone].TransformVectorNoScale(G.Local):FK[G.Bone].TransformPosition(G.Local),G.Target)*G.Weight*G.Weight;
			const double Merit=Violation*200.+FMath::Sqrt(Shape)*.18+Gap;
			if (Merit<BestCost) {BestCost=Merit;Best=Q;}
		}
		if (Step==Rounds) break;
		for (int i=History.Num()-1;i>=0;--i)
		{
			auto& Row=History[i];
			Row.Weight*=.55;
			if (Row.Weight<10. || Row.Gap(FK)>Row.Distance*9.) History.RemoveAtSwap(i,1,EAllowShrinking::No);
		}
		TArray<FPairRow> Last;
		for (const auto& R:Rows) if (!R.Contact && !R.B.Blend.IsEmpty()) Last.Add(R);
		Rows.Append(History);
		History.Append(Last);
		if (Step<Approach-8)
			for (auto& Surface:Surfaces) Surface.Clearance(*this,Rows,.98);
		if (!Optimize(Step<Approach?3:4,Issue)) return false;
	}
	Q=MoveTemp(Best);
	Rows.Reset();
	if (!Project(Q,Issue) || !Pose(Q,Issue) || !ClearApproach(Issue)) return false;
	for (auto& Surface:Surfaces)
	{
		Surface.Sample(*this,Rows,1.,0.,true);
		Surface.Passages(*this,Rows,0.,true);
	}
	Rows.Reset();
	return true;
}

bool FPoseProblem::Emit(AssetEdit::FIssue& Issue)
{
	FString Why;
	for (int B=0;B<Tree.Bones.Num();++B)
	{
		const int T=Actor.ToTrack[B];
		if (T<0) continue;
		auto& Track=Actor.Clip->Tracks[T];
		FTransform Local;
		if (!BuildLocalPose(Tree.Bones[B].Frame,Q[B],Local,Why))
		{
			Issue={TEXT("animation_relation_coordinates"),Why,Actor.Relations[0].Key};
			return false;
		}
		FQuat4f Rot(Local.GetRotation());
		if (!Track.Rotations.IsEmpty()) Rot.EnforceShortestArcWith(Track.Rotations.Last());
		Track.Rotations.Add(Rot);Track.Positions.Add(FVector3f(Local.GetLocation()));
		Track.Scales.Add(FVector3f(Local.GetScale3D()));Track.Owned.Add(Ownership[B]);
	}
	return true;
}
}
