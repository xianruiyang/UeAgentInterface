#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentRelationPath.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentRelationSweep.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"

namespace UE::UAI::BoneAuthoring::Relations
{
namespace
{
void Between(FJointCoordinates& To,const FJointCoordinates& A,const FJointCoordinates& B,double U)
{
	To.Rotation=FMath::Lerp(A.Rotation,B.Rotation,U);
	To.Orientation=FQuat::Slerp(A.Orientation,B.Orientation,U);
	To.Slide=FMath::Lerp(A.Slide,B.Slide,U);
	To.Scale=FMath::Lerp(A.Scale,B.Scale,U);
}

double Travel(const FPose& A,const FPose& B,const TBitArray<>& Active,double Radius)
{
	double Sum=0.;
	for (TConstSetBitIterator<> It(Active);It;++It)
	{
		const int j=It.GetIndex();
		const double S=FMath::DegreesToRadians((A[j].Rotation-B[j].Rotation).Size());
		const double W=A[j].Orientation.AngularDistance(B[j].Orientation);
		Sum+=Radius*Radius*(W*W+S*S)+(A[j].Slide-B[j].Slide).SquaredLength();
	}
	return FMath::Sqrt(Sum);
}

// Continue from the known configuration instead of allowing the branch root
// to pull the incoming link back through its support. All guidance is scaled
// by measured travel and the actual support direction, independent of names.
void PreserveApproach(const FPoseProblem& J,const FGeometry& G,const TArray<FTransform>& AtHold,
	double Spread,TArray<FPointGoal>& Targets)
{
	for (int k=0;k<2;++k)
	{
		const int B=G.Incoming[k];
		if (B<0 || B==G.Common) continue;
		const int P=J.Tree.Bones[B].Parent;
		if (P<0 || P==G.Common) continue;
		const auto ToOutside=G.Normal*(k?-1.:1.);
		const auto Depth=(G.Center-AtHold[G.Common].GetLocation()).GetSafeNormal();
		const double Arm=FVector::Dist(AtHold[B].GetLocation(),AtHold[P].GetLocation());
		const double Rise=FMath::Min(Arm*.27,Spread*.7);
		Targets.Add({B,FVector::ZeroVector,AtHold[B].GetLocation()+(ToOutside+Depth*.22)*Rise,2.75});
		Targets.Add({P,FVector::ZeroVector,AtHold[P].GetLocation()+Depth*(.24*Rise),1.30});
	}
}

// Stabilise the local continuation on real geometry before fitting the
// rail. A near contact is never treated as permission to let a tip pass
// through its neighbour. Candidate acceptance compares actual intersections.
bool TightenStep(FPoseProblem& Job,FRelationSkin& Skin,AssetEdit::FIssue& Issue)
{
	Job.Rows.Reset();
	auto Measure=Skin.Sample(Job,Job.Rows,175.,0.);
	if (!Measure.Crossings) return true;
	const auto FK=Job.FK;
	auto Best=Job.Q;
	double Loss=Measure.Length;
	Job.Goals.Reset();
	Job.Rest=Best;
	for (const auto& Part:Skin.Parts)
		Job.Goals.Add({Part.Bone,FVector::ZeroVector,FK[Part.Bone].GetLocation(),Part.Strand<0?7.:2.});
	for (int j=0;j<8 && Loss>1.e-6;++j)
	{
		if (!Job.Optimize(2,Issue)) return false;
		Job.Rows.Reset();
		Measure=Skin.Sample(Job,Job.Rows,175.,0.);
		if (Measure.Length<Loss && Job.HardError<1.e-6) {Best=Job.Q;Loss=Measure.Length;}
	}
	Job.Q=MoveTemp(Best);
	Job.Rows.Reset();
	return Job.Project(Job.Q,Issue) && Job.Pose(Job.Q,Issue);
}
}

double FRelationPath::Sweep(double S)
{
	const double X=FMath::Clamp(S,0.,1.);
	return X*X*X*(10.+X*(6.*X-15.));
}
void FRelationPath::Context(Input::FRational At)
{
	const auto& A=Job.Actor;
	for (int i=0;i<A.Groups.Num();++i) Job.State.SetGroup(i,A.Groups[i].Contains(At));
	for (int i=0;i<A.Signals.Num();++i) Job.State.SetSignal(i,A.Signals[i].Value(At));
}


// Arc-length monotone Hermite on scalar charts. No zero-velocity condition
// at a sampling knot. A component reverses only between actual extrema.
void FRelationPath::FRail::Evaluate(double S,FPose& Out) const
{
	const double X=S*Length;
	int H=1;
	while (H+1<Knots.Num() && X>Knots[H].Distance) ++H;
	const int L=H-1;
	const auto& A=Knots[L]; const auto& B=Knots[H];
	const auto& Prev=Knots[FMath::Max(0,L-1)];
	const auto& Next=Knots[FMath::Min(Knots.Num()-1,H+1)];
	const double D=B.Distance-A.Distance;
	const double U=D>1.e-10?FMath::Clamp((X-A.Distance)/D,0.,1.):0.;
	auto Part=[&](FVector Before,FVector Left,FVector Right,FVector After)
	{
		auto Slope=[](double A0,double B0)
		{
			return A0*B0>0.?2.*A0*B0/(A0+B0):0.;
		};
		FVector M=Right-Left,N=M;
		for (int i=0;i<3;++i)
		{
			if (L>0) M[i]=Slope(M[i],(Left[i]-Before[i])*D/FMath::Max(A.Distance-Prev.Distance,1.e-9));
			if (H+1<Knots.Num()) N[i]=Slope(N[i],(After[i]-Right[i])*D/FMath::Max(Next.Distance-B.Distance,1.e-9));
		}
		return FMath::Lerp(Left,Right,U*U*(3.-2.*U))+U*(1.-U)*((1.-U)*M-U*N);
	};
	for (TConstSetBitIterator<> It(Active);It;++It)
	{
		const int i=It.GetIndex();
		const auto &P=Prev.X[i],&Q=A.X[i],&R=B.X[i],&T=Next.X[i];
		auto& Y=Out[i];
		Between(Y,Q,R,U);
		Y.Rotation=Part(P.Rotation,Q.Rotation,R.Rotation,T.Rotation);
		Y.Slide=Part(P.Slide,Q.Slide,R.Slide,T.Slide);
		const auto Relative=[&](const auto& Z)
		{
			auto Dq=Z.Orientation*Q.Orientation.Inverse();Dq.EnforceShortestArcWith(FQuat::Identity);
			return Dq.ToRotationVector();
		};
		Y.Orientation=(FQuat::MakeFromRotationVector(Part(Relative(P),FVector::ZeroVector,Relative(R),Relative(T)))*Q.Orientation).GetNormalized();
	}
}


// Withdrawal controls only free coordinates. The seek starts at the verified
// hold, opens the turn before widening the bases and finishes on a separated
// approach. Lateral slot preferences decay when the tips clear the crossing.
bool FRelationPath::Seed(int I,FRail& Out,AssetEdit::FIssue& Issue)
{
	const auto& G=Job.Geometry[I];
	const auto& R=Job.Actor.Relations[I];
	const int Count=Job.Tree.Bones.Num();
	Out.Active.Init(false,Count);
	for (const auto& Side:R.Sides)
		for (const auto& M:Side.Members.Members)
			for (int B=M.Bone;B>=0 && B!=G.Common;B=Job.Tree.Bones[B].Parent) Out.Active[B]=true;
	auto& Skin=Job.Surfaces[I];
	const bool Interleaved=R.Pattern==EPattern::Interleave;
	const auto End=Job.Q;
	const auto Final=Job.FK;
	Out.Knots.Add({End,0.,0.});
	if (R.Range.Begin==R.Hold.Begin && R.Range.End==R.Hold.End)
	{
		Out.Knots.Add({End,0.,1.});
		return true;
	}
	TGuardValue<TArray<FVariable>> Selected(Job.Variables,Job.Variables.FilterByPredicate([&](auto& V){return Out.Active[V.Key.Bone];}));
	const FPose Source=Job.Rest;
	TGuardValue<FPose> Previous(Job.Rest,End);
	TArray<FPointGoal> Ideal;
	G.Goals(R,Job.Option[I],Job.Ref,Ideal,1.,0.,1.);
	auto Value=[&](const FPointGoal& X){return X.Direction?Final[X.Bone].TransformVectorNoScale(X.Local):Final[X.Bone].TransformPosition(X.Local);};
	const int Steps=Interleaved?28:12;
	double Worst=0.,At=0.;
	FRelationSkin Support;
	if (!Support.Build(Job,I,true)) return false;
	double Miss=0.;
	for (int j=1;j<=Steps;++j)
	{
		const double X=double(j)/Steps;
		const double Extend=FMath::SmoothStep(.03,.82,X);
		const double Unfold=FMath::SmoothStep(0.,.51,X);
		const double Separation=X*(.24+.76*X);
		Job.Goals.Reset();
		G.Goals(R,Job.Option[I],Job.Ref,Job.Goals,1.-.86*Extend,
			G.Thickness*(Interleaved?5.2:3.1)*Separation,1.-Unfold);
		for (int g=0;g<Job.Goals.Num();++g)
		{
			auto& T=Job.Goals[g];
			if (Ideal.IsValidIndex(g) && Ideal[g].Bone==T.Bone)
				T.Target+=(Value(Ideal[g])-Ideal[g].Target)*(1.-Extend);
			if (T.Direction && Interleaved && G.Incoming[0]!=T.Bone && G.Incoming[1]!=T.Bone)
				T.Weight*=1.-FMath::SmoothStep(.15,.75,X);
		}
		PreserveApproach(Job,G,Final,G.Thickness*5.*Separation,Job.Goals);
		Job.Rest=Job.Q;
		for (int Round=0;Round<3;++Round)
		{
			Job.Rows.Reset();
			const auto C=Skin.Sample(Job,Job.Rows,120.,0.);
			if (Interleaved && X<.66)
			{
				Skin.Passages(Job,Job.Rows,2.5*(1.-X/.66));
				Skin.Clearance(Job,Job.Rows,.93);
			}
			if (!Job.Optimize(2,Issue)) return false;
			if (Round>0 && !C.Crossings && X>.66) break;
		}
		Job.Rows.Reset();
		if (!TightenStep(Job,Skin,Issue)) return false;
		Miss=FMath::Max(Miss,Support.Sample(Job,Job.Rows,0.,0.).Length);
		const auto S=Skin.Sample(Job,Job.Rows,0.,0.);
		if (S.Length>Worst) {Worst=S.Length;At=X;}
		Out.Knots.Add({Job.Q,0.,X});
	}
	// Distance includes the actual source-to-entry transition. The rail is
	// parametrized from the formed state out; forward time is assigned later.
	Out.Knots.Add({Source,0.,1.});
	TArray<FTransform> BeforeFK=Final;
	for (int j=1;j<Out.Knots.Num();++j)
	{
		auto& Knot=Out.Knots[j];
		const auto& Before=Out.Knots[j-1];
		if (!Job.Pose(Knot.X,Issue)) return false;
		// A remote support can move a whole cluster while turning only
		// slightly. Charge actual FK travel as well as intrinsic shape.
		double Reach=0.;
		for (const auto& Side:G.Sides)
			Reach+=FVector::DistSquared(BeforeFK[Side.Root].GetLocation(),Job.FK[Side.Root].GetLocation());
		const double Shape=Travel(Before.X,Knot.X,Out.Active,G.Thickness);
		Out.Length+=FMath::Max(FMath::Sqrt(Shape*Shape+.042*Reach),.0001);
		Knot.Distance=Out.Length;
		BeforeFK=Job.FK;
	}
	Out.Join=Out.Knots[Out.Knots.Num()-2].Distance/Out.Length;
	UE_LOG(LogTemp,Display,TEXT("Relation rail %d links=%d length=%.5f join=%.5f worst_cm=%.5f u=%.4f upstream=%.4f"),I,Out.Knots.Num(),Out.Length,Out.Join,Worst,At,Miss);
	Job.Q=End;
	Job.Rows.Reset();Job.Goals.Reset();
	return Job.Project(Job.Q,Issue) && Job.Pose(Job.Q,Issue);
}



// Solve a material-space displacement at the first connected obstruction.
// Carry the correction to usable neighbours on BOTH sides. Each adjustment
// starts from the accepted curve and only replaces it after a second sweep.
bool FRelationPath::ClearTravel(int I,FRelationSkin& Skin,AssetEdit::FIssue& Issue)
{
	if (Curve.Num()<2 || !Skin.Pairs.Num()) return true;
	const double T=FPlatformTime::Seconds();
	const auto& R=Job.Actor.Relations[I];
	const auto& Clock=Job.Actor.Times;
	const int FirstSpan=FMath::Max(0,PreserveThrough);
	const int Last=Curve.Num()-1;
	auto& Mask=Rails[I].Active;
	FPassageSweep SweepTest;
	auto Inspect=[&](FPassageSweep& S,int L,int H)
	{
		return S.Prepare(Job,Curve,Issue,L,H) && S.Run(Skin,L,H,Issue);
	};
	if (!Inspect(SweepTest,FirstSpan,Last)) return false;
	auto& Stats=Skin.SupportOnly?Job.PathReview[I].Support:Job.PathReview[I].Surface;
	auto Record=[&](FPathReview::FBlock& Marker)
	{
		const int At=SweepTest.First;
		if (At<0) return;
		const auto& H=SweepTest.Spans[At].First;
		Marker={true,H.First,H.Second,FMath::Lerp(Clock[At].AsDouble(),Clock[At+1].AsDouble(),H.Fraction),H.Length};
	};
	Record(Stats.Initial);
	const double Before=SweepTest.Length;
	int Applied=0,Rejected=0,Repairs=0,Considered=0;
	const int First=SweepTest.First;
	TGuardValue<FPose> Resting(Job.Rest,Job.Rest);
	TGuardValue<FPose> AtRest(Job.Q,Job.Q);
	const auto& G=Job.Geometry[I];
	for (int L=SweepTest.First;L>=0 && L<=SweepTest.Last && Considered<34;)
	{
		if (SweepTest.Spans[L].Peak.Length<=0.) {++L;continue;}
		const auto& Windows=SweepTest.Spans;
		auto Hit=Windows[L].Peak;
		for (int K=L+1;K<=FMath::Min(Last-1,L+12) && Windows[K].Peak.Length>0.;++K)
			if (Windows[K].Peak.Length>Hit.Length) Hit=Windows[K].Peak;
		const double U=Hit.Interval+Hit.Fraction;
		const int Center=FMath::Clamp(FMath::RoundToInt(U),0,Last);
		if (Clock[L]>=R.Hold.Begin && Clock[L+1]<=R.Hold.End) {++L;continue;}
		++Considered;
		FPose Anchor=Curve[Center];
		for (TConstSetBitIterator<> It(Mask);It;++It)
			Between(Anchor[It.GetIndex()],Curve[Hit.Interval][It.GetIndex()],Curve[Hit.Interval+1][It.GetIndex()],Hit.Fraction);
		Context(Clock[Center]);
		Job.Rest=Job.Q=Anchor;
		if (!Job.Project(Job.Q,Issue) || !Job.Pose(Job.Q,Issue)) return false;
		Job.Goals.Reset();
		for (const auto& Part:Job.Surfaces[I].Parts)
		{
			const auto B=Part.Bone;
			const double Weight=Part.Strand<0?6.:1.6;
			Job.Goals.Add({B,FVector::ZeroVector,Job.FK[B].GetLocation(),Weight});
		}
		for (const int B:G.Incoming) if (B>=0) Job.Goals.Add({B,FVector::ZeroVector,Job.FK[B].GetLocation(),1.});
		const int Passes=Skin.SupportOnly?5:4;
		for (int p=0;p<Passes;++p)
		{
			Job.Rows.Reset();
			auto Status=Skin.Sample(Job,Job.Rows,145.,0.);
			if (!Status.Crossings && p) break;
			if (!Job.Rows.Num()) break;
			if (!Job.Optimize(2,Issue)) return false;
		}
		if (!Applied && !Rejected)
			UE_LOG(LogTemp,Display,TEXT("Relation refit first=%d t=%.3f %s/%s line_cm=%.5f"),
				L,U,*Job.Tree.Bones[Hit.First].Frame.Name.ToString(),*Job.Tree.Bones[Hit.Second].Frame.Name.ToString(),Hit.Length);
		const auto Changed=Job.Q;
		bool Improved=false;
		for (int Try=0;Try<3 && !Improved;++Try)
		{
			const int Radius=Try==0?10:Try==1?5:16;
			const int Low=FMath::Max(FirstSpan,Center-Radius);
			const int High=FMath::Min(Last,Center+Radius);
			double Old=0.;
			for (int j=Low;j<High;++j) Old+=Windows[j].Peak.Length;
			TArray<FPose> Backup;
			for (int j=Low+1;j<High;++j)
			{
				auto& Now=Curve[j];
				Backup.Add(Now);
				if (Clock[j]<=R.Range.Begin || Clock[j]>=R.Range.End ||
					(Clock[j]>=R.Hold.Begin && Clock[j]<=R.Hold.End)) continue;
				const double Dist=FMath::Abs(U-j)/Radius;
				const double Weight=Sweep(1.-Dist)*(Try==2?.62:1.);
				for (TConstSetBitIterator<> It(Mask);It;++It)
				{
					const int B=It.GetIndex();
					const auto& A=Anchor[B];const auto& D=Changed[B];auto& V=Now[B];
					V.Rotation+=(D.Rotation-A.Rotation)*Weight;
					V.Slide+=(D.Slide-A.Slide)*Weight;
					V.Orientation=(FQuat::Slerp(FQuat::Identity,D.Orientation*A.Orientation.Inverse(),Weight)*V.Orientation).GetNormalized();
				}
				Context(Clock[j]);
				if (!Job.Project(Now,Issue) || !ReserveForPlayback(Now,Clock[j],Issue)) return false;
			}
			FPassageSweep Trial;
			if (!Inspect(Trial,Low,High)) return false;
			Repairs+=Trial.Checked;
			// Do not let a trial trade a formerly clear preceding span for a
			// later benefit, or move the same hit past its neighbours.
			if (Trial.Length+1.e-6<Old && (Trial.First<0 || Trial.First>=L))
			{
				for (int j=Low;j<High;++j) SweepTest.Spans[j]=Trial.Spans[j];
				SweepTest.Last=FMath::Max(SweepTest.Last,Trial.Last);
				Improved=true;++Applied;
			}
			else for (int j=Low+1;j<High;++j) Curve[j]=MoveTemp(Backup[j-Low-1]);
		}
		if (!Improved) {++L;++Rejected;}
	}
	if (Applied && !Inspect(SweepTest,FirstSpan,Last)) return false;
	Record(Stats.Residual);
	Stats.Fixed=Applied;Stats.Open=SweepTest.Unresolved;Stats.Splits=SweepTest.Splits;
	Stats.Intervals=Last-FirstSpan; Stats.Rechecked=Repairs;Stats.Merit=SweepTest.Length;
	for (const auto& W:SweepTest.Spans) if (W.Peak.Length>0.) ++Stats.Hits;
	UE_LOG(LogTemp,Display,TEXT("Relation sweep %d support=%d intervals=%d first=%d residual=%d merit=%.5f->%.5f pairs=%d splits=%d open=%d repairs=%d/%d revisited=%d ms=%.1f"),
		I,Skin.SupportOnly,SweepTest.Checked,First,SweepTest.First,Before,SweepTest.Length,SweepTest.Candidates,SweepTest.Splits,
		SweepTest.Unresolved,Applied,Rejected,Repairs,(FPlatformTime::Seconds()-T)*1000.);
	Job.Rows.Reset();Job.Goals.Reset();
	return true;
}

bool FRelationPath::Build(const Input::FInputSnapshot& Snap,AssetEdit::FIssue& Issue,bool PublishesMotion)
{
	const auto& Actor=Job.Actor;
	Job.PathReview.SetNum(Actor.Relations.Num());
	for (int j=0;j<Actor.Relations.Num();++j) Job.PathReview[j].Selection=Job.Option[j];
	bool Static=true;
	for (const auto& R:Actor.Relations)
		if (R.Range.Begin<R.Hold.Begin || R.Hold.End<R.Range.End ||
			R.Range.Begin>Actor.Times[0] || R.Range.End<Actor.Times.Last()) Static=false;
	if (Static && Actor.Tracks.IsEmpty() && Actor.Retained.IsEmpty() && Actor.Groups.IsEmpty() && Actor.Signals.IsEmpty() && Snap.Bindings.FindChecked(Actor.Clip->Alias).bReferenceBase) return true;
	if (PreserveThrough<0)
	{
		Rails.SetNum(Job.Geometry.Num());
		for (int i=0;i<Rails.Num();++i) if (!Seed(i,Rails[i],Issue)) return false;
	}
	Curve.Reserve(Actor.Times.Num());
	for (int Index=Curve.Num();Index<Actor.Times.Num();++Index)
	{
		const auto At=Actor.Times[Index];
		Context(At);
		auto& P=Curve.Add_GetRef(Job.Rest);
		for (int i=0;i<Rails.Num();++i)
		{
			const auto& R=Actor.Relations[i];
			if (At<R.Range.Begin || At>R.Range.End) continue;
			const double T=At.AsDouble();
			double Away=0.;
			if (At<R.Hold.Begin)
				Away=(R.Hold.Begin.AsDouble()-T)/(R.Hold.Begin.AsDouble()-R.Range.Begin.AsDouble());
			else if (At>R.Hold.End)
				Away=(T-R.Hold.End.AsDouble())/(R.Range.End.AsDouble()-R.Hold.End.AsDouble());
			Rails[i].Evaluate(Sweep(Away),P);
		}
		if (!Job.Project(P,Issue)) return false;
	}
	if (!Couple(Snap,Issue)) return false;
	if (!PublishesMotion) return true;
	for (int i=0;i<Rails.Num();++i)
	{
		FRelationSkin Support;
		if (!Support.Build(Job,i,true) || !ClearTravel(i,Support,Issue) ||
			!ClearTravel(i,Job.Surfaces[i],Issue)) return false;
		// A correction on a leaf may also have moved its supporting path.
		// Revalidate that path after the last accepted change, without
		// overwriting either initial witness or charging it on a clean solve.
		if (Job.PathReview[i].Surface.Fixed)
		{
			auto& Review=Job.PathReview[i].Support;
			FPassageSweep Final;
			const int Last=Curve.Num()-1;
			const int Start=FMath::Max(0,PreserveThrough);
			if (!Final.Prepare(Job,Curve,Issue,Start,Last) || !Final.Run(Support,Start,Last,Issue)) return false;
			Review.Rechecked+=Final.Checked;
			Review.Open=Final.Unresolved;Review.Merit=Final.Length;Review.Hits=0;
			Review.Splits+=Final.Splits;Review.Residual={};
			for (const auto& W:Final.Spans) if (W.Peak.Length>0.) ++Review.Hits;
			if (Final.First>=0)
			{
				const auto& H=Final.Spans[Final.First].First;
				Review.Residual={true,H.First,H.Second,FMath::Lerp(Actor.Times[Final.First].AsDouble(),Actor.Times[Final.First+1].AsDouble(),H.Fraction),H.Length};
			}
		}
	}
	return true;
}
bool FRelationPath::Emit(AssetEdit::FIssue& Issue)
{
	for (int i=0;i<Job.Actor.Times.Num();++i)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		if (!Curve.IsEmpty()) Job.Q=Curve[i];
		if (!Job.Emit(Issue)) return false;
	}
	return true;
}
}
