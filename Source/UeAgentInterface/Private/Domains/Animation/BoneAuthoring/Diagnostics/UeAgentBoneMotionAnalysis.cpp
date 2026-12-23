#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneMotionAnalysis.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneMotionSummary.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneGoalLoss.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneGoalRelation.h"
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentActiveMotion.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentHardDomain.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Diagnostics
{
using Readback::Difference;
using Readback::EChannel;
using Readback::FSeries;
using Readback::FValues;

bool FPeak::Record(double Value, FRational A, FRational B, const FSeries& S, int32 Key)
{
	if (!FMath::IsFinite(Value) || Value <= Size)
		return false;
	Size = Value;
	Begin = A;
	End = B;
	Source = S.AuthoredSource();
	Bone = S.Bone;
	Index = Key;
	return true;
}

TSharedRef<FJsonObject> FPeak::Describe(double Fps) const
{
	auto Row = MakeShared<FJsonObject>();
	Row->SetNumberField(TEXT("value"), Size);
	Row->SetNumberField(TEXT("frame"), Begin.AsDouble() * Fps);
	if (Begin != End) Row->SetNumberField(TEXT("to"), End.AsDouble() * Fps);
	Row->SetStringField(TEXT("bone"), Bone.ToString());
	Row->SetStringField(TEXT("source"), Source);
	if (Index != INDEX_NONE) Row->SetNumberField(TEXT("key"), Index);
	return Row;
}

namespace
{
int32 Metric(EChannel Channel, const Input::FGoalSpec& Goal)
{
	switch (Goal.Mode)
	{
	case Input::EGoalMode::Direction: return 3;
	case Input::EGoalMode::AxisRange: return Input::Relation::Band(Goal) ? 4 : 7;
	case Input::EGoalMode::Distance: return 5;
	case Input::EGoalMode::CameraProjection: return 6;
	default: return int32(Channel);
	}
}

TOptional<FVector4d> TargetValue(const Input::FGoalSpec& Spec, FVector4d Value)
{
	if (!Input::Relation::Normalize(Spec, Value)) return {};
	return Value;
}

void CompareRange(FPeak& Peak, const FSeries& S, int32 I, const FValues& Observations, int32& Count)
{
	if (!Observations[I]) return;
	const double X = Observations[I]->X;
	const auto T = S.Points[I].Time;
	Peak.Record(FMath::Abs(X - Input::Relation::Clamp(S.Goal, X)), T, T, S);
	++Count;
}

TOptional<FVector> Chord(const FSeries& S, const FValues& V, int32 A, int32 B)
{
	FVector D;
	if (V[A] && V[B] && Difference(S.Channel, S.Axes, *V[A], *V[B], D))
		return D;
	return {};
}

TOptional<double> MatchedSpeed(const FSeries& S, const FValues& V, const FPeak& Peak)
{
	if (Peak.Size < 0. || Peak.Source != S.AuthoredSource() || Peak.Bone != S.Bone)
		return {};
	const int32 A = S.Points.IndexOfByPredicate([&](const auto& P) { return P.Time == Peak.Begin; });
	const int32 B = S.Points.IndexOfByPredicate([&](const auto& P) { return P.Time == Peak.End; });
	if (A >= 0 && B > A)
		if (auto D = Chord(S, V, A, B))
			return D->Size() / (Peak.End.AsDouble() - Peak.Begin.AsDouble());
	return {};
}

void Compare(FPeak& Peak, const FSeries& S, int32 I, const FValues& A, const FValues& B, int32& Count, bool Key)
{
	FVector Delta;
	if (A[I] && B[I] && Difference(S.Channel, S.Axes, *A[I], *B[I], Delta))
	{
		++Count;
		const auto At = S.Points[I].Time;
		Peak.Record(Delta.Size(), At, At, S, Key ? I : INDEX_NONE);
	}
}
} // namespace

void FMotionStats::Observe(const FSeries& S, const FValues& Values, const FFocus& Focus, bool Keys)
{
	TOptional<FVector> Previous;
	double LastStep = 0.;
	for (int32 I = 1; I < S.Points.Num(); ++I)
	{
		const FRational A = S.Points[I - 1].Time, B = S.Points[I].Time;
		const double Dt = B.AsDouble() - A.AsDouble();
		auto D = Chord(S, Values, I - 1, I);
		if (!D || !(Dt > 0.))
		{
			++Unknown;
			Previous.Reset(); // no interpolation across unobserved, untimed or ambiguous samples
			continue;
		}
		const FVector Rate = *D / Dt;
		const int32 K = Keys ? I - 1 : INDEX_NONE;
		if (Focus.Includes({A, B}))
		{
			++Intervals;
			if (Speed.Record(Rate.Size(), A, B, S, K))
				Step = D->Size();
			if (D->IsZero())
			{
				++Pauses;
				Pause.Record(Dt, A, B, S, K);
			}
			if (Previous)
			{
				const double Jump = (Rate - *Previous).Size();
				if (Jump > 0.) Change.Record(Jump, A, A, S, K);
				if (FVector::DotProduct(*Previous, Rate) < 0.)
				{
					++Reversals;
					Reversal.Record(Jump, A, A, S, K);
					// An interior key stands apart if its neighbors are closer to each other
					// than either is to that key. Direction is a chord, not a tangent.
					if (Keys)
						if (auto Across = Chord(S, Values, I - 2, I))
						{
							const double Excess = FMath::Min(LastStep, D->Size()) - Across->Size();
							if (Excess > 0.) Excursion.Record(Excess, A, A, S, K);
						}
				}
			}
		}
		Previous = Rate;
		LastStep = D->Size();
	}
}

void FMotionStats::Write(FJsonObject& Out, const TCHAR* Label, double Fps, bool Keys) const
{
	if (!Intervals && !Unknown) return;
	auto Row = MakeShared<FJsonObject>();
	Row->SetNumberField(TEXT("intervals"), Intervals);
	if (Unknown) Row->SetNumberField(TEXT("unmeasured"), Unknown);
	if (Speed.Size >= 0.)
	{
		auto Peak = Speed.Describe(Fps);
		Peak->SetNumberField(TEXT("step"), Step);
		Row->SetObjectField(TEXT("peak_per_s"), Peak);
	}
	if (Reversals)
	{
		auto Peak = Reversal.Describe(Fps);
		Peak->SetNumberField(TEXT("count"), Reversals);
		Row->SetObjectField(TEXT("reversal_delta_per_s"), Peak);
	}
	if (Change.Size > Reversal.Size)
		Row->SetObjectField(TEXT("velocity_change_per_s"), Change.Describe(Fps));
	if (Pauses)
	{
		auto Peak = Pause.Describe(Fps);
		Peak->SetNumberField(TEXT("count"), Pauses);
		Row->SetObjectField(TEXT("equal_endpoints_s"), Peak);
	}
	if (Keys && Excursion.Size > 0.)
		Row->SetObjectField(TEXT("isolated_key_excess"), Excursion.Describe(Fps));
	Out.SetObjectField(Label, Row);
}

void AnalyzeActions(TConstArrayView<FActionView> Actions, const FFocus& Focus, FSnapshot& Snapshot)
{
	int32 ActionCount = 0, Keys = 0, Untimed = 0, Missing = 0, Bounds = 0;
	for (const auto& View : Actions)
	{
		const auto& Op = *View.Operation;
		if (!Focus.Includes(Op.Use.Range)) continue;
		const bool CountAuthoring = !Op.Rigid || Op.Use.Channel == TEXT("position");
		if (CountAuthoring) ++ActionCount;
		FSeries S;
		if (Op.Rigid) S.RigidSource = Op.Rigid->Source;
		S.Bone = Op.Use.Bone;
		S.Axes = Op.Axes;
		S.Source = FString::Join(Op.Use.Source, TEXT("."));
		S.Channel = Op.Use.Channel == TEXT("orientation") ? EChannel::Orientation :
		            Op.Use.Channel == TEXT("scale") ? EChannel::Scale : EChannel::Position;
		const auto Mode = View.Goal.Mode;
		if (Input::Relation::Missing(View.Goal)) ++Missing;
		if (Input::Relation::Band(View.Goal))
		{
			++Bounds;
			Keys += Op.Keys.Num();
			continue;
		}
		S.Axes = Input::Relation::Axes(Mode, S.Axes);
		auto& Stats = Snapshot.Channels[Metric(S.Channel, View.Goal)];
		FValues Raw, Planned;
		Raw.SetNum(Op.Keys.Num());
		Planned.SetNum(Op.Keys.Num());
		S.Points.SetNum(Op.Keys.Num());
		for (int32 I = 0; I < Op.Keys.Num(); ++I)
		{
			const auto& K = Op.Keys[I];
			const bool Authored = CountAuthoring && (!Op.Rigid || K.Id != TEXT("hold"));
			if (Authored) ++Keys;
			if (!K.LockedTime)
			{
				if (Authored) ++Untimed;
				continue;
			}
			const auto T = *K.LockedTime;
			S.Points[I].Time = T;
			Raw[I] = TargetValue(View.Goal, K.Value);
			Models::FSample Sample;
			if (View.Path && View.Timing &&
			    Motion::SampleTarget(*View.Path, *View.Timing, T, T == Op.Use.Range.End, Sample) == Motion::ETargetState::Active)
			{
				Planned[I] = TargetValue(View.Goal, Sample.Value);
				if (!Focus.At || *Focus.At == T)
					Compare(Stats.KeyToTarget, S, I, Raw, Planned, Stats.ComparedKeys, true);
			}
		}
		Stats.Authored.Observe(S, Raw, Focus, true);
		if (!Op.Rigid && Mode == Input::EGoalMode::Exact && View.Timing && View.Timing->Timing)
			Stats.PlannedPeak.Record(View.Timing->Timing->Peak, Op.Use.Range.Begin, Op.Use.Range.End, S);
		if (Stats.Authored.Speed.Source == S.AuthoredSource())
			Stats.AtAuthorPeak[0] = MatchedSpeed(S, Planned, Stats.Authored.Speed);
	}
	Snapshot.Summary->SetNumberField(TEXT("actions"), ActionCount);
	Snapshot.Summary->SetNumberField(TEXT("keys"), Keys);
	if (Untimed) Snapshot.Summary->SetNumberField(TEXT("untimed_interior_keys"), Untimed);
	if (Missing) Snapshot.Summary->SetNumberField(TEXT("missing_or_suppressed_actions"), Missing);
	if (Bounds) Snapshot.Summary->SetNumberField(TEXT("axis_range_actions_using_bounds"), Bounds);
}

void FSnapshot::Write(FJsonObject& Report) const
{
	const double Fps = Display.AsDecimal();
	Report = *Summary;
	Report.SetNumberField(TEXT("display_fps"), Fps);
	Report.SetStringField(TEXT("rates"), TEXT("Within-action chords. Reversal means negative dot product. Times use Sequence display frames."));
	TArray<FString> Paths;
	auto Compact = [&](FJsonObject& Peak) {
		FString Path;
		if (!Peak.TryGetStringField(TEXT("source"), Path)) return;
		const int32 Id = Paths.AddUnique(Path);
		Peak.RemoveField(TEXT("source"));
		Peak.SetNumberField(TEXT("source_id"), Id);
	};
	const TCHAR* Labels[] = {TEXT("position_cm"), TEXT("orientation_deg"), TEXT("scale_log_ratio"),
	                         TEXT("direction_unit_chord"), TEXT("axis_range_cm"), TEXT("distance_cm"),
	                         TEXT("camera_normalized_xy"), TEXT("axis_projection_cm")};
	for (int32 I = 0; I < int32(UE_ARRAY_COUNT(Labels)); ++I)
	{
		const auto& L = Channels[I];
		auto Row = MakeShared<FJsonObject>();
		if (L.MatchedLoss) Row->SetObjectField(TEXT("matched_loss"),L.MatchedLoss);
		L.Authored.Write(*Row, TEXT("author"), Fps, true);
		L.Target.Write(*Row, TEXT("target"), Fps, false);
		L.Candidate.Write(*Row, TEXT("candidate"), Fps, false);
		L.Native.Write(*Row, TEXT("native"), Fps, false);
		if (L.PlannedPeak.Size >= 0.)
			Row->SetObjectField(TEXT("target_action_peak_per_s"), L.PlannedPeak.Describe(Fps));
		if (L.Authored.Speed.Size >= 0.)
		{
			auto Matched = MakeShared<FJsonObject>();
			const TCHAR* Names[] = {TEXT("target"), TEXT("candidate"), TEXT("native")};
			for (int J = 0; J < 3; ++J)
				if (L.AtAuthorPeak[J]) Matched->SetNumberField(Names[J], *L.AtAuthorPeak[J]);
			if (!Matched->Values.IsEmpty()) Row->SetObjectField(TEXT("at_author_peak_per_s"), Matched);
		}
		auto Delta = [&](const TCHAR* Name, const FPeak& Peak, int32 Compared) {
			if (Peak.Size < 0.) return;
			auto V = Peak.Describe(Fps);
			V->SetNumberField(TEXT("samples"), Compared);
			Row->SetObjectField(Name, V);
		};
		Delta(TEXT("key_to_target"), L.KeyToTarget, L.ComparedKeys);
		Delta(I == 4 ? TEXT("candidate_outside_range") : TEXT("target_to_candidate"), L.TargetToCandidate, L.CandidateSamples);
		Delta(TEXT("candidate_to_native"), L.CandidateToNative, L.NativeSamples);
		Delta(I == 4 ? TEXT("native_outside_range") : TEXT("target_to_native"), L.TargetToNative, L.GridPoints);
		if (L.TargetToLock.Size > 0.)
		{
			auto Competition = L.TargetToLock.Describe(Fps);
			Competition->SetStringField(TEXT("lock"), L.LockSource);
			Row->SetObjectField(TEXT("same_anchor_target_to_lock"), Competition);
		}
		if (!Row->Values.IsEmpty())
		{
			for (const auto& Entry : Row->Values)
			{
				if (Entry.Value->Type != EJson::Object) continue;
				const auto Item = Entry.Value->AsObject();
				Compact(*Item);
				for (const auto& Child : Item->Values)
					if (Child.Value->Type == EJson::Object) Compact(*Child.Value->AsObject());
			}
			Report.SetObjectField(Labels[I], Row);
		}
	}
	if (!Paths.IsEmpty())
	{
		FJsonRows Sources;
		for (const auto& Path : Paths) Sources.Add(MakeShared<FJsonValueString>(Path));
		Report.SetArrayField(TEXT("sources"), MoveTemp(Sources));
	}
}

void Capture(Preview::FNativeClip& Clip, const Models::FFollowProfile& Follow, const FConstraintProgram& Program,
             FFrameRate Display, TConstArrayView<FActionView> Actions, TConstArrayView<Input::FRetainedComponent> Retained,
             TConstArrayView<Solve::Hard::FContact> Contacts, const Input::FInputSnapshot* Frozen)
{
	auto Data = MakeShared<FSnapshot>();
	Data->Display = Display;
	Data->Summary->SetStringField(TEXT("binding"), Clip.Alias);
	if (Clip.MotionReadback && Frozen)
	{
		Data->Inputs=MakeShared<FGoalInputs>();
		Data->Inputs->Capture(Clip,Program,Actions,*Frozen);
	}
	AnalyzeActions(Actions, {}, *Data);
	DescribeRoles(Program, Follow, Clip.Window, Actions, Retained, Contacts, {}, &Clip, *Data);
	Clip.MotionAnalysis = Data;
}

void AppendPreview(Preview::FNativeClip& Clip, FJsonRows& Rows)
{
	auto& Data = Clip.MotionAnalysis;
	if (!Data || Data->Sent) return;
	Data->Sent = true;
	auto Row = MakeShared<FJsonObject>();
	Data->Write(*Row);
	Row->SetStringField(TEXT("coverage"), TEXT("Prepared actions and measured hard witnesses. See bone_animation for frame playback."));
	Rows.Add(MakeShared<FJsonValueObject>(Row));
}

struct FPublication::FState
{
	FSnapshot Data;
	const Preview::FNativeClip* Clip=nullptr;
	bool Held=false;
	FGoalLoss Loss[8];
	TMap<const FSeries*,FValues> Contacts;
	TArray<const FSeries*> Locks;
};

FPublication::FPublication(const Preview::FNativeClip& Clip,bool Held)
{
	if (!Clip.MotionAnalysis) return;
	State = MakeShared<FState>();
	State->Clip=&Clip;
	State->Held=Held;
	State->Data = *Clip.MotionAnalysis;
	if (Clip.MotionReadback)
		for (const auto& S : Clip.MotionReadback->Series)
			if (S.Contact && (!S.SoftContact || S.SoftContact->Axes) && !S.Points.IsEmpty() && S.Points[0].PlanKnown)
				State->Locks.Add(&S);
}

void FPublication::ObserveContact(const FSeries& S,const FValues& Native)
{
	if (State && State->Data.Inputs) State->Contacts.Add(&S,Native);
}

void FPublication::Observe(const FSeries& S, const FValues& Plan, const FValues& Candidate, const FValues& Native)
{
	if (!State) return;
	auto& L = State->Data.Channels[Metric(S.Channel, S.Goal)];
	const bool Bounds = Input::Relation::Band(S.Goal);
	if (!S.Contact)
	{
		if (State->Data.Inputs)
			State->Loss[Metric(S.Channel,S.Goal)].Observe(S,Plan,Candidate,Native,*State->Data.Inputs);
		if (!Bounds) L.Target.Observe(S, Plan, {}, false);
		L.Candidate.Observe(S, Candidate, {}, false);
		L.Native.Observe(S, Native, {}, false);
		const FValues* Values[] = {&Plan, &Candidate, &Native};
		for (int I = 0; I < 3; ++I)
			if (auto Speed = MatchedSpeed(S, *Values[I], L.Authored.Speed))
				L.AtAuthorPeak[I] = *Speed;
		// A contact lock fixes its accepted offset in its own reference for the entire window.
		// Only matching frames and shared axes support a numerical comparison with a target.
		if (S.Goal.Mode == Input::EGoalMode::Exact && !Input::Relation::Missing(S.Goal))
			for (const auto* Lock : State->Locks)
			{
				const auto Axes = uint8(S.Axes & Lock->Axes);
				if (!Axes || S.Bone != Lock->Bone || S.Channel != Lock->Channel || !S.Anchor.Equals(Lock->Anchor, 0.) ||
				    S.Ref.Kind != Lock->Ref.Kind || S.Ref.Binding != Lock->Ref.Binding || S.Ref.Bone != Lock->Ref.Bone ||
				    !S.Ref.Anchor.Equals(Lock->Ref.Anchor, 0.)) continue;
				const auto Begin = Lock->Points[0].Time, End = Lock->Points.Last().Time;
				if (Begin >= S.Points.Last().Time || End <= S.Points[0].Time) continue;
				for (int I = 0; I < S.Points.Num(); ++I)
				{
					const auto T = S.Points[I].Time;
					FVector Delta;
					if (T >= Begin && T <= End && Plan[I] &&
					    Difference(S.Channel, Axes, *Plan[I], Lock->Points[0].Plan, Delta) &&
					    L.TargetToLock.Record(Delta.Size(), T, T, S))
						L.LockSource = Lock->Source;
				}
			}
	}
	for (int I = 0; I < S.Points.Num(); ++I)
	{
		Compare(L.CandidateToNative, S, I, Candidate, Native, L.NativeSamples, false);
		if (Bounds)
		{
			CompareRange(L.TargetToCandidate, S, I, Candidate, L.CandidateSamples);
			CompareRange(L.TargetToNative, S, I, Native, L.GridPoints);
		}
		else
		{
			Compare(L.TargetToCandidate, S, I, Plan, Candidate, L.CandidateSamples, false);
			Compare(L.TargetToNative, S, I, Plan, Native, L.GridPoints, false);
		}
	}
}

void FPublication::Publish(FJsonObject& Motion) const
{
	if (!State) return;
	auto Row = MakeShared<FJsonObject>();
	if (const auto& Inputs=State->Data.Inputs)
	{
		for (int I=0; I<int(UE_ARRAY_COUNT(State->Loss)); ++I)
			State->Data.Channels[I].MatchedLoss=State->Loss[I].Describe(
			    *State->Clip,*Inputs,State->Contacts,State->Data.Display.AsDecimal(),State->Held);
	}
	State->Data.Write(*Row);
	if (State->Data.Inputs)
	{
		Row->SetStringField(TEXT("matched_loss_basis"),TEXT("Selected action samples in the declared reference. Sequence is frozen input. Retentions compare distinct feasible playback pages at identical solver sites and targets. Context is simultaneous evidence only. Omitted metrics are unmeasured or inapplicable."));
		Row->SetStringField(TEXT("base"),State->Data.Inputs->ReferenceBase ? TEXT("reference") : TEXT("sequence"));
		Row->SetStringField(TEXT("candidate_interpolation"),State->Held ? TEXT("held") : TEXT("blended"));
	}
	Row->SetStringField(TEXT("coverage"), TEXT("Action peaks cover prepared actions. Grid chords and deviations cover observed ranges. Deviations include locks."));
	const FJsonRows* Soft = nullptr;
	if (Motion.TryGetArrayField(TEXT("soft_contact_readback"), Soft))
		Row->SetNumberField(TEXT("soft_contact_readback_windows"), Soft->Num());
	const FJsonRows* Residuals = nullptr;
	if (Motion.TryGetArrayField(TEXT("ordinary_avoidance_residuals"), Residuals))
	{
		FJsonRows Peaks;
		for (const auto* Name : {TEXT("max_triangle_segment_cm"), TEXT("max_negative_gap_cm"),
		                         TEXT("max_coplanar_area_cm2"), TEXT("containment")})
		{
			double Max = -1.;
			TSharedPtr<FJsonValue> Worst;
			for (const auto& V : *Residuals)
			{
				double Magnitude = 0.;
				const auto Hit = V->AsObject();
				if (Hit->HasField(Name) && (Hit->TryGetNumberField(Name, Magnitude) || Hit->TryGetNumberField(TEXT("observations"), Magnitude)) &&
				    Magnitude > Max)
				{
					Max = Magnitude;
					Worst = V;
				}
			}
			if (Worst) Peaks.Add(Worst);
		}
		if (!Peaks.IsEmpty()) Row->SetArrayField(TEXT("worst_ordinary_avoidance_by_metric"), MoveTemp(Peaks));
	}
	Motion.SetObjectField(TEXT("motion_analysis"), Row);
}
} // namespace UE::UAI::BoneAuthoring::Diagnostics
