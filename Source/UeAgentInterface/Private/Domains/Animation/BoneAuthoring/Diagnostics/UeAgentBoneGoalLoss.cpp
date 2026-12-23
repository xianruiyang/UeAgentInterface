#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneGoalLoss.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneContactReadback.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentBoneConstraints.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneGoalRelation.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneTargetInputs.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneWindowRefinement.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Diagnostics
{
void FGoalInputs::Capture(const Preview::FNativeClip& Clip,const FConstraintProgram& Program,
                          TConstArrayView<FActionView> Views,const Input::FInputSnapshot& Frozen)
{
	const auto* Binding=Frozen.Bindings.Find(Clip.Alias);
	ReferenceBase=Binding && Binding->bReferenceBase;
	for (const auto& View : Views)
	{
		const auto& Op=*View.Operation;
		Settings.FindOrAdd(Op.Use.Bone);
		auto& A=Actions.FindOrAdd(FString::Join(Op.Use.Source,TEXT(".")));
		A.End=Op.Use.Range.End;
		if (View.Changes)
			for (const auto& V : *View.Changes)
				A.Changes.Add({V.At,V.Version,V.Compared,V.ChangedTarget,V.Left,V.Before,V.After});
		if (Input::Relation::Band(View.Goal)) continue;
		for (int I=0; I<Op.Keys.Num(); ++I)
		{
			const auto& K=Op.Keys[I];
			if (!K.LockedTime) continue;
			auto& Point=A.Samples.FindOrAdd(*K.LockedTime);
			Point.Key=I;
			auto Value=K.Value;
			if (Input::Relation::Normalize(View.Goal,Value)) Point.Author=Value;
		}
	}
	// Reuse only frozen component-space values. Even an unobserved moving
	// reference must not trigger another Sequence seek for diagnostics.
	if (Binding && Frozen.Owner==Clip.Alias)
		for (const auto& S : Clip.MotionReadback->Series)
		{
			if (S.Contact || Input::Relation::Missing(S.Goal)) continue;
			const auto* Bone=Binding->Skeleton.IndexByName.Find(S.Bone);
			auto* Action=Actions.Find(S.Source);
			if (!Action || !Bone) continue;
			for (const auto& P : S.Points)
			{
				const auto* Time=Frozen.Times.Find(P.Time);
				const auto* Pose=Time ? Time->Poses.Find(Clip.Alias) : nullptr;
				FTransform Ref;
				if (!Pose || !Pose->NativeComponent.IsValidIndex(*Bone) ||
				    !Frozen.ReferenceWorld(S.Ref,*Time,Pose->NativeComponent,Ref)) continue;
				const auto Anchor=S.Anchor*(Pose->NativeComponent[*Bone]*Pose->ComponentWorld);
				FVector4d Value;
				if (S.Goal.Mode==Input::EGoalMode::Exact) Value=Readback::Value(S.Channel,Anchor,Ref);
				else if (Input::Relation::Observe(S.Goal,Anchor,Ref,Value)) continue;
				Action->Samples.FindOrAdd(P.Time).Sequence=Value;
			}
		}
	for (const auto& W : Clip.Windows)
		for (const auto& Side : W.Witnesses)
			for (int Id : Side.Actual.NearLimits)
			{
				if (Limits.Contains(Id) || !Program.Rules.IsValidIndex(Id)) continue;
				const auto& Rule=Program.Rules[Id];
				auto& Limit=Limits.Add(Id);
				Limit.Path=FString::Join(Rule.Source,TEXT("."));
				if (!Program.Expressions.IsValidIndex(Rule.Measured)) continue;
				const auto& E=Program.Expressions[Rule.Measured];
				if (E.Op==ERuleOp::Scalar && Program.Skeleton.Bones.IsValidIndex(E.Scalar.Bone))
					Limit.Bone=Program.Skeleton.Bones[E.Scalar.Bone].Frame.Name;
			}
}

void FGoalLoss::Observe(const FSeries& S,const FValues& Plan,const FValues& Candidate,const FValues& Native,
                        const FGoalInputs& Inputs)
{
	const auto* Source=Inputs.Actions.Find(S.Source);
	if (!Source || S.Points.IsEmpty()) return;
	++SeriesCount;
	const bool Band=Input::Relation::Band(S.Goal);
	const bool Missing=Input::Relation::Missing(S.Goal)!=nullptr;
	using FValue=TOptional<FVector4d>;
	auto Distance=[&](const FValue& A,const FValue& B)->TOptional<double> {
		FVector D;
		if (!A || !B || !Readback::Difference(S.Channel,S.Axes,*A,*B,D)) return {};
		return D.Size();
	};
	TOptional<double> Prior;
	for (int I=0; I<S.Points.Num(); ++I)
	{
		const auto At=S.Points[I].Time;
		const auto* InputPoint=Source->Samples.Find(At);
		auto ToTarget=[&](const FValue& V)->TOptional<double> {
			if (Missing || !V) return {};
			if (Band) return FMath::Abs(V->X-Input::Relation::Clamp(S.Goal,V->X));
			return Distance(Plan[I],V);
		};
		FSample Current;
		Current.Index=I;
		Current.Series=&S;
		Current.Native=ToTarget(Native[I]);
		Current.Candidate=ToTarget(Candidate[I]);
		Current.Transfer=Distance(Candidate[I],Native[I]);
		if (InputPoint)
		{
			Current.Sequence=ToTarget(InputPoint->Sequence);
			Current.Key=InputPoint->Key;
			if (Current.Key!=INDEX_NONE)
			{
				++Keys;
				Current.KeyPlan=Distance(InputPoint->Author,Plan[I]);
				Current.KeyNative=Distance(InputPoint->Author,Native[I]);
				KeyPlans+=Current.KeyPlan.IsSet();
				KeyNative+=Current.KeyNative.IsSet();
			}
		}
		++Points;
		NativePoints+=Current.Native.IsSet();
		Candidates+=Current.Candidate.IsSet();
		Transfers+=Current.Transfer.IsSet();
		Sequences+=Current.Sequence.IsSet();
		if (I>0)
		{
			auto& Chord=Current.Before;
			Chord.Seconds=At.AsDouble()-S.Points[I-1].Time.AsDouble();
			if (Chord.Seconds>0.)
			{
				if (Prior && Current.Native)
				{
					Integrated+=.5*Chord.Seconds*(FMath::Square(*Prior)+FMath::Square(*Current.Native));
					Seconds+=Chord.Seconds;
				}
				auto Measure=[&](const FValues& V,FVector& Delta)->TOptional<double> {
					if (!V[I-1] || !V[I] || !Readback::Difference(S.Channel,S.Axes,*V[I-1],*V[I],Delta)) return {};
					return Delta.Size()/Chord.Seconds;
				};
				FVector P,C,N;
				if (!Band && !Missing) Chord.Plan=Measure(Plan,P);
				Chord.Candidate=Measure(Candidate,C);
				Chord.Native=Measure(Native,N);
				if (Chord.Native && Chord.Plan) Chord.VelocityError=(N-P).Size()/Chord.Seconds;
				if (Chord.Plan && Chord.Candidate && Chord.Native)
				{
					++Chords;
					TargetTravel+=P.Size();
					CandidateTravel+=C.Size();
					NativeTravel+=N.Size();
				}
				for (auto* Peak : {&GridPeak,&KeyPeak})
					if (Peak->Series==&S && Peak->Index==I-1) Peak->After=Chord;
			}
		}
		Prior=Current.Native;
		if (!Current.Native && !MissingNative.Series) MissingNative=Current;
		if (Current.Native && (!GridPeak.Native || *GridPeak.Native<*Current.Native)) GridPeak=Current;
		if (Current.KeyNative && (!KeyPeak.KeyNative || *KeyPeak.KeyNative<*Current.KeyNative)) KeyPeak=Current;
	}
	for (const auto& D : Source->Changes)
	{
		if (D.At<S.Points[0].Time || S.Points.Last().Time<D.At) continue;
		Compared+=D.Compared;
		ChangedTarget+=D.ChangedTarget;
		if (D.After-D.Before<=Increase.After-Increase.Before) continue;
		Increased=&S;
		Increase=D;
	}
}
namespace
{
void ReportLossContext(FJsonObject& Row,const Preview::FNativeClip& Clip,const FGoalInputs& Inputs,
                       const Readback::FSeries& S,Input::FRational At,bool Held,
                       const TMap<const Readback::FSeries*,Readback::FValues>& Contacts)
{
	const auto* Action=Inputs.Actions.Find(S.Source);
	if (!Action) return;
	const bool Left=At==Action->End;
	auto Context=MakeShared<FJsonObject>();
	// A limit, a spring setting or a contact on a sampled side does
	// not identify the cause of a residual. Keep them as observations.
	const Trajectory::FWindowWitness* Match=nullptr;
	for (const auto& Window : Clip.Windows)
		for (const auto& Side : Window.Witnesses)
		{
			if (Side.At!=At || !Side.Actual.LimitsObserved || !Side.PlaybackKey) continue;
			if (Held && Side.Exact) Match=&Side;
			else if (!Side.Exact && Side.Left==Left && !Match) Match=&Side;
		}
	if (Match)
	{
		const auto& M=Match->Actual;
		Context->SetStringField(TEXT("hard_side"),Match->Exact ? TEXT("key") : Match->Left ? TEXT("incoming") : TEXT("outgoing"));
		Context->SetNumberField(TEXT("binding_hard_ratio"),M.Hard);
		Context->SetNumberField(TEXT("binding_near_limits"),M.NearLimits.Num());
		TArray<TSharedPtr<FJsonValue>> Rules;
		for (int Id : M.NearLimits)
			if (const auto* Rule=Inputs.Limits.Find(Id); Rule && Rule->Bone==S.Bone)
				Rules.Add(MakeShared<FJsonValueString>(Rule->Path));
		if (Rules.Num()) Context->SetArrayField(TEXT("same_bone_scalar_limits"),MoveTemp(Rules));
		if (M.CompressedContacts.Num()) Context->SetNumberField(TEXT("binding_lock_observations"),M.CompressedContacts.Num());
	}
	else Context->SetStringField(TEXT("hard_side"),TEXT("unmeasured"));
	if (const auto* Settings=Inputs.Settings.Find(S.Bone))
	{
		auto Values=MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> Explicit;
		for (const auto& F : *Settings)
		{
			if (!(Left ? F.Range.ContainsLeftLimit(At) : F.Range.Contains(At))) continue;
			if (F.Kept) Values->SetStringField(F.Component.ToString(),TEXT("keep_native"));
			else Values->SetNumberField(F.Component.ToString(),F.Stiffness);
			if (F.Explicit && !F.Kept) Explicit.Add(MakeShared<FJsonValueString>(F.Component.ToString()));
		}
		if (!Values->Values.IsEmpty()) Context->SetObjectField(TEXT("configured_stiffness_or_keep"),Values);
		if (Explicit.Num()) Context->SetArrayField(TEXT("authored_follow"),MoveTemp(Explicit));
	}
	int Responses=0;
	for (const auto& R : Clip.ResponseWindows)
		if (R.Bone==S.Bone && R.BaseDampingMeasured &&
		    (Left ? R.Measured.ContainsLeftLimit(At) : R.Measured.Contains(At))) ++Responses;
	if (Responses) Context->SetNumberField(TEXT("measured_response_axes"),Responses);
	TArray<TSharedPtr<FJsonValue>> ActiveContacts;
	for (const auto& C : Clip.MotionReadback->Series)
	{
		if (!C.Contact || C.Points.IsEmpty() || At<C.Points[0].Time || C.Points.Last().Time<At) continue;
		if (C.Bone!=S.Bone && !(C.Ref.Kind==Input::EReferenceKind::SameTreeBone && C.Ref.Bone==S.Bone)) continue;
		auto Contact=MakeShared<FJsonObject>();
		Contact->SetStringField(TEXT("path"),C.Source);
		Contact->SetStringField(TEXT("mode"),C.SoftContact ? ContactMode(C.SoftContact->Mode) : TEXT("lock"));
		if (const auto* Values=Contacts.Find(&C); Values && C.SoftContact)
		{
			const int I=C.Points.IndexOfByPredicate([&](const auto& P){return P.Time==At;});
			if (Values->IsValidIndex(I) && (*Values)[I])
				if (auto Gap=FContactReadback::GapError(*C.SoftContact,*(*Values)[I]))
					Contact->SetNumberField(TEXT("native_gap_error_cm"),*Gap);
		}
		if (Match)
			for (const auto& Proof : Match->Actual.CompressedContacts)
			{
				if (Proof.Orientation!=(C.Channel==Readback::EChannel::Orientation) ||
				    FString::Join(Proof.Source,TEXT("."))!=C.Source) continue;
				FVector D;
				if (Readback::Difference(C.Channel,Proof.Axes,Proof.Target,Proof.Measured,D))
					Contact->SetNumberField(Proof.Orientation ? TEXT("lock_error_deg") : TEXT("lock_error_cm"),D.Size());
			}
		ActiveContacts.Add(MakeShared<FJsonValueObject>(Contact));
	}
	if (ActiveContacts.Num()) Context->SetArrayField(TEXT("same_bone_contacts"),MoveTemp(ActiveContacts));
	int Pairs=0;
	double Segment=0.,Gap=0.,Area=0.;
	bool Inside=false;
	for (const auto& Hit : Clip.CollisionPlayback)
	{
		if (Hit.At!=At || !Hit.CandidateMeasured) continue;
		if (Held)
		{
			Input::FRational End;
			const Input::FRational Step{Clip.Rate.Denominator,Clip.Rate.Numerator};
			if (!Hit.NativeAt || At<*Hit.NativeAt || !Hit.NativeAt->Add(Step,End) || !(At<End)) continue;
		}
		if (!((Hit.Side[0]->Id.Instance==Clip.Alias && Hit.Side[0]->Id.Region==S.Bone) ||
		      (Hit.Side[1]->Id.Instance==Clip.Alias && Hit.Side[1]->Id.Region==S.Bone))) continue;
		++Pairs;
		Segment=FMath::Max(Segment,Hit.MaxSegmentCm);
		Gap=FMath::Max(Gap,Hit.MaxNegativeGapCm);
		Area=FMath::Max(Area,Hit.MaxCoplanarCm2);
		Inside|=Hit.Contained;
	}
	if (Pairs)
	{
		Context->SetNumberField(TEXT("same_region_pair_observations"),Pairs);
		if (Segment>0.) Context->SetNumberField(TEXT("max_segment_cm"),Segment);
		if (Gap>0.) Context->SetNumberField(TEXT("max_negative_gap_cm"),Gap);
		if (Area>0.) Context->SetNumberField(TEXT("max_coplanar_cm2"),Area);
		if (Inside) Context->SetBoolField(TEXT("containment"),true);
	}
	else Context->SetStringField(TEXT("same_region"),TEXT("unmeasured"));
	Row.SetObjectField(TEXT("context"),Context);
}
} // namespace

TSharedPtr<FJsonObject> FGoalLoss::Describe(const Preview::FNativeClip& Clip,const FGoalInputs& Inputs,
                                            const TMap<const FSeries*,FValues>& Contacts,double Fps,bool Held) const
{
	if (!SeriesCount) return {};
	auto Row=MakeShared<FJsonObject>();
	Row->SetNumberField(TEXT("windows"),SeriesCount);
	Row->SetNumberField(TEXT("points"),Points);
	Row->SetNumberField(TEXT("sequence_points"),Sequences);
	Row->SetNumberField(TEXT("candidate_points"),Candidates);
	Row->SetNumberField(TEXT("candidate_native_pairs"),Transfers);
	Row->SetNumberField(TEXT("native_points"),NativePoints);
	if (Keys)
	{
		Row->SetNumberField(TEXT("timed_keys"),Keys);
		Row->SetNumberField(TEXT("key_plan_pairs"),KeyPlans);
		Row->SetNumberField(TEXT("key_native_pairs"),KeyNative);
	}
	if (Seconds>0.)
	{
		Row->SetNumberField(TEXT("action_seconds"),Seconds);
		Row->SetNumberField(TEXT("native_error_time_rms"),FMath::Sqrt(Integrated/Seconds));
	}
	if (Chords)
	{
		auto Travel=MakeShared<FJsonObject>();
		Travel->SetNumberField(TEXT("chords"),Chords);
		Travel->SetNumberField(TEXT("plan"),TargetTravel);
		Travel->SetNumberField(TEXT("candidate"),CandidateTravel);
		Travel->SetNumberField(TEXT("native"),NativeTravel);
		Row->SetObjectField(TEXT("matched_travel"),Travel);
	}
	auto Location=[&](const FSeries& S,Input::FRational Time) {
		auto R=MakeShared<FJsonObject>();
		R->SetStringField(TEXT("source"),S.AuthoredSource());
		R->SetStringField(TEXT("reference"),S.RefLabel);
		R->SetStringField(TEXT("bone"),S.Bone.ToString());
		R->SetNumberField(TEXT("axis_mask"),S.Axes);
		R->SetNumberField(TEXT("frame"),Time.AsDouble()*Fps);
		return R;
	};
	auto DescribePeak=[&](const FSample& Peak,const TCHAR* Name) {
		const auto& S=*Peak.Series;
		const auto Time=S.Points[Peak.Index].Time;
		auto R=Location(S,Time);
		if (Peak.Key!=INDEX_NONE) R->SetNumberField(TEXT("key"),Peak.Key);
		if (Peak.KeyPlan) R->SetNumberField(TEXT("key_to_plan"),*Peak.KeyPlan);
		if (Peak.KeyNative) R->SetNumberField(TEXT("key_to_native"),*Peak.KeyNative);
		if (Peak.Sequence) R->SetNumberField(TEXT("sequence_error"),*Peak.Sequence);
		if (Peak.Candidate) R->SetNumberField(TEXT("candidate_error"),*Peak.Candidate);
		if (Peak.Native) R->SetNumberField(TEXT("native_error"),*Peak.Native);
		if (Peak.Transfer) R->SetNumberField(TEXT("candidate_to_native"),*Peak.Transfer);
		auto WriteChord=[&](const FSample::FChord& C,const TCHAR* Label) {
			if (!(C.Seconds>0.)) return;
			auto V=MakeShared<FJsonObject>();
			V->SetNumberField(TEXT("dt_s"),C.Seconds);
			if (C.Plan) V->SetNumberField(TEXT("plan"),*C.Plan);
			if (C.Candidate) V->SetNumberField(TEXT("candidate"),*C.Candidate);
			if (C.Native) V->SetNumberField(TEXT("native"),*C.Native);
			if (C.VelocityError) V->SetNumberField(TEXT("velocity_error"),*C.VelocityError);
			R->SetObjectField(Label,V);
		};
		WriteChord(Peak.Before,TEXT("incoming_chord_per_s"));
		WriteChord(Peak.After,TEXT("outgoing_chord_per_s"));
		ReportLossContext(*R,Clip,Inputs,S,Time,Held,Contacts);
		Row->SetObjectField(Name,R);
	};
	if (GridPeak.Series) DescribePeak(GridPeak,TEXT("worst_native"));
	if (MissingNative.Series)
	{
		const auto& S=*MissingNative.Series;
		const auto& P=S.Points[MissingNative.Index];
		auto R=Location(S,P.Time);
		const TCHAR* Reason=Input::Relation::Missing(S.Goal);
		R->SetStringField(TEXT("reason"),Reason ? Reason :
		    !P.PlanKnown && !Input::Relation::Band(S.Goal) ? TEXT("plan_unmeasured") :
		    TEXT("pose_reference_or_difference_unmeasured"));
		Row->SetObjectField(TEXT("first_unmeasured_native_error"),R);
	}
	if (KeyPeak.Series && (KeyPeak.Series!=GridPeak.Series || KeyPeak.Index!=GridPeak.Index))
		DescribePeak(KeyPeak,TEXT("worst_author_key"));
	else if (KeyPeak.Series) Row->SetBoolField(TEXT("worst_author_key_at_native_peak"),true);
	Row->SetNumberField(TEXT("retention_comparisons"),Compared);
	if (ChangedTarget) Row->SetNumberField(TEXT("changed_target_skips"),ChangedTarget);
	if (Increased)
	{
		auto R=Location(*Increased,Increase.At);
		R->SetStringField(TEXT("side"),Increase.Left ? TEXT("incoming") : TEXT("outgoing"));
		R->SetNumberField(TEXT("from_retention"),Increase.Version-1);
		R->SetNumberField(TEXT("to_retention"),Increase.Version);
		R->SetNumberField(TEXT("before_error"),Increase.Before);
		R->SetNumberField(TEXT("after_error"),Increase.After);
		Row->SetObjectField(TEXT("largest_retained_increase"),R);
	}
	return Row;
}
} // namespace UE::UAI::BoneAuthoring::Diagnostics
