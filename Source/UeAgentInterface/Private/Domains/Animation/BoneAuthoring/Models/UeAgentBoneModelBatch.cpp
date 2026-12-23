#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneModelData.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "IUeAgentSequenceMotionModel.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneMotionEnvelope.h"
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentActiveMotion.h"

namespace UE::UAI::BoneAuthoring::Models
{
using namespace Data;
namespace
{
FObject Rate(const FFrameRate &R)
{
	auto O = New();
	O->SetNumberField(TEXT("numerator"), R.Numerator);
	O->SetNumberField(TEXT("denominator"), R.Denominator);
	return O;
}
EJointComponent Component(FName Name)
{
	for (int32 I = 0; I < int32(EJointComponent::Count); ++I)
		if (ComponentName(EJointComponent(I)) == Name)
			return EJointComponent(I);
	return EJointComponent::Count;
}
bool NativeStart(const Input::FInputSnapshot &Snapshot, const FBindingScope &Scope, const FOperation &Op,
                 EJointComponent C, FVector4d &Value)
{
	const auto *T = Snapshot.Times.Find(Op.Use.Range.Begin);
	const auto *P = T ? T->Poses.Find(Scope.Alias) : nullptr;
	const auto *I = Scope.Tree->IndexByName.Find(Op.Use.Bone);
	if (!I || !P || !P->NativeLocal.IsValidIndex(*I))
		return false;
	FJointCoordinates Q;
	FPoseResidual Residual;
	FString Why;
	if (!ReadLocalPose(Scope.Tree->Bones[*I].Frame, P->NativeLocal[*I], Q, Residual, Why))
		return false;
	if (C == EJointComponent::Orientation)
		Value = FVector4d(Q.Orientation.X, Q.Orientation.Y, Q.Orientation.Z, Q.Orientation.W);
	else
		Value.X = RuleCompiler::ReadScalar(Q, C);
	return true;
}
bool FollowBoundary(const Input::FInputSnapshot &Snapshot, const FBindingScope &S, FOperation &Op, EJointComponent C)
{
	const int32 N = Dimensions(Op.Use);
	FVector4d Start(0, 0, 0, 0);
	const auto Explicit = Op.Boundary ? Op.Boundary->TryGetField(TEXT("start_value")) : nullptr;
	if (Explicit ? !ReadValue(Explicit, N, Start) : !NativeStart(Snapshot, S, Op, C, Start))
		return false;
	FVector4d End = Start;
	const auto Derivative = Op.Boundary ? Op.Boundary->TryGetField(TEXT("start_velocity")) : nullptr;
	if (Derivative)
	{
		FVector4d V(0, 0, 0, 0);
		if (!ReadValue(Derivative, N == 4 ? 3 : N, V))
			return false;
		const double Dt = Op.Use.Range.End.AsDouble() - Op.Use.Range.Begin.AsDouble();
		if (N == 4)
		{
			const auto Q = (FQuat::MakeFromRotationVector(FVector(V.X, V.Y, V.Z) * (UE_PI * Dt / 180.)) *
			                FQuat(Start.X, Start.Y, Start.Z, Start.W))
			                   .GetNormalized();
			End = FVector4d(Q.X, Q.Y, Q.Z, Q.W);
		}
		else
			End.X = Scale(Op.Use) ? Start.X * FMath::Exp(Dt * V.X) : Start.X + Dt * V.X;
	}
	Op.Keys = {{TEXT("start"), Start, Op.Use.Range.Begin}, {TEXT("end"), End, Op.Use.Range.End}};
	return true;
}
} // namespace
FBatch::FBatch(const Input::FInputSnapshot &In, const FString &SequencePath, FString Definition, FString Skeleton,
               const FJsonObject &Overrides)
    : Snapshot(In)
{
	FrozenTheory = *Registry.Find(TEXT("theory"), TEXT("path"), DomainAdapters::Sequence::Animation::EMotionInput::Bone);
	Clock = New();
	Clock->SetStringField(TEXT("sequence"), SequencePath);
	Clock->SetObjectField(TEXT("tick_rate"), Rate(In.Clock.Tick));
	Clock->SetObjectField(TEXT("display_rate"), Rate(In.Clock.Display));
	if (const auto *B = In.Bindings.Find(In.Owner))
		Scope = {In.Owner, MoveTemp(Definition), MoveTemp(Skeleton), B->Mesh, B->Id, &B->Skeleton, &Overrides};
}
bool FBatch::Run(const FOperation &Original, const FObject &LocalModels, const FObject &BindingModels, FCandidate &Out,
                 AssetEdit::FIssue &Issue)
{
	const auto &U = Original.Use;
	auto Fail = [&](const FString &Which, const FString &Why) {
		Issue = {TEXT("animation_model_input_invalid"), U.Role + TEXT(" / ") + Which + TEXT(": ") + Why, U.Source};
		Issue.File = TEXT("animation.hjson");
		return false;
	};
	const bool Follow = U.Role == TEXT("follow"), Timing = U.Role == TEXT("timing");
	if (!Follow && !Timing && U.Role != TEXT("path"))
		return Fail(TEXT("role"), TEXT("Unknown bone motion role."));
	const auto *B = Scope.Tree ? Scope.Tree->IndexByName.Find(U.Bone) : nullptr;
	if (!B || Scope.Tree->Bones[*B].MeshIndex == INDEX_NONE || !Scope.Binding.IsValid())
		return Fail(TEXT("bone"), TEXT("Bone is outside the frozen native binding."));
	if (Snapshot.Times.IsEmpty() || U.Range.Begin < Snapshot.Window.Begin || U.Range.End > Snapshot.Window.End ||
	    !(U.Range.Begin < U.Range.End))
		return Fail(TEXT("range"), TEXT("Interval is outside the captured binding window or has no sampled input."));
	const auto C = Component(U.Channel);
	if (Follow && (C == EJointComponent::Count || !Scope.Independent(U.Bone, C)))
		return Fail(TEXT("component"), TEXT("Follow needs an independent native bone component."));
	if (!Follow && U.Channel != TEXT("position") && U.Channel != TEXT("orientation") && U.Channel != TEXT("scale"))
		return Fail(TEXT("channel"), TEXT("Path and timing require a target position, orientation or scale."));
	if (!Original.Axes || (Original.Axes & ~7) || (Rotation(U) && Original.Axes != 7))
		return Fail(TEXT("axes"), TEXT("Choose actual target axes or the complete orientation."));
	const auto Choice = DomainAdapters::Sequence::Animation::SelectMotionModel(LocalModels, BindingModels, U.Role);
	if(!IsInGameThread() && Choice.Value && Choice.Value->Type==EJson::Object)
	{
		FString Id;
		if(Choice.Value->AsObject()->TryGetStringField(TEXT("id"),Id) && Id!=TEXT("theory"))
			return Input::FNativePhase::Native([&]{return Run(Original,LocalModels,BindingModels,Out,Issue);});
	}
	auto SelectedUse = U;
	if (Choice.Origin == DomainAdapters::Sequence::Animation::EMotionModelOrigin::Binding && U.Source.Num() >= 2)
		SelectedUse.SelectionSource = {U.Source[0], U.Source[1], TEXT("model"), U.Role};
	if (SelectedUse.SelectionSource.IsEmpty())
	{
		SelectedUse.SelectionSource = U.Source;
		SelectedUse.SelectionSource.Append({TEXT("model"), U.Role});
	}
	if (Choice.Value && Choice.Value->Type != EJson::Object)
	{
		Issue = {TEXT("animation_model_unavailable"), TEXT("Expected a model selection."), SelectedUse.SelectionSource};
		Issue.File = TEXT("animation.hjson");
		return false;
	}
	FSelection Selection;
	if (!Resolve(Registry, Scope, SelectedUse, Choice.Value ? Choice.Value->AsObject() : nullptr, Selection, Issue,&FrozenTheory))
		return false;
	if (Original.Rigid && Selection.Provider->External)
		return Fail(TEXT("model"), TEXT("Transform actions use the native paired path and timing. External providers accept separate channels."));
	if (Timing &&
	    (!Original.Path || Original.Path->Points.Num() < 2 || Original.Path->Use.Role != TEXT("path") ||
	     Original.Path->Binding != Scope.Binding || Original.Path->Mesh != Scope.Mesh ||
	     Original.Path->Definition != Scope.Definition ||
	     Original.Path->Sequence != Clock->GetStringField(TEXT("sequence")) ||
	     Original.Path->Clock.Tick != Snapshot.Clock.Tick || Original.Path->Clock.Display != Snapshot.Clock.Display ||
	     Original.Path->Use.Bone != U.Bone || Original.Path->Use.Channel != U.Channel ||
	     Original.Path->Axes != Original.Axes || Original.Path->Use.Range.Begin != U.Range.Begin ||
	     Original.Path->Use.Range.End != U.Range.End || Original.Path->Use.Source != U.Source))
		return Fail(TEXT("path"), TEXT("Timing needs the validated path of this exact target action and window."));
	TOptional<FOperation> WithBoundary;
	const FOperation *Work = &Original;
	if (Follow && Original.Keys.IsEmpty())
	{
		WithBoundary.Emplace(Original);
		if (!FollowBoundary(Snapshot, Scope, *WithBoundary, C))
			return Fail(TEXT("boundary"), TEXT("No usable start pose or velocity for this independent variable."));
		Work = &*WithBoundary;
	}
	const auto &Op = *Work;
	if (Op.Keys.Num() < 2)
		return Fail(TEXT("keys"), TEXT("The two original endpoints are required."));
	auto ValueUse = U;
	if (Timing)
		ValueUse.Role = TEXT("path");
	const int32 N = Dimensions(ValueUse);
	TSet<FString> Ids;
	TOptional<FRational> Prev;
	const bool FirstLocked = Op.Keys[0].LockedTime.IsSet(), LastLocked = Op.Keys.Last().LockedTime.IsSet();
	if (!FirstLocked || !LastLocked || *Op.Keys[0].LockedTime != U.Range.Begin ||
	    *Op.Keys.Last().LockedTime != U.Range.End)
		return Fail(TEXT("keys.at"), TEXT("The endpoint times must match the selected action."));
	for (const auto &K : Op.Keys)
	{
		if (K.Id.IsEmpty() || Ids.Contains(K.Id) || !ValidValue(ValueUse, K.Value, N))
			return Fail(TEXT("keys"), TEXT("Original keys must be unique and finite with native units."));
		Ids.Add(K.Id);
		if (!K.LockedTime)
			continue;
		if (K.LockedTime->Denominator <= 0 || (Prev && *K.LockedTime <= *Prev) || *K.LockedTime < U.Range.Begin ||
		    *K.LockedTime > U.Range.End)
			return Fail(TEXT("keys.at"), TEXT("The locked times must increase within the selected action."));
		Prev = K.LockedTime;
	}
	if (Timing)
	{
		auto Matches = [&](const TCHAR *Name, const TSharedPtr<const FJsonValue> &Expected) {
			const auto V = Op.Intent ? Op.Intent->TryGetField(Name) : nullptr;
			return V && Expected ? FJsonValue::CompareEqual(*V, *Expected) : V.IsValid() == Expected.IsValid();
		};
		if (!Matches(TEXT("reference"), Op.Path->TargetReference) || !Matches(TEXT("frame"), Op.Path->AnchorFrame))
			return Fail(TEXT("path.reference"), TEXT("The reference or bone anchor changed since path compilation."));
		int32 Index = 0;
		for (const auto &P : Op.Path->Points)
		{
			if (P.Key.IsEmpty())
				continue;
			if (!Op.Keys.IsValidIndex(Index) || P.Key != Op.Keys[Index].Id ||
			    Difference(ValueUse, P.Value, Op.Keys[Index].Value, N, Op.Axes).Size() > 1e-5)
				return Fail(TEXT("path.keys"), TEXT("The original authored poses no longer match this path."));
			++Index;
		}
		if (Index != Op.Keys.Num())
			return Fail(TEXT("path.keys"), TEXT("The original key count differs."));
	}
	const auto Subject = Identity(Scope, U);
	Subject->SetNumberField(TEXT("axes"), Op.Axes);
	FObject Reply;
	FCandidate Native;
	if (!Selection.Provider->External)
	{
		if (!Theory(Op, Snapshot.Clock.Display, Subject, Clock, Native, Reply, Issue))
			return false;
	}
	else
	{
		if (!SkeletonData)
			SkeletonData = Coordinates(Scope);
		if (!FrozenData)
			FrozenData = Frames(Snapshot);
		auto Request = New(), Shell = New();
		// Identity and clock are small. Keep expected metadata independent of the external result.
		Shell->SetObjectField(TEXT("subject"), FJsonValue::Duplicate(Obj(Subject))->AsObject());
		Shell->SetObjectField(TEXT("clock"), FJsonValue::Duplicate(Obj(Clock))->AsObject());
		Shell->SetNumberField(TEXT("axes"), Op.Axes);
		Shell->SetStringField(TEXT("binding_alias"), Scope.Alias);
		Request->SetStringField(TEXT("input"), TEXT("bone"));
		Request->SetObjectField(TEXT("scope"), Shell);
		Request->SetObjectField(TEXT("skeleton"), SkeletonData);
		Request->SetObjectField(TEXT("frozen"), FrozenData);
		auto Intent = Op.Intent ? MakeShared<FJsonObject>(*Op.Intent) : New();
		TArray<FValue> Keys;
		for (const auto &K : Op.Keys)
		{
			auto Row = New();
			Row->SetStringField(TEXT("key"), K.Id);
			Row->SetField(TEXT("value"), Value(K.Value, N));
			if (K.LockedTime)
				Row->SetObjectField(TEXT("seconds"), Time(*K.LockedTime));
			Keys.Add(Obj(Row));
		}
		Intent->SetArrayField(TEXT("keys"), MoveTemp(Keys));
		if (Timing)
		{
			TArray<FValue> Path;
			for (const auto &P : Op.Path->Points)
			{
				auto Row = New();
				Row->SetNumberField(TEXT("arc"), P.Arc);
				Row->SetField(TEXT("value"), Value(P.Value, N));
				if (!P.Key.IsEmpty())
					Row->SetStringField(TEXT("key"), P.Key);
				if (P.Stop)
					Row->SetBoolField(TEXT("stop"), true);
				Path.Add(Obj(Row));
			}
			Intent->SetArrayField(TEXT("path"), MoveTemp(Path));
			if (Op.Path->Geometry)
				Intent->SetObjectField(TEXT("path_curve"), Op.Path->Geometry->Describe());
		}
		Request->SetObjectField(TEXT("intent"), Intent);
		auto Boundary = Op.Boundary ? MakeShared<FJsonObject>(*Op.Boundary) : New();
		if (Op.ActualEntry)
		{
			const auto &E = *Op.ActualEntry;
			auto Vector = [](FVector V) { return Value(FVector4d(V.X, V.Y, V.Z, 0), 3); };
			Boundary->SetField(TEXT("actual_relative_velocity"), Vector(Motion::RelativeRate(E, U, Op.Axes)));
			if (const auto A = Motion::RelativeAcceleration(E, U, Op.Axes))
				Boundary->SetField(TEXT("actual_relative_acceleration"), Vector(*A));
			Boundary->SetNumberField(TEXT("continuing_axes"), E.ContinuingAxes);
			Boundary->SetBoolField(TEXT("same_anchor_channel_reference"),
			                       E.PreviousActive && E.SameAnchorChannel && E.SameReference);
			if (E.PreviousActive && E.SameAnchorChannel && E.SameReference)
			{
				Boundary->SetBoolField(TEXT("previous_stop"), E.PreviousStop);
				if (E.PreviousExplicitVelocity)
					Boundary->SetField(TEXT("previous_explicit_velocity"), Vector(*E.PreviousExplicitVelocity));
			}
		}
		Request->SetObjectField(TEXT("boundary"), Boundary);
		Request->SetObjectField(TEXT("constraints"), Op.Constraints ? Op.Constraints : New());
		Request->SetObjectField(TEXT("params"), Selection.Params ? Selection.Params : New());
		Reply=Selection.Provider->External->Solve(*Request);
	}
	if (Accept(Scope, Op, Selection, Subject, Clock, Reply, Out, Issue, MoveTemp(Native)))
	{
		Out.Sequence = Clock->GetStringField(TEXT("sequence"));
		if (!Follow)
		{
			Out.PathIdentity = Timing ? Op.Path->PathIdentity : FGuid::NewGuid();
			if (Timing)
			{
				Out.TargetReference = Op.Path->TargetReference;
				Out.AnchorFrame = Op.Path->AnchorFrame;
			}
			else if (Op.Intent)
			{
				if (const auto R = Op.Intent->TryGetField(TEXT("reference")))
					Out.TargetReference = FJsonValue::Duplicate(R);
				if (const auto F = Op.Intent->TryGetField(TEXT("frame")))
					Out.AnchorFrame = FJsonValue::Duplicate(F);
			}
		}
		if(Timing && Out.Envelope)
		{
			++EnvelopeReports;EnvelopeIntervals+=Out.Envelope->Intervals;
			EnvelopePrepareMs+=Out.Envelope->PrepareMs;EnvelopeCheckMs+=Out.Envelope->CheckMs;
		}
		Out.Clock = Snapshot.Clock;
		Out.Definition = Scope.Definition;
		Out.Mesh = Scope.Mesh;
		return true;
	}
	Issue.Key = SelectedUse.SelectionSource;
	return false;
}
} // namespace UE::UAI::BoneAuthoring::Models
