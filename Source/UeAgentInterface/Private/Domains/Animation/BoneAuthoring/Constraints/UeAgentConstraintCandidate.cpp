#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"

namespace UE::UAI::BoneAuthoring
{
using namespace RuleCompiler;
FRuleCandidate::FRuleCandidate(const FConstraintProgram& InProgram):Program(InProgram)
{
	ResetForPlayback();
}
void FRuleCandidate::ResetForPlayback()
{
	// Untracked and derived bones must start at their original defaults.
	// Retain only the allocations, including the effective interval tables.
	Pose.Reset(); Local.Reset(); Component.Reset(); Values.Reset(); Signals.Reset();
	Uncovered.Reset(); Intervals.Reset(); PendingIntervals.Reset();
	bEvaluated=bMissingInput=false;
	EvaluatedRules=EvaluatedDerived=EvaluatedFK=0;
	const int32 N=Program.Skeleton.Bones.Num();
	Pose.SetNum(N); Local.SetNum(N);
	ValidLocal.Init(false,N); PendingLocal.Init(false,N); ValidFK.Init(false,N);
	DirtyRules.Init(true,Program.Rules.Num()); DirtyDerived.Init(true,Program.Derived.Num());
	Values.SetNum(Program.Rules.Num()); ActiveGroups.Init(false,Program.Groups.Num());
	Signals.SetNumZeroed(Program.SignalNames.Num()); ValidSignals.Init(false,Signals.Num());
}
void FRuleCandidate::MarkUsers(TConstArrayView<int32> Users)
{
	for(int32 I:Users)
	{
		if(I<0) DirtyDerived[~I]=true;
		else DirtyRules[I]=true;
	}
}
void FRuleCandidate::PoseChanged(int32 B,bool Rotation,bool Slide,bool Scale)
{
	ValidLocal[B]=false;
	bEvaluated=false;
	PendingLocal[B]=true;
	if(Rotation) MarkUsers(Program.RotationUsers[B]);
	if(Slide) MarkUsers(Program.SlideUsers[B]);
	if(Scale) MarkUsers(Program.ScaleUsers[B]);
	auto Invalidate=[&](auto&& Self,int32 Bone)->void
	{
		if(!ValidFK[Bone]) return;
		ValidFK[Bone]=false;
		for(int32 Child:Program.Children[Bone]) Self(Self,Child);
	};
	Invalidate(Invalidate,B);
}
void FRuleCandidate::SetPose(int32 B,const FJointCoordinates& New)
{
	const auto& Old=Pose[B];
	if(Old.Rotation==New.Rotation && Old.Scale==New.Scale && Old.Slide==New.Slide && Old.Orientation==New.Orientation) return;
	for(int32 I=0;I<int(EJointComponent::Count);++I)
	{
		auto C=EJointComponent(I);
		if(C==EJointComponent::Orientation || !Program.Skeleton.Bones[B].Frame.IsOpen(C)) continue;
		if(ReadScalar(Old,C)!=ReadScalar(New,C)) if(auto* Users=Program.ScalarUsers.Find({B,C})) MarkUsers(*Users);
	}
	PoseChanged(B,Old.Rotation!=New.Rotation || Old.Orientation!=New.Orientation,Old.Slide!=New.Slide,Old.Scale!=New.Scale);
	Pose[B]=New;
}
bool FRuleCandidate::SetSignal(int32 Id,double V)
{
	if(!Signals.IsValidIndex(Id) || !FMath::IsFinite(V) || V<0. || V>1.) return false;
	if(!ValidSignals[Id] || Signals[Id]!=V) { bEvaluated=false; Signals[Id]=V; ValidSignals[Id]=true; MarkUsers(Program.SignalUsers[Id]); }
	return true;
}
void FRuleCandidate::ClearSignal(int32 Id)
{
	if(ValidSignals.IsValidIndex(Id) && ValidSignals[Id]){ValidSignals[Id]=false;bEvaluated=false;MarkUsers(Program.SignalUsers[Id]);}
}
void FRuleCandidate::SetGroup(int32 Group,bool Active)
{
	if(ActiveGroups[Group]==Active) return;
	bEvaluated=false;
	ActiveGroups[Group]=Active;
	for(int32 I=0;I<Program.Rules.Num();++I) if(Program.Rules[I].Group==Group) DirtyRules[I]=true;
}
bool FRuleCandidate::GetLocal(int32 B,AssetEdit::FIssue& Issue)
{
	if(ValidLocal[B]) return true;
	const auto& Frame=Program.Skeleton.Bones[B].Frame;
	FString Error;
	if(!BuildLocalPose(Frame,Pose[B],Local[B],Error)) return Fail(Issue,{TEXT("bones"),Frame.Name.ToString()},MoveTemp(Error));
	ValidLocal[B]=true;
	return true;
}
bool FRuleCandidate::GetComponent(int32 B,AssetEdit::FIssue& Issue)
{
	if(ValidFK[B]) return true;
	// A local interval or swing test never requests component-space FK.
	// Do not allocate (and later copy) a second transform palette for it.
	if(Component.IsEmpty()) Component.SetNum(Pose.Num());
	const auto& Bone=Program.Skeleton.Bones[B];
	if(Bone.Parent!=INDEX_NONE && !GetComponent(Bone.Parent,Issue)) return false;
	if(!GetLocal(B,Issue)) return false;
	Component[B]=Bone.Parent==INDEX_NONE?Local[B]:Local[B]*Component[Bone.Parent];
	ValidFK[B]=true; ++EvaluatedFK; return true;
}
bool FRuleCandidate::Expression(int32 Id,double& V,AssetEdit::FIssue& Issue)
{
	const auto& E=Program.Expressions[Id];
	switch(E.Op)
	{
	case ERuleOp::Constant: V=E.Number; return true;
	case ERuleOp::Scalar:
		V=ReadScalar(Pose[E.Scalar.Bone],E.Scalar.Component);
		if(!FMath::IsFinite(V)) return Fail(Issue,E.Source,TEXT("Candidate coordinate is non-finite."));
		return true;
	case ERuleOp::Signal:
		if(!ValidSignals[E.Signal]) {bMissingInput=true;return Fail(Issue,E.Source,TEXT("No current value for action signal ")+Program.SignalNames[E.Signal].ToString());}
		V=Signals[E.Signal]; return true;
	case ERuleOp::Direction:
	{
		for(int32 B:{E.From,E.To,E.Space}) if(B!=INDEX_NONE && !GetComponent(B,Issue)) return false;
		FVector Delta=Component[E.To].GetTranslation()-Component[E.From].GetTranslation();
		if(!Delta.Normalize()) return Fail(Issue,E.Source,FString::Printf(TEXT("Direction %s to %s has zero or degenerate length."),*Program.Skeleton.Bones[E.From].Frame.Name.ToString(),*Program.Skeleton.Bones[E.To].Frame.Name.ToString()));
		if(E.Space!=INDEX_NONE)
		{
			const FQuat G=Component[E.Space].GetRotation()*Program.ZeroComponentRotation[E.Space].Inverse();
			Delta=G.UnrotateVector(Delta);
		}
		V=Delta[E.Axis]; return true;
	}
	case ERuleOp::If:
	{
		double Condition;
		if(!Expression(E.Args[0],Condition,Issue)) return false;
		return Expression(E.Args[Condition!=0.?1:2],V,Issue);
	}
	case ERuleOp::Curve:
	{
		double X; if(!Expression(E.Args[0],X,Issue)) return false;
		V=Curve(E.Points,X); return FMath::IsFinite(V) || Fail(Issue,E.Source,TEXT("Nonfinite interpolated value."));
	}
	default:
	{
		TArray<double,TInlineAllocator<4>> A;
		for(int32 Child:E.Args) if(!Expression(Child,A.AddDefaulted_GetRef(),Issue)) return false;
		if(Compute(E.Op,A,V)) return true;
		TArray<FString> Inputs; for(double X:A) Inputs.Add(FString::SanitizeFloat(X));
		return Fail(Issue,E.Source,TEXT("Operation is undefined for candidate inputs [")+FString::Join(Inputs,TEXT(", "))+TEXT("]."));
	}
	}
}
bool FRuleCandidate::EvaluateRule(int32 Id,FConstraintValue& Out,AssetEdit::FIssue& Issue)
{
	const auto& R=Program.Rules[Id]; FConstraintValue V;
	V.bActive=R.Group==INDEX_NONE || ActiveGroups[R.Group];
	if(V.bActive)
	{
		++EvaluatedRules;
		if(R.Kind==EConstraintKind::Region)
		{
			for(int32 I=0;I<R.Axes.Num();++I)
			{
				double X,C,Radius;
				if(!Expression(R.Axes[I],X,Issue) || !Expression(R.Center[I],C,Issue)) return false;
				const int32 Source=X<C?R.Negative[I]:R.Positive[I];
				if(!Expression(Source,Radius,Issue)) return false;
				if(Radius<=0.) return Fail(Issue,Program.Expressions[Source].Source,FString::Printf(TEXT("Radius %.9g is not positive for the current candidate."),Radius));
				V.Measured+=FMath::Square((X-C)/Radius);
			}
			if(!FMath::IsFinite(V.Measured)) return Fail(Issue,R.Source,TEXT("Nonfinite normalized squared region distance."));
			V.Upper=1.; V.NormalizedMargin=1.-FMath::Sqrt(V.Measured);
		}
		else
		{
			if(!Expression(R.Measured,V.Measured,Issue)) return false;
			double L=0.,U=0.;
			if(R.Lower!=INDEX_NONE) { if(!Expression(R.Lower,L,Issue)) return false; V.Lower=L; }
			if(R.Upper==R.Lower && R.Upper!=INDEX_NONE) V.Upper=L;
			else if(R.Upper!=INDEX_NONE) { if(!Expression(R.Upper,U,Issue)) return false; V.Upper=U; }
			if(V.Lower && V.Upper && *V.Upper>*V.Lower) V.NormalizedMargin=FMath::Min(V.LowerSlack(),V.UpperSlack())/(*V.Upper-*V.Lower);
			else if(V.Lower.IsSet()!=V.Upper.IsSet() && R.MarginScale>0.) V.NormalizedMargin=(V.Lower?V.LowerSlack():V.UpperSlack())/R.MarginScale;
		}
	}
	Out=MoveTemp(V); return true;
}
bool FRuleCandidate::Evaluate(AssetEdit::FIssue& Issue){return EvaluateImpl(false,Issue);}
bool FRuleCandidate::EvaluateKnown(AssetEdit::FIssue& Issue){return EvaluateImpl(true,Issue);}
bool FRuleCandidate::ReadPlayback(TConstArrayView<int32> TrackByBone, TConstArrayView<FTransform> Locals, AssetEdit::FIssue &Issue,
	TConstArrayView<FJointCoordinates> Reference)
{
	if (TrackByBone.Num() != Pose.Num() || (!Reference.IsEmpty() && Reference.Num()!=Pose.Num()))
		return Fail(Issue, {TEXT("bones")}, TEXT("Playback track map does not cover the compiled skeleton."));
	for (int B = 0; B < Pose.Num(); ++B)
	{
		const int Track = TrackByBone[B];
		if (Track == INDEX_NONE)
			continue;
		FJointCoordinates Q;
		FPoseResidual Residual;
		FString Why;
		const auto &Frame = Program.Skeleton.Bones[B].Frame;
		if (!Locals.IsValidIndex(Track))
			return Fail(Issue, {TEXT("bones"), Frame.Name.ToString()}, TEXT("Mapped native track is missing."));
		if (!ReadLocalPose(Frame, Locals[Track], Q, Residual, Why, Reference.IsEmpty() ? &Pose[B] : &Reference[B]))
			return Fail(Issue, {TEXT("bones"), Frame.Name.ToString()}, MoveTemp(Why));
		Pose[B] = Q;
		Local[B] = Locals[Track];
		ValidLocal[B] = true;
		PendingLocal[B] = false;
	}
	ValidFK.Init(false, Pose.Num());
	DirtyRules.Init(true, Values.Num());
	DirtyDerived.Init(true, Program.Derived.Num());
	bEvaluated = false;
	return EvaluateImpl(true, Issue, TrackByBone);
}
bool FRuleCandidate::EvaluateImpl(bool AllowMissing,AssetEdit::FIssue& Issue,TConstArrayView<int32> PlaybackTracks)
{
	EvaluatedFK=EvaluatedRules=EvaluatedDerived=0;
	auto Coverage=[&](){if(AllowMissing || Uncovered.IsEmpty())return true;const auto& C=Uncovered.CreateConstIterator().Value();return Fail(Issue,C.Source,C.Reason);};
	if(bEvaluated) return Coverage();
	for(int32 I=0;I<Program.Derived.Num();++I)
	{
		if(!DirtyDerived[I]) continue;
		const auto& D=Program.Derived[I]; double X;
	if (!PlaybackTracks.IsEmpty() && PlaybackTracks[D.Target.Bone] != INDEX_NONE)
	{
		DirtyDerived[I] = false;
		continue;
	}
		if(!Expression(D.Expression,X,Issue)) return false;
		auto& Coordinates=Pose[D.Target.Bone];
		if(X!=ReadScalar(Coordinates,D.Target.Component))
		{
			WriteScalar(Coordinates,D.Target.Component,X);
			if(const auto* Users=Program.ScalarUsers.Find(D.Target)) MarkUsers(*Users);
			PoseChanged(D.Target.Bone,D.Target.Component<EJointComponent::SlideX,
				D.Target.Component>=EJointComponent::SlideX && D.Target.Component<EJointComponent::ScaleX,D.Target.Component>=EJointComponent::ScaleX);
		}
		DirtyDerived[I]=false; ++EvaluatedDerived;
	}
	for(TConstSetBitIterator<> It(PendingLocal); It; ++It)
	{
		const int32 B=It.GetIndex();
		if(!GetLocal(B,Issue)) return false;
		PendingLocal[B]=false;
	}
	for(TConstSetBitIterator<> It(DirtyRules); It; ++It)
	{
		const int32 I=It.GetIndex();
		bMissingInput=false;
		if(!EvaluateRule(I,Values[I],Issue))
		{
			if(!AllowMissing || !bMissingInput)return false;
			Uncovered.Add(I,{Issue.Key,Issue.Message});Values[I]={};Issue={};
		}
		else Uncovered.Remove(I);
		DirtyRules[I]=false;
		const int32 Measured=Program.Rules[I].Measured;
		if(Measured!=INDEX_NONE && Program.Expressions[Measured].Op==ERuleOp::Scalar)
			PendingIntervals.Add(Program.Expressions[Measured].Scalar);
	}
	for(const FRuleScalar S:PendingIntervals)
	{
		FEffectiveInterval R;
		for(int32 I:Program.IntervalRules.FindChecked(S))
		{
			const auto& V=Values[I]; if(!V.bActive) continue;
			if(V.Lower && (!R.Lower || *V.Lower>*R.Lower)) { R.Lower=V.Lower; R.LowerRule=I; }
			if(V.Upper && (!R.Upper || *V.Upper<*R.Upper)) { R.Upper=V.Upper; R.UpperRule=I; }
		}
		if(R.Lower && R.Upper && *R.Lower<*R.Upper)
		{
			const double X=ReadScalar(Pose[S.Bone],S.Component);
			R.NormalizedMargin=FMath::Min(X-*R.Lower,*R.Upper-X)/(*R.Upper-*R.Lower);
			if(const double* M=Program.AxisMargins.Find(S)) R.TargetMargin=*M;
		}
		if(R.Lower || R.Upper) Intervals.Add(S,MoveTemp(R));
		else Intervals.Remove(S);
	}
	PendingIntervals.Reset();
	bEvaluated=true;
	return Coverage();
}
bool FRuleCandidate::ReadComponentTransform(int32 B,FTransform& Out,AssetEdit::FIssue& Issue)
{
	if(!Program.Skeleton.Bones.IsValidIndex(B)) return Fail(Issue,{TEXT("bones")},TEXT("Unknown compiled bone index."));
	if((!bEvaluated && !Evaluate(Issue)) || !GetComponent(B,Issue)) return false;
	Out=Component[B];
	return true;
}
}
