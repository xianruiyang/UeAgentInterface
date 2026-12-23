#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentRelationPath.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneFollowProfile.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneGoalSystem.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentHardLinear.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneTargetInputs.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"

namespace UE::UAI::BoneAuthoring::Relations
{
namespace
{
using Input::FRational;
double Stiffness(const Dynamics::FParticipant& A,const FRuleScalar& Key,FRational At)
{
	if (!A.Follow) return .5;
	const auto* Coefficient=A.Follow->Stiffness.Find(Key);
	double K=Coefficient?*Coefficient:A.Follow->DefaultStiffness;
	for (const auto& Span:A.Follow->Spans)
	{
		if (!(Span.Field==Key) || !Span.Window.Contains(At)) continue;
		K=Span.Stiffness.Get(K);
		for (const auto& Piece:Span.Segments)
			if (Piece.Key.Contains(At)) K=Piece.Value;
	}
	return FMath::Clamp(K,0.,1.);
}

bool Retained(const FPoseProblem& Job,FRuleScalar Key,FRational At)
{
	for (const auto& Lock:Job.Actor.Retained)
		if (Lock.Bone==Job.Tree.Bones[Key.Bone].Frame.Name &&
			Lock.Component==ComponentName(Key.Component) && Lock.Window.Contains(At)) return true;
	return false;
}

// Symmetric five-diagonal LDL^T. The unknown is the *change* in a
// native coordinate; the acceleration row is built from transported
// increments. No whole-clip filter, no zero tangent at internal knots.
struct FTimeRow
{
	double D=1.,One=0.,Two=0.,B=0.;
	bool Fixed=false;
};
void SolveBreaks(TArray<FTimeRow>& A)
{
	const int N=A.Num();
	for (int j=0;j<N;++j)
	{
		auto& X=A[j];
		if (j>=2)
		{
			auto& P=A[j-2];
			X.Two/=P.D;
			X.One-=X.Two*P.D*A[j-1].One;
			X.D-=X.Two*X.Two*P.D;
			X.B-=X.Two*P.B;
		}
		if (j>=1)
		{
			auto& P=A[j-1];
			X.One/=P.D;
			X.D-=X.One*X.One*P.D;
			X.B-=X.One*P.B;
		}
	}
	for (int j=N-1;j>=0;--j)
	{
		auto& X=A[j];
		X.B/=X.D;
		if (j+1<N) X.B-=A[j+1].One*A[j+1].B;
		if (j+2<N) X.B-=A[j+2].Two*A[j+2].B;
	}
}
FVector Turn(const FQuat& A,const FQuat& B)
{
	auto Q=B*A.Inverse();Q.EnforceShortestArcWith(FQuat::Identity);
	return Q.ToRotationVector();
}
double Delta(const FJointCoordinates& A,const FJointCoordinates& B,const FVariable& V)
{
	if (V.Key.Component==EJointComponent::Orientation) return Turn(A.Orientation,B.Orientation)[V.Axis];
	return RuleCompiler::ReadScalar(B,V.Key.Component)-RuleCompiler::ReadScalar(A,V.Key.Component);
}
void Shift(FJointCoordinates& Q,const FVariable& V,double H)
{
	if (V.Key.Component==EJointComponent::Orientation)
	{
		auto X=FVector::ZeroVector;X[V.Axis]=H;
		Q.Orientation=(FQuat::MakeFromRotationVector(X)*Q.Orientation).GetNormalized();
	}
	else RuleCompiler::WriteScalar(Q,V.Key.Component,RuleCompiler::ReadScalar(Q,V.Key.Component)+H);
}
void JoinCoordinate(const FPoseProblem& J,TArray<FPose>& X,const FVariable& V,
	const TArray<FRelationPath::FRail>& Rails,TArray<FTimeRow>& Rows,TArray<double>& Velocity,int PreserveThrough)
{
	const auto& A=J.Actor;
	const auto T=A.Times;
	const int B=V.Key.Bone,N=X.Num();
	Velocity.SetNumZeroed(N);Rows.Reset(N);Rows.AddDefaulted(N);
	const int Entry=FMath::Max(0,PreserveThrough);
	// The two fixed boundary nodes of a stationary hold separate the
	// pentadiagonal system. Use the geometric (pre-target) values on the
	// left of the cut: inherited motion must not become a second input.
	for (int i=0;i<Entry;++i) Rows[i].Fixed=true;
	for (int i=Entry;i<N;++i)
	{
		if (i && i>PreserveThrough) Velocity[i]=Delta(i-1==PreserveThrough?Rails[0].Knots[0].X[B]:X[i-1][B],X[i][B],V)/(T[i].AsDouble()-T[i-1].AsDouble());
		auto& E=Rows[i];
		E.Fixed=true;
		for (int j=0;j<Rails.Num();++j)
		{
			if (!Rails[j].Active[B]) continue;
			const auto& R=A.Relations[j];
			if (T[i]>R.Range.Begin && T[i]<R.Range.End && (T[i]<R.Hold.Begin || T[i]>R.Hold.End))
				E.Fixed=false;
			if (T[i]>=R.Hold.Begin && T[i]<=R.Hold.End) {E.Fixed=true;break;}
		}
		if (E.Fixed || Retained(J,V.Key,T[i])) {E.Fixed=true;continue;}
		const double K=Stiffness(A,V.Key,T[i]);
		E.D=1.+2.*K*K;
	}
	for (int i=FMath::Max(1,Entry);i<N-1;++i)
	{
		const double H=(T[i].AsDouble()-T[i-1].AsDouble()),K=(T[i+1].AsDouble()-T[i].AsDouble());
		if (Rows[i].Fixed && Rows[i-1].Fixed && Rows[i+1].Fixed) continue;
		// A short, sample-rate independent compliance horizon. The two
		// neighbouring intervals supply the continuation even on a hold edge.
		const double Tau=FMath::Min(.036,(T.Last().AsDouble()-T[0].AsDouble())*.04);
		const double W=2.*Tau*Tau/(H+K);
		const double L[3]={W/H,-W*(1./H+1./K),W/K};
		const double Error=W*(Velocity[i+1]-Velocity[i]);
		for (int k=0;k<3;++k)
		{
			auto& R=Rows[i+k-1];
			if (R.Fixed) continue;
			R.B-=L[k]*Error;
			R.D+=L[k]*L[k];
			if (k>=1 && !Rows[i+k-2].Fixed) R.One+=L[k]*L[k-1];
			if (k==2 && !Rows[i-1].Fixed) R.Two+=L[2]*L[0];
		}
	}
	SolveBreaks(Rows);
	for (int i=0;i<N;++i) if (!Rows[i].Fixed) Shift(X[i][B],V,Rows[i].B);
}

// Evaluate authored curves in the same space as every regular target. A
// paired reference is measured from BOTH sides of the live candidate. Its
// desired relative transform is the one at this phase, not the hold pose
// copied over the approach and release.
struct FGuidance
{
	Solve::FInfluenceGraph Graph;
	TArray<TOptional<FVector>> Branch;
	bool Init(FPoseProblem& J,AssetEdit::FIssue& Issue)
	{
		Solve::FInfluenceInputs Scope;
		for (const auto& X:J.Actor.NativeTranslations) Scope.Fixed.Add(X.Field);
		TArray<Solve::FGoal> Targets;
		for (auto* T:J.Actor.Tracks) Targets.Add(T->Goal);
		for (const auto& G:J.Geometry)
		{
			Solve::FGoal P;
			P.Bone=G.Sides[0].Root;P.ReferenceBone=G.Sides[1].Root;
			P.Weight=60.;
			Targets.Add(P);P.Channel=Solve::EGoalChannel::Orientation;Targets.Add(P);
		}
		Branch.SetNum(Targets.Num());
		return Solve::FInfluenceGraph::Compile(J.Program,MoveTemp(Targets),Scope,Graph,Issue);
	}
	bool Guide(FPoseProblem& J,FRational At,FPose& X,const FTransform& World,AssetEdit::FIssue& Issue)
	{
		using namespace Solve::Hard;
		const auto& A=J.Actor;
		const int N=A.Tracks.Num();
		TArray<Solve::FGoalSample> Samples;
		TArray<Solve::FGoalQuery> Queries;
		Samples.SetNum(Graph.Goals.Num());
		auto Add=[&](int Id)
		{
			Solve::FGoalQuery Q;Q.Target=&Graph.Goals[Id];Q.Layout=&Graph.Layout[Id];
			Q.Sample=&Samples[Id];Q.Id=Id;
			Queries.Add(Q);
		};
		for (int i=0;i<N;++i)
		{
			auto& S=Samples[i];
			auto State=A.Tracks[i]->Sample(At,At==A.Times.Last(),S,Issue);
			if (State==Motion::ETargetState::Invalid) return false;
			if (State!=Motion::ETargetState::Active) {Branch[i].Reset();continue;}
			S.PreviousRotationError=Branch[i];
			Add(i);
		}
		if (Queries.IsEmpty()) return true;
		if (!J.Pose(X,Issue)) return false;
		for (int i=0;i<A.Relations.Num();++i)
		{
			const auto& R=A.Relations[i];
			if (At<R.Range.Begin || At>R.Range.End) continue;
			const int Id=N+2*i;
			const auto& P=Graph.Goals[Id];
			const auto Q=J.FK[P.Bone].GetRelativeTransform(J.FK[P.ReferenceBone]);
			const auto T=Q.GetLocation();
			const auto Rot=Q.GetRotation();
			Samples[Id].Expected.Value=FVector4d(T.X,T.Y,T.Z,0.);
			Samples[Id+1].Expected.Value=FVector4d(Rot.X,Rot.Y,Rot.Z,Rot.W);
			Add(Id);Add(Id+1);
		}

		Solve::FGoalPose Pose(J.Program);
		for (int i=0;i<A.Groups.Num();++i) Pose.Rules.SetGroup(i,A.Groups[i].Contains(At));
		for (int i=0;i<A.Signals.Num();++i) Pose.Rules.SetSignal(i,A.Signals[i].Value(At));
		Solve::FGoalEvaluation Result;
		TArray<int> Coordinates,Index;
		TArray<double> H,G,Zero;
		double Best=DBL_MAX;
		FPose Accepted=X;
		for (int Pass=0;Pass<=6;++Pass)
		{
			for (int i=0;i<X.Num();++i) Pose.Rules.SetPose(i,X[i]);
			if (!Solve::EvaluateQueries(Graph,Pose,World,Queries,Pass<6,Result,Issue)) return false;
			double Score=0.;
			for (const auto& Row:Result.Rows) if (!Row.bMissing) Score+=Row.Weight*Row.Error.SizeSquared();
			if (Score>=Best || J.HardError>1.e-6) {X=Accepted;break;}
			Accepted=X;Best=Score;
			for (const auto& Row:Result.Rows)
				if (Row.Goal<N && Graph.Goals[Row.Goal].Channel==Solve::EGoalChannel::Orientation)
					Branch[Row.Goal]=Row.Error;
			if (Score<1.e-9 || Pass==6) break;
			Index.Init(-1,Graph.Variables.Num());Coordinates.Reset();
			for (const auto& Row:Result.Rows) for (const auto& C:Row.Columns)
			{
				if (Index[C.Variable]>=0 || C.Residual.IsNearlyZero(1.e-10)) continue;
				const auto Key=Graph.Variables[C.Variable].Field;
				if (Retained(J,Key,At)) continue;
				Index[C.Variable]=Coordinates.Add(C.Variable);
			}
			const int M=Coordinates.Num();
			if (!M) break;
			H.Init(0.,M*M);G.Init(0.,M);Zero.Init(0.,M);
			for (const auto& Row:Result.Rows)
			{
				for (auto& C:Row.Columns)
				{
					const int a=Index[C.Variable];if (a<0) continue;
					G[a]+=Row.Weight*(C.Residual|Row.Error);
					for (auto& D:Row.Columns)
					{
						const int b=Index[D.Variable];if (b<0) continue;
						H[a*M+b]+=Row.Weight*(C.Residual|D.Residual);
					}
				}
			}
			TArray<FLinearRow> Bounds;
			for (int a=0;a<M;++a)
			{
				const auto Key=Graph.Variables[Coordinates[a]].Field;
				const double K=Stiffness(A,Key,At);
				double Bias=.016+.20*K*K;
				const auto* I=J.State.GetIntervals().Find(Key);
				if (I && Key.Component!=EJointComponent::Orientation && Key.Component<EJointComponent::ScaleX)
				{
					const double Current=RuleCompiler::ReadScalar(X[Key.Bone],Key.Component);
					const double Unit=Key.Component<EJointComponent::SlideX?180./UE_DOUBLE_PI:Graph.Groups[Graph.VariableGroup[Coordinates[a]]].LengthCm;
					auto Plane=[&](double Sign,double Margin)
					{
						auto& B=Bounds.AddDefaulted_GetRef();
						B.A.Add({a,Sign});B.B=-FMath::Max(0.,Margin/Unit);
						// Resistance only for motion towards a stop.
						if (Sign*G[a]>0.) Bias+=.5*K*(1.-FMath::SmoothStep(0.,.18,Margin/Unit));
					};
					if (I->Lower) Plane(1.,Current-*I->Lower);
					if (I->Upper) Plane(-1.,*I->Upper-Current);
				}
				H[a*M+a]+=Bias;
			}
			FQPSolution Step;
			if (ActiveSet(H,G,Bounds,Zero,M*2+4,Step)!=EQP::Optimal &&
				ActiveSet(H,G,{},Zero,1,Step)!=EQP::Optimal) break;
			double Peak=0.;for (const double S:Step.X) Peak=FMath::Max(Peak,FMath::Abs(S));
			if (Peak<1.e-7) break;
			for (int a=0;a<M;++a)
			{
				const int j=Coordinates[a];const auto& V=Graph.Variables[j];
				const double Amount=Step.X[a]*FMath::Min(1.,.20/Peak);
				if (!Solve::Increment(V,Amount,Graph.Groups[Graph.VariableGroup[j]].LengthCm,X[V.Field.Bone]))
				{X=Accepted;return true;}
				if (FMath::Abs(Amount)>1.e-10) J.Ownership[V.Field.Bone]|=uint16(1)<<int(V.Field.Component);
			}
			if (!J.Project(X,Issue)) return false;
		}
		return true;
	}
};
}

// Fit the numerical/interpolation budget inside the existing bounds.
// Only owned angular coordinates can yield, with zero slope discontinuity
// at the inner end of the strip. Re-evaluate compound/derived rules.
bool FRelationPath::ReserveForPlayback(FPose& X,Input::FRational At,AssetEdit::FIssue& Issue)
{
	bool Moved=false;
	for (const auto& V:Job.Variables)
	{
		const auto Key=V.Key;
		if (Key.Component>=EJointComponent::SlideX || Key.Component==EJointComponent::Orientation || Retained(Job,Key,At)) continue;
		const auto* I=Job.State.GetIntervals().Find(Key);
		if (!I) continue;
		const double Lo=I->Lower.Get(-DBL_MAX),Hi=I->Upper.Get(DBL_MAX);
		const double Band=FMath::Min(.016,.25*(Hi-Lo));
		if (Band<=1.e-7) continue;
		auto& P=X[Key.Bone];
		const double Value=RuleCompiler::ReadScalar(P,Key.Component);
		const double Left=Value-Lo,Right=Hi-Value;
		if (FMath::Min(Left,Right)>=Band || FMath::Min(Left,Right)<-1.e-6) continue;
		const double Correction=FMath::Square(Band-FMath::Min(Left,Right))/(4.*Band);
		RuleCompiler::WriteScalar(P,Key.Component,Value+(Left<Right?Correction:-Correction));
		Moved=true;
	}
	return !Moved || Job.Project(X,Issue);
}

bool FRelationPath::Couple(const Input::FInputSnapshot& Snap,AssetEdit::FIssue& Issue)
{
	const auto& A=Job.Actor;
	const auto* Bound=Snap.Bindings.Find(A.Clip->Alias);
	const bool Native=Bound && !Bound->bReferenceBase;
	TArray<FTimeRow> Rows;
	TArray<double> Vel;
	if (Curve.Num()>2)
		for (const auto& V:Job.Variables)
		{
			if (Input::FNativePhase::Cancelled()) return false;
			JoinCoordinate(Job,Curve,V,Rails,Rows,Vel,PreserveThrough);
		}
	FGuidance Tracker;
	if (!A.Tracks.IsEmpty() && !Tracker.Init(Job,Issue)) return false;
	for (int i=PreserveThrough+1;i<Curve.Num();++i)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		const auto At=A.Times[i];
		auto& X=Curve[i];
		Context(At);
		auto* Time=Snap.Times.Find(At);
		auto* Source=Time?Time->Poses.Find(A.Clip->Alias):nullptr;
		if (Native && Source)
		{
			FString Reason;
			for (int B=0;B<X.Num();++B)
			{
				const int Track=A.ToTrack[B];
				if (!Source->NativeLocal.IsValidIndex(Track)) continue;
				FJointCoordinates Base; FPoseResidual Residual;
				if (!ReadLocalPose(Job.Tree.Bones[B].Frame,Source->NativeLocal[Track],Base,Residual,Reason))
				{
					Issue={TEXT("animation_relation_coordinates"),MoveTemp(Reason),A.Relations[0].Key};
					return false;
				}
				double W=0.;
				for (int j=0;j<Rails.Num();++j) if (Rails[j].Active[B])
				{
					const auto& R=A.Relations[j];
					if (At<R.Range.Begin || At>R.Range.End) continue;
					double Amount=1.;
					if (At<R.Hold.Begin) Amount=Sweep((At.AsDouble()-R.Range.Begin.AsDouble())/(R.Hold.Begin.AsDouble()-R.Range.Begin.AsDouble()));
					if (At>R.Hold.End) Amount=Sweep((R.Range.End.AsDouble()-At.AsDouble())/(R.Range.End.AsDouble()-R.Hold.End.AsDouble()));
					W=FMath::Max(Amount,W);
				}
				if (W==0.) X[B]=Base;
				else if (W<1.)
				{
					X[B].Rotation+=(Base.Rotation-Job.Rest[B].Rotation)*(1.-W);
					X[B].Slide+=(Base.Slide-Job.Rest[B].Slide)*(1.-W);
					X[B].Orientation=(FQuat::Slerp(FQuat::Identity,Base.Orientation*Job.Rest[B].Orientation.Inverse(),1.-W)*X[B].Orientation).GetNormalized();
				}
				for (const auto& V:Job.Variables) if (V.Key.Bone==B && Retained(Job,V.Key,At))
				{
					if (V.Key.Component==EJointComponent::Orientation) X[B].Orientation=Base.Orientation;
					else RuleCompiler::WriteScalar(X[B],V.Key.Component,RuleCompiler::ReadScalar(Base,V.Key.Component));
				}
			}
		}
		if (!Job.Project(X,Issue)) return false;
		if (!A.Tracks.IsEmpty() && !Tracker.Guide(Job,At,X,Source?Source->ComponentWorld:FTransform::Identity,Issue)) return false;
		// The last trial can be rejected while State still describes that trial.
		if (!A.Tracks.IsEmpty() && !Job.Project(X,Issue)) return false;
		if (!ReserveForPlayback(X,At,Issue)) return false;
	}
	return true;
}
}
