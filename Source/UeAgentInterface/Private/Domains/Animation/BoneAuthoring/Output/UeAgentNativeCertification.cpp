#include "Domains/Animation/BoneAuthoring/Output/UeAgentNativeCertification.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"

namespace UE::UAI::BoneAuthoring::Output::NativeSpan
{
FBranches::FBranches(const FConstraintProgram& Program,int KeyCount)
{
	for (int B=0;B<Program.Skeleton.Bones.Num();++B)
		if (Program.Skeleton.Bones[B].Frame.Rotation==EJointRotation::Hinge) Hinges.Add(B);
	Starts.Reserve(KeyCount*Hinges.Num());
}

TConstArrayView<FJointCoordinates> FBranches::Before(int Left,int Right,const FRuleCandidate& Pose)
{
	if (Left==Right || Hinges.IsEmpty() || Left>=(Starts.Num()/Hinges.Num())) return {};
	Nearest=Pose.GetPose();
	for (int I=0;I<Hinges.Num();++I) Nearest[Hinges[I]].Rotation.X=Starts[Left*Hinges.Num()+I];
	return Nearest;
}

void FBranches::Observe(int Index,const FRuleCandidate& Pose)
{
	if (Index*Hinges.Num()==Starts.Num())
		for (int H:Hinges) Starts.Add(Pose.GetPose()[H].Rotation.X);
}

void FEnvelope::FRate::Compose(const FTransform& A,const FTransform& B)
{
	const double L=FMath::Max(A.GetTranslation().Length(),B.GetTranslation().Length());
	const double S=FMath::Max(A.GetScale3D().GetAbsMax(),B.GetScale3D().GetAbsMax());
	Linear+=Scale*FVector::Distance(A.GetTranslation(),B.GetTranslation())+(Scale*Spin+Stretch)*L;
	Spin+=FArc::SpeedBound(A.GetRotation(),B.GetRotation());
	Stretch=Stretch*S+Scale*(A.GetScale3D()-B.GetScale3D()).GetAbsMax();
	Scale*=S;
}

static FBand Bound(const FNumericConstraint& Rule,TConstArrayView<FBand> X)
{
	if (Rule.Kind==EConstraintKind::Region)
	{
		const FBand R=Radius(Rule,X);
		return R.Known()?FBand{1.-R.High,1.-R.Low}:FBand{};
	}
	if (!X.IsValidIndex(Rule.Measured)) return {};
	const auto Y=X[Rule.Measured];
	if (!Y.Known()) return {};
	FBand Gap{DBL_MAX,DBL_MAX};
	if (Rule.Lower>=0)
	{
		const auto Lo=X[Rule.Lower];
		if (!Lo.Known()) return {};
		Gap={Y.Low-Lo.High,Y.High-Lo.Low};
	}
	if (Rule.Upper>=0 || Rule.Kind==EConstraintKind::Lock)
	{
		const int Id=Rule.Upper>=0?Rule.Upper:Rule.Lower;
		if (!X.IsValidIndex(Id) || !X[Id].Known()) return {};
		const auto Hi=X[Id];
		Gap={FMath::Min(Gap.Low,Hi.Low-Y.High),FMath::Min(Gap.High,Hi.High-Y.Low)};
	}
	return Gap;
}

void FEnvelope::Check(const FPlayedPhysics& Read,const Preview::FNativeClip& Clip,const FRuleCandidate& Center,
	TConstArrayView<FTransform> CenterWorld,int Left,bool Step)
{
	const int Right=Left+1;
	const auto A=Read.Keys[Left],B=Read.Keys[Right];
	const auto& Program=Read.Program;
	const auto& Rig=Program.Skeleton.Bones;
	const int Count=Rig.Num();
	const bool HasLocks=!Read.Locks.IsEmpty();
	const int64 Prior=Unknown+Exposed;
	++Spans;
	// FTransform::Blend may snap to a key within a tiny weight margin.
	// Include both limiting values, even at a step/discontinuity.
	constexpr double Half=.50001;
	Arcs.Reset(Count);
	Arcs.AddDefaulted(Count);
	Mapped.Init(false,Count);
	FRate Parent;
	if (HasLocks)
	{
		Parent.Compose(Read.Frames[Left].Component,Read.Frames[Right].Component);
		Rates.SetNum(Count);
	}
	bool Whole=true;
	for (int I=0;I<Count;++I)
	{
		const int T=Read.Bones[I];
		const auto& Bone=Rig[I];
		if (T<0) {Whole=false;continue;}
		const auto& Track=Clip.Tracks[T];
		if (!Track.Owned.IsValidIndex(Right) || !Track.Owned[Left] || !Track.Owned[Right]
			|| !Track.Positions.IsValidIndex(Right) || !Track.Rotations.IsValidIndex(Right) || !Track.Scales.IsValidIndex(Right))
		{ Whole=false;continue; }
		auto Key=[&](int K)
		{
			return FTransform(FQuat(Track.Rotations[K]).GetNormalized(),FVector(Track.Positions[K]),FVector(Track.Scales[K]));
		};
		auto V=Key(Left),W=Key(Step?Left:Right);
		if (Bone.Parent>=0)
		{
			Mapped[I]=true;
			Arcs[I].Build(Bone.Frame,V,W,Center.GetPose()[I],Half);
		}
		if (HasLocks && Whole)
		{
			V.ScaleTranslation(.01);
			W.ScaleTranslation(.01);
			Rates[I]=Bone.Parent<0?Parent:Rates[Bone.Parent];
			Rates[I].Compose(V,W);
		}
	}
	Signals.Init(FBand{},Program.SignalNames.Num());
	for (const auto& S:Read.Signals)
	{
		const int Id=Program.SignalNames.IndexOfByKey(S.Name);
		if (Id<0 || S.Keys.IsEmpty()) continue;
		auto& R=Signals[Id];
		R=FBand::Hull(S.Value(A),S.Value(B));
		for (int K=Algo::LowerBoundBy(S.Keys,A,[](const auto& P){return P.Key;});K<S.Keys.Num() && S.Keys[K].Key<B;++K)
			R={FMath::Min(R.Low,S.Keys[K].Value),FMath::Max(R.High,S.Keys[K].Value)};
	}
	auto Scalar=[&](FRuleScalar S)->FBand
	{
		const int I=S.Bone;
		if (I<0 || I>=Count || !Mapped[I] || S.Component==EJointComponent::Orientation) return {};
		using J=EJointComponent;
		const auto& Frame=Rig[I].Frame;
		const auto& Track=Clip.Tracks[Read.Bones[I]];
		double R=0.;
		if (S.Component>=J::SlideX)
		{
			if (S.Component>=J::ScaleX)
			{
				const int Id=int(S.Component)-int(J::ScaleX);
				if (!Step && (Frame.ScaleAxes&(1<<Id)))
					R=Half*FMath::Abs((double(Track.Scales[Right][Id])-Track.Scales[Left][Id])/Frame.ZeroLocal.GetScale3D()[Id]);
			}
			else if (!Step && (Frame.SlideAxes&(1<<(int(S.Component)-int(J::SlideX)))))
				R=Half*FVector::Distance(FVector(Track.Positions[Right]),FVector(Track.Positions[Left]));
		}
		else
		{
			const int Axis=S.Component>=J::RotX?int(S.Component)-int(J::RotX):S.Component>=J::Twist?int(S.Component)-int(J::Twist):0;
			R=Arcs[I].Angular[Axis];
			if (R<0.) return {};
		}
		const double C=RuleCompiler::ReadScalar(Center.GetPose()[I],S.Component);
		return {C-R,C+R};
	};
	Values.Reset(Program.Expressions.Num());
	for (const auto& E:Program.Expressions)
	{
		const FBand R=E.Op==ERuleOp::Scalar?Scalar(E.Scalar):
			E.Op==ERuleOp::Signal && Signals.IsValidIndex(E.Signal)?Signals[E.Signal]:Compute(E,Values);
		Values.Add(R);
	}
	for (int I=0;I<Program.Rules.Num();++I)
	{
		const auto& Rule=Program.Rules[I];
		if (Read.Groups.IsValidIndex(Rule.Group))
		{
			const auto& Active=Read.Groups[Rule.Group];
			if (Active.Begin>=B || Active.End<=A) continue;
		}
		++Rows;
		const auto Gap=Center.GetUncoveredRules().Contains(I)?FBand{}:Bound(Rule,Values);
		// This is a lower bound, not a sampled or inferred violation.
		if (Gap.Known() && Gap.Low>1.e-10) {++Safe;continue;}
		if (FirstLeft<0) {FirstLeft=Left;FirstRule=I;}
		if (Gap.Known()) ++Exposed; else ++Unknown;
	}
	for (const auto& L:Read.Locks)
	{
		if (L.Range.Begin>=B || L.Range.End<=A) continue;
		++Locks;
		if (!Whole || !L.Ready) continue;
		++BoundedLocks;
		FRate Target;
		FTransform To;
		if (L.To<0)
		{
			Target.Compose(L.External[Left],L.External[Right]);
			To.Blend(L.External[Left],L.External[Right],.5);
		}
		else
		{
			Target=Rates[L.To];
			Target.Compose(L.OnB,L.OnB);
			To=L.OnB*CenterWorld[L.To];
		}
		FRate Body=Rates[L.From];
		Body.Compose(L.OnA,L.OnA);
		const FTransform Site=L.OnA*CenterWorld[L.From];
		const FQuat Q=To.GetRotation().Inverse();
		const FVector Rel=Q.RotateVector(Site.GetTranslation()-To.GetTranslation());
		auto Gap=Rel-L.Offset.GetTranslation();
		for (int K=0;K<3;++K) if (!(L.Axes&(1<<K))) Gap[K]=0.;
		const double Travel=(Body.Linear+Target.Linear)*Half;
		if (L.Axes) LockCm=FMath::Max(LockCm,100.*(Gap.Length()+Travel+Rel.Length()*Half*Target.Spin));
		if (L.Orientation)
		{
			const double CenterRad=(Q*Site.GetRotation()).AngularDistance(L.Offset.GetRotation());
			LockDeg=FMath::Max(LockDeg,FMath::RadiansToDegrees(CenterRad+(Body.Spin+Target.Spin)*Half));
		}
	}
	if (Prior!=Unknown+Exposed) ++Unresolved;
}

TSharedRef<FJsonObject> FEnvelope::Describe(const FPlayedPhysics& Read) const
{
	auto Out=MakeShared<FJsonObject>();
	Out->SetStringField(TEXT("domain"),TEXT("raw_local_numeric_rows_open_intervals"));
	Out->SetNumberField(TEXT("spans"),Spans);
	Out->SetNumberField(TEXT("unresolved_spans"),Unresolved);
	Out->SetNumberField(TEXT("bounded_clear"),Safe);
	Out->SetNumberField(TEXT("inconclusive"),Exposed);
	Out->SetNumberField(TEXT("unknown"),Unknown);
	Out->SetNumberField(TEXT("rows"),Rows);
	if (FirstLeft>=0)
	{
		const auto& Rule=Read.Program.Rules[FirstRule];
		Out->SetNumberField(TEXT("first_unresolved_s"),Read.Keys[FirstLeft].AsDouble());
		Out->SetStringField(TEXT("first_unresolved_rule"),FString::Join(Rule.SharedSource?*Rule.SharedSource:Rule.Source,TEXT(".")));
	}
	if (Locks)
	{
		Out->SetNumberField(TEXT("locks"),Locks);
		Out->SetNumberField(TEXT("bounded_locks"),BoundedLocks);
		if (BoundedLocks)
		{
			Out->SetNumberField(TEXT("lock_upper_cm"),LockCm);
			Out->SetNumberField(TEXT("lock_upper_deg"),LockDeg);
		}
	}
	Out->SetStringField(TEXT("decoder"),TEXT("measured_only"));
	return Out;
}
}
