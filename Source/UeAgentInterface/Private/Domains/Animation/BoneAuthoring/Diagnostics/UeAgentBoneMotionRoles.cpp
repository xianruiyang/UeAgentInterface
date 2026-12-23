#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneMotionSummary.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneGoalLoss.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneContactReadback.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneGoalRelation.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneFollowProfile.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentHardDomain.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Diagnostics
{
namespace
{
using FJ = TSharedRef<FJsonObject>;

FJ SpanRow(FTimeWindow W, double Fps)
{
	auto Row = MakeShared<FJsonObject>();
	Row->SetNumberField(TEXT("begin"), W.Begin.AsDouble() * Fps);
	Row->SetNumberField(TEXT("end"), W.End.AsDouble() * Fps);
	return Row;
}

} // namespace

const TCHAR* ContactMode(Solve::Hard::EContactMode Mode)
{
	using Solve::Hard::EContactMode;
	switch (Mode)
	{
	case EContactMode::Fixed: return TEXT("fixed");
	case EContactMode::Touch: return TEXT("touch");
	case EContactMode::Slide: return TEXT("slide");
	case EContactMode::Roll: return TEXT("roll");
	case EContactMode::Avoid: return TEXT("avoid");
	case EContactMode::Release: return TEXT("release");
	default: return TEXT("unknown");
	}
}

namespace
{
void DescribeLimits(const FConstraintProgram& P, const Preview::FNativeClip& Clip, double Fps, FJsonObject& Report)
{
	struct FHit
	{
		int32 Rule = INDEX_NONE, Sides = 0;
		FRational First, Last;
	};
	TMap<int32, FHit> Hits;
	int32 Measured = 0;
	for (const auto& Window : Clip.Windows)
		for (const auto& W : Window.Witnesses)
		{
			if (Clip.MotionReadback && !Clip.MotionReadback->Selected.ContainsByPredicate(
			    [&](const auto& Part) { return Part.Begin <= W.At && W.At <= Part.End; })) continue;
			if (!W.Actual.LimitsObserved) continue;
			++Measured;
			for (int32 Id : W.Actual.NearLimits)
			{
				if (!P.Rules.IsValidIndex(Id)) continue;
				auto& Hit = Hits.FindOrAdd(Id);
				Hit.Rule = Id;
				if (Hit.Sides == 0 || W.At < Hit.First) Hit.First = W.At;
				if (Hit.Sides == 0 || W.At > Hit.Last) Hit.Last = W.At;
				++Hit.Sides;
			}
		}
	Report.SetNumberField(TEXT("limit_witness_sides"), Measured);
	if (Hits.IsEmpty()) return;
	TArray<FHit> Ordered;
	Hits.GenerateValueArray(Ordered);
	Ordered.Sort([](const FHit& A, const FHit& B) {
		return A.Sides != B.Sides ? A.Sides > B.Sides : A.Rule < B.Rule;
	});
	FJsonRows Rows;
	for (const auto& Hit : Ordered)
	{
		const auto& Rule = P.Rules[Hit.Rule];
		auto Row = MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("rule"), FString::Join(Rule.Source, TEXT(".")));
		Row->SetNumberField(TEXT("first_frame"), Hit.First.AsDouble() * Fps);
		Row->SetNumberField(TEXT("last_frame"), Hit.Last.AsDouble() * Fps);
		Row->SetNumberField(TEXT("sides"), Hit.Sides);
		if (P.Expressions.IsValidIndex(Rule.Measured) && P.Expressions[Rule.Measured].Op == ERuleOp::Scalar)
		{
			const auto& Field = P.Expressions[Rule.Measured].Scalar;
			if (P.Skeleton.Bones.IsValidIndex(Field.Bone))
				Row->SetStringField(TEXT("bone"), P.Skeleton.Bones[Field.Bone].Frame.Name.ToString());
			Row->SetStringField(TEXT("component"), ComponentName(Field.Component).ToString());
		}
		Rows.Add(MakeShared<FJsonValueObject>(Row));
		if (Rows.Num() == 6) break;
	}
	Report.SetNumberField(TEXT("rules_within_hard_tolerance"), Hits.Num());
	Report.SetArrayField(TEXT("most_observed_limits"), MoveTemp(Rows));
}
} // namespace

void DescribeRoles(const FConstraintProgram& P, const Models::FFollowProfile& Follow, FTimeWindow Whole,
                   TConstArrayView<FActionView> Actions, TConstArrayView<Input::FRetainedComponent> Retained,
                   TConstArrayView<Solve::Hard::FContact> Contacts, const FFocus& Focus,
                   const Preview::FNativeClip* Clip, FSnapshot& Snapshot)
{
	const double Fps = Snapshot.Display.AsDecimal();
	auto Roles = MakeShared<FJsonObject>();
	auto Include = [&](FName Bone) { return !Focus.Local || Focus.Bone == Bone; };
	TMap<FName, int32> Active;
	FJsonRows ActiveRows, Overlaps, ContactRows;
	int32 Pairs = 0, ContactCount = 0;
	auto Overlap = [&](const Models::FUse& U, FTimeWindow Other, const TCHAR* Type, const FString& Name) {
		FTimeWindow Common{FMath::Max(U.Range.Begin, Other.Begin), FMath::Min(U.Range.End, Other.End)};
		if (!(Common.Begin < Common.End) || !Focus.Includes(Common)) return;
		++Pairs;
		if (!Focus.Local && Overlaps.Num() >= 3) return;
		auto Row = SpanRow(Common, Fps);
		Row->SetStringField(TEXT("bone"), U.Bone.ToString());
		Row->SetStringField(TEXT("action"), FString::Join(U.Source, TEXT(".")));
		Row->SetStringField(Type, Name);
		Overlaps.Add(MakeShared<FJsonValueObject>(Row));
	};
	for (const auto& A : Actions)
	{
		const auto& U = A.Operation->Use;
		if (!Include(U.Bone) || !Focus.Includes(U.Range)) continue;
		++Active.FindOrAdd(U.Bone);
		if (Focus.Local)
		{
			auto Row = SpanRow(U.Range, Fps);
			Row->SetStringField(TEXT("source"), FString::Join(U.Source, TEXT(".")));
			Row->SetNumberField(TEXT("axes"), Input::Relation::Axes(A.Goal.Mode, A.Operation->Axes));
			if (A.Goal.Mode != Input::EGoalMode::Exact)
				Row->SetStringField(TEXT("mode"), Input::Relation::Name(A.Goal.Mode));
			if (const auto* Missing = Input::Relation::Missing(A.Goal))
				Row->SetStringField(TEXT("unobserved"), Missing);
			if (A.Goal.bHasMin) Row->SetNumberField(TEXT("min"), A.Goal.Min);
			if (A.Goal.bHasMax) Row->SetNumberField(TEXT("max"), A.Goal.Max);
			ActiveRows.Add(MakeShared<FJsonValueObject>(Row));
		}
		for (const auto& K : Retained)
			if (K.Bone == U.Bone && (Focus.Component.IsNone() || Focus.Component == K.Component))
				Overlap(U, K.Window, TEXT("keep_native"), K.Component.ToString());
		for (const auto& C : Contacts)
			if (C.Bone == U.Bone && C.ExplicitLock &&
			    ((U.Channel == TEXT("position") && (C.Axes & A.Operation->Axes)) ||
			     (U.Channel == TEXT("orientation") && C.Orientation)))
				Overlap(U, C.Window, TEXT("contact_lock"), FString::Join(C.Source, TEXT(".")));
	}
	for (const auto& C : Contacts)
	{
		if (!Include(C.Bone) || !Focus.Includes(C.Window)) continue;
		if (++ContactCount > 4 && !Focus.Local) continue;
		auto Row = SpanRow(C.Window, Fps);
		Row->SetStringField(TEXT("bone"), C.Bone.ToString());
		Row->SetStringField(TEXT("contact"), C.Source.IsEmpty() ? FString() : C.Source.Last());
		Row->SetStringField(TEXT("mode"), ContactMode(C.Mode));
		if (C.Axes) Row->SetNumberField(TEXT("position_lock"), C.Axes);
		if (C.Orientation) Row->SetBoolField(TEXT("orientation_lock"), true);
		ContactRows.Add(MakeShared<FJsonValueObject>(Row));
	}
	Roles->SetNumberField(TEXT("active_bones"), Active.Num());
	if (!Focus.Local && !Active.IsEmpty())
	{
		FJsonRows Names;
		TArray<FName> Bones;
		Active.GenerateKeyArray(Bones);
		Bones.Sort([&](FName A, FName B) {
			const int32 X = Active.FindChecked(A), Y = Active.FindChecked(B);
			return X != Y ? X > Y : A.LexicalLess(B);
		});
		for (int I = 0; I < FMath::Min(8, Bones.Num()); ++I)
			Names.Add(MakeShared<FJsonValueString>(Bones[I].ToString()));
		Roles->SetArrayField(TEXT("most_authored_bones"), MoveTemp(Names));
	}
	if (!ActiveRows.IsEmpty()) Roles->SetArrayField(TEXT("active_actions"), MoveTemp(ActiveRows));
	if (ContactCount)
	{
		Roles->SetNumberField(TEXT("contact_count"), ContactCount);
		Roles->SetArrayField(TEXT("contacts"), MoveTemp(ContactRows));
	}
	if (Pairs)
	{
		Roles->SetNumberField(TEXT("coincident_pairs"), Pairs);
		Roles->SetArrayField(TEXT("same_bone_overlap_examples"), MoveTemp(Overlaps));
		Roles->SetStringField(TEXT("interpretation"), TEXT("Coincidence only. Parent motion, frames and remaining axes can satisfy both."));
	}

	// The tracking target is a reference-space objective. The component profile is local to its own
	// joint and may coexist with that objective. Never assign all ancestor motion to a target.
	TMap<FRuleScalar, TArray<const Models::FFollowSpan*>> ByField;
	for (const auto& Span : Follow.Spans) ByField.FindOrAdd(Span.Field).Add(&Span);
	TSet<FRuleScalar> Derived;
	for (const auto& D : P.Derived) Derived.Add(D.Target);
	int32 Independent = 0, Explicit = 0, Implicit = 0, Kept = 0, Drives = 0;
	double Smallest = 0., Largest = 0., Total = 0., Weighted = 0.;
	TMap<double, double> SecondsByStiffness;
	FJsonRows Components;
	for (int32 B = 0; B < P.Skeleton.Bones.Num(); ++B)
	{
		const auto& Native = P.Skeleton.Bones[B];
		const auto Bone = Native.Frame.Name;
		if (Native.MeshIndex == INDEX_NONE || !Include(Bone)) continue;
		for (int32 I = 0; I < int32(EJointComponent::Count); ++I)
		{
			const FRuleScalar Field{B, EJointComponent(I)};
			if (!Native.Frame.IsOpen(Field.Component) || Derived.Contains(Field)) continue;
			const auto Component = ComponentName(Field.Component);
			if (!Focus.Component.IsNone() && Focus.Component != Component) continue;
			++Independent;
			const auto* Spans = ByField.Find(Field);
			const double* Base = Follow.Stiffness.Find(Field);
			TArray<FRational, TInlineAllocator<8>> Edges{Whole.Begin, Whole.End};
			auto Split = [&](const FTimeWindow& W) {
				Edges.AddUnique(W.Begin);
				Edges.AddUnique(W.End);
			};
			if (Spans)
				for (const auto* Span : *Spans)
				{
					Split(Span->Window);
					for (const auto& S : Span->Segments) Split(S.Key);
				}
			for (const auto& K : Retained)
				if (K.Bone == Bone && K.Component == Component) Split(K.Window);
			Edges.Sort();
			for (int32 J = 1; J < Edges.Num(); ++J)
			{
				const FTimeWindow W{Edges[J - 1], Edges[J]};
				if (!Focus.Includes(W) || !Whole.Contains(W.Begin)) continue;
				const bool Preserve = Retained.ContainsByPredicate([&](const auto& K) {
					return K.Bone == Bone && K.Component == Component && K.Window.Contains(W.Begin);
				});
				const Models::FFollowSpan* ActiveSpan = nullptr;
				if (Spans)
					for (const auto* Span : *Spans)
						if (Span->Window.Contains(W.Begin)) ActiveSpan = Span;
				double K = Base ? *Base : Follow.DefaultStiffness;
				if (ActiveSpan)
				{
					if (ActiveSpan->Stiffness) K = *ActiveSpan->Stiffness;
					for (const auto& Segment : ActiveSpan->Segments)
						if (Segment.Key.Contains(W.Begin))
						{
							K = Segment.Value;
							break;
						}
				}
				const bool Authored = ActiveSpan && ActiveSpan->Authored;
				const bool Drive = ActiveSpan && ActiveSpan->Drives(W.Begin);
				if (Snapshot.Inputs)
					if (auto* Settings=Snapshot.Inputs->Settings.Find(Bone))
						Settings->Add({W,Component,K,Preserve,Authored});
				if (Preserve) ++Kept;
				else
				{
					if (Authored) ++Explicit;
					else ++Implicit;
					if (Drive) ++Drives;
					const double Dt = W.End.AsDouble() - W.Begin.AsDouble();
					Smallest = Total > 0. ? FMath::Min(Smallest, K) : K;
					Largest = Total > 0. ? FMath::Max(Largest, K) : K;
					Total += Dt;
					Weighted += Dt * K;
					SecondsByStiffness.FindOrAdd(K) += Dt;
				}
				if (!Focus.Local) continue;
				auto Row = SpanRow(W, Fps);
				Row->SetStringField(TEXT("component"), Component.ToString());
				Row->SetStringField(TEXT("role"), Preserve ? TEXT("keep_native") :
				                    Authored ? TEXT("authored_follow") : TEXT("default_follow"));
				if (!Preserve) Row->SetNumberField(TEXT("stiffness"), K);
				if (Drive) Row->SetBoolField(TEXT("drive_authored"), true);
				if (Authored) Row->SetStringField(TEXT("span"), ActiveSpan->Operation.Use.Source.Last());
				if (ActiveSpan && ActiveSpan->External) Row->SetBoolField(TEXT("external_model"), true);
				Components.Add(MakeShared<FJsonValueObject>(Row));
			}
		}
	}
	if (Focus.Local)
	{
		Roles->SetStringField(TEXT("bone"), Focus.Bone.ToString());
		Roles->SetArrayField(TEXT("component_spans"), MoveTemp(Components));
	}
	Roles->SetNumberField(TEXT("independent_components"), Independent);
	Roles->SetNumberField(TEXT("default_follow_spans"), Implicit);
	Roles->SetNumberField(TEXT("authored_follow_spans"), Explicit);
	Roles->SetNumberField(TEXT("drive_spans"), Drives);
	Roles->SetNumberField(TEXT("keep_native_spans"), Kept);
	if (Total > 0.)
	{
		auto Strength = MakeShared<FJsonObject>();
		Strength->SetNumberField(TEXT("min"), Smallest);
		Strength->SetNumberField(TEXT("max"), Largest);
		Strength->SetNumberField(TEXT("component_time_mean"), Weighted / Total);
		if (SecondsByStiffness.Num() > 1)
		{
			TArray<double> Values;
			SecondsByStiffness.GenerateKeyArray(Values);
			Values.Sort([&](double A, double B) {
				const double X = SecondsByStiffness.FindChecked(A), Y = SecondsByStiffness.FindChecked(B);
				return X != Y ? X > Y : A < B;
			});
			FJsonRows ValuesByTime;
			for (int I = 0; I < FMath::Min(4, Values.Num()); ++I)
			{
				auto Item = MakeShared<FJsonObject>();
				Item->SetNumberField(TEXT("value"), Values[I]);
				Item->SetNumberField(TEXT("fraction"), SecondsByStiffness.FindChecked(Values[I]) / Total);
				ValuesByTime.Add(MakeShared<FJsonValueObject>(Item));
			}
			Strength->SetArrayField(TEXT("most_common_by_component_time"), MoveTemp(ValuesByTime));
		}
		Roles->SetObjectField(TEXT("configured_stiffness"), Strength);
	}
	if (Clip) DescribeLimits(P, *Clip, Fps, *Roles);
	Snapshot.Summary->SetObjectField(TEXT("roles"), Roles);
}
} // namespace UE::UAI::BoneAuthoring::Diagnostics
