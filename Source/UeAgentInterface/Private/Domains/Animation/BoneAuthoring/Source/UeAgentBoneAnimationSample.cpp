#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationInput.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneGoalRelation.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentContactSurfaceReadback.h"
#include "LevelSequence.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Misc/PackageName.h"
#include "MovieScene.h"

namespace UE::UAI::BoneAuthoring::Source
{
namespace
{
using namespace Input;
FObject NewObjectData()
{
	return MakeShared<FJsonObject>();
}
FValue Number(double V)
{
	return MakeShared<FJsonValueNumber>(V);
}
FValue Vector(const FVector& V)
{
	return MakeShared<FJsonValueArray>(TArray<FValue>{Number(V.X), Number(V.Y), Number(V.Z)});
}
FValue Quat(FQuat Q)
{
	Q.Normalize();
	return MakeShared<FJsonValueArray>(TArray<FValue>{Number(Q.X), Number(Q.Y), Number(Q.Z), Number(Q.W)});
}
FObject SRT(const FTransform& T)
{
	auto R = NewObjectData();
	R->SetField(TEXT("translation_cm"), Vector(T.GetTranslation()));
	R->SetField(TEXT("rotation_xyzw"), Quat(T.GetRotation()));
	R->SetField(TEXT("scale"), Vector(T.GetScale3D()));
	return R;
}
FObject Ratio(const FRational& T)
{
	auto O = NewObjectData();
	O->SetStringField(TEXT("numerator"), LexToString(T.Numerator));
	O->SetStringField(TEXT("denominator"), LexToString(T.Denominator));
	return O;
}
bool Decode(FSourceValidator& V, const FNode& Role, const FPath& Key, FInputSelection& S)
{
	auto* Owner = V.Bindings.Find(Key[1]);
	if (!Owner || !Owner->Mesh)
		return V.Fail(Role, TEXT("No unique skeletal component on this binding."));
	auto Item = Role.At(Key[2]).At(Key[3]);
	if (Key[2] == TEXT("bones") && Key.Num() == 5)
	{
		S.Bone = FName(*Key[3]);
		for (int32 I = 0; I < int32(EJointComponent::Count); ++I)
			if (ComponentName(EJointComponent(I)).ToString() == Key[4])
				S.Component = EJointComponent(I);
		return S.Component != EJointComponent::Count || V.Fail(Item, TEXT("Select a defined joint component."));
	}
	FNode Reference;
	if (Key[2] == TEXT("targets") && Key.Num() == 5 &&
	    (Key[4] == TEXT("position") || Key[4] == TEXT("orientation") || Key[4] == TEXT("transform") || Key[4] == TEXT("scale")))
	{
		S.Channel = Key[4];
		if (!Item.Value)
		{
			// The minimal new-target candidate uses its native bone name and default component space.
			S.Bone = FName(*Key[3]);
			return true;
		}
		if (!Item.At(Key[4]).Value)
			return V.Fail(Item.At(Key[4]), TEXT("This target does not author that channel."));
		if (!V.Bone(Item.At(TEXT("bone")), *Owner, S.Bone) || !V.Frame(Item.At(TEXT("frame")), S.Anchor))
			return false;
		if (S.Channel != TEXT("transform") && !ReadGoalSpec(V, Item.At(Key[4]), S.Goal)) return false;
		Reference = Item.At(TEXT("reference"));
	}
	else if (Key[2] == TEXT("contacts") && (Key.Num() == 4 || (Key.Num() == 5 && Key[4] == TEXT("from"))) && Item.Object())
	{
		S.bContact = true;
		const auto From = Item.At(TEXT("from"));
		if (!V.Bone(From.At(TEXT("bone")), *Owner, S.Bone) || !V.Frame(From.At(TEXT("frame")), S.Anchor))
			return false;
		Reference = Item.At(TEXT("target"));
	}
	else
		return V.Fail(Item, TEXT("Select a target channel, joint component or named bone contact."));
	if (!V.Reference(Reference, S.bContact))
		return false;
	if (!Reference.Value)
		return true;
	if (!V.Frame(Reference.At(TEXT("frame")), S.Reference.Anchor))
		return false;
	auto Space = Reference.At(TEXT("space"));
	if (Space.Text())
	{
		S.Reference.Kind = Space.Named({TEXT("sequence_world")}) ? EReferenceKind::SequenceWorld : EReferenceKind::Component;
		return true;
	}
	S.Reference.Binding = Reference.At(TEXT("binding")).Value->AsString();
	auto Bone = Reference.At(TEXT("bone"));
	if (!Bone.Value)
	{
		S.Reference.Kind = EReferenceKind::ExternalBinding;
		return true;
	}
	S.Reference.Bone = FName(*Bone.Value->AsString());
	auto* Other = V.Bindings.Find(S.Reference.Binding);
	S.Reference.Kind =
	    Other && Other->Component == Owner->Component ? EReferenceKind::SameTreeBone : EReferenceKind::ExternalBone;
	return true;
}
bool ReadKeep(FSourceValidator& V, const FNode& Row, FName Bone, FInputSnapshot& Snapshot)
{
	auto B = Row.At(TEXT("bones")).At(Bone.ToString());
	if (!B.Object())
		return true;
	for (const auto& Pair : B.Object()->Values)
	{
		auto Keep = B.At(UaiJson::Name(Pair.Key)).At(TEXT("keep_native"));
		if (!Keep.Value)
			continue;
		if (Keep.Value->Type != EJson::Array)
			return V.Fail(Keep, TEXT("Expected native retention ranges."));
		for (int32 I = 0; I < Keep.Value->AsArray().Num(); ++I)
		{
			FRetainedComponent K{Bone, FName(*Pair.Key)};
			if (!V.Range(Keep.At(I), &Snapshot.Window, K.Window))
				return false;
			Snapshot.Retained.Add(MoveTemp(K));
		}
	}
	return true;
}
bool NeedsCandidate(const FNode& Role)
{
	for (const auto* Name : {TEXT("targets"), TEXT("contacts"), TEXT("temporary_limits")})
	{
		auto Items = Role.At(Name).Object();
		if (Items && !Items->Values.IsEmpty())
			return true;
	}
	auto Bones = Role.At(TEXT("bones")).Object();
	if (Bones)
		for (const auto& Bone : Bones->Values)
		{
			if (Bone.Value->Type != EJson::Object)
				continue;
			for (const auto& C : Bone.Value->AsObject()->Values)
			{
				const FObject* Follow = nullptr;
				if (C.Value->Type == EJson::Object && C.Value->AsObject()->TryGetObjectField(TEXT("follow"), Follow) &&
				    !(*Follow)->Values.IsEmpty())
					return true;
			}
		}
	return false;
}
const TCHAR* ReferenceKind(EReferenceKind K)
{
	switch (K)
	{
	case EReferenceKind::Component:
		return TEXT("component");
	case EReferenceKind::SequenceWorld:
		return TEXT("sequence_world");
	case EReferenceKind::SameTreeBone:
		return TEXT("candidate_fk");
	case EReferenceKind::ExternalBone:
		return TEXT("external_bone");
	default:
		return TEXT("external_binding");
	}
}
bool Measure(FSourceValidator& V, const FNode& Item, const FInputSelection& S, const FInputSnapshot& Snap,
             const FFrozenTime& Instant, const FString& Alias, bool bReference, const FObject& Observation, FValue& Value)
{
	const auto& B = Snap.Bindings[Alias];
	const auto& Pose = Instant.Poses[Alias];
	const int32* Found = B.Skeleton.IndexByName.Find(S.Bone);
	if (!Found)
		return V.Fail(Item, TEXT("No native mesh bone with this name."));
	const int32 I = *Found;
	const auto& Frame = B.Skeleton.Bones[I].Frame;
	if (Frame.Name.ToString() != S.Bone.ToString())
		return V.Fail(Item, TEXT("Native bone spelling differs from the source."));
	FString Error;
	if (S.Component != EJointComponent::Count)
	{
		if (!Frame.IsOpen(S.Component))
			return V.Fail(Item, TEXT("The selected joint component is fixed or unavailable."));
		FJointCoordinates C;
		FPoseResidual Residual;
		if (!ReadLocalPose(Frame, bReference ? Frame.ReferenceLocal : Pose.NativeLocal[I], C, Residual, Error))
			return V.Fail(Item, Error);
		Value = S.Component == EJointComponent::Orientation ? Quat(C.Orientation)
		                                                    : Number(RuleCompiler::ReadScalar(C, S.Component));
		Observation->SetField(TEXT("residual_translation_cm"), Vector(Residual.TranslationCm));
		Observation->SetNumberField(TEXT("residual_rotation_deg"), Residual.RotationDegrees);
		return true;
	}
	TArray<FTransform> ReferenceFK;
	TConstArrayView<FTransform> FK = Pose.NativeComponent;
	if (bReference)
	{
		TArray<FTransform> Local;
		Local.Reserve(B.Skeleton.Bones.Num());
		for (const auto& Bone : B.Skeleton.Bones)
			Local.Add(Bone.Frame.ReferenceLocal);
		if (!B.Skeleton.BuildComponentPose(Local, ReferenceFK, Error))
			return V.Fail(Item, Error);
		FK = ReferenceFK;
	}
	const FTransform BoneWorld = FK[I] * Pose.ComponentWorld;
	const FTransform AnchorWorld = S.Anchor * BoneWorld;
	FTransform Ref;
	if (!Snap.ReferenceWorld(S.Reference, Instant, FK, Ref))
		return V.Fail(Item, TEXT("The selected reference was unavailable at this time."));
	Observation->SetStringField(TEXT("reference_kind"), ReferenceKind(S.Reference.Kind));
	if (!S.Reference.Binding.IsEmpty())
		Observation->SetStringField(TEXT("reference_binding"), S.Reference.Binding);
	if (!S.Reference.Bone.IsNone())
		Observation->SetStringField(TEXT("reference_bone"), S.Reference.Bone.ToString());
	Observation->SetObjectField(TEXT("reference_world"), SRT(Ref));
	if (S.bContact)
	{
		auto P = NewObjectData();
		P->SetObjectField(TEXT("from_world"), SRT(AnchorWorld));
		P->SetObjectField(TEXT("target_world"), SRT(Ref));
		Value = MakeShared<FJsonValueObject>(P);
		return true;
	}
	if (S.Channel == TEXT("position"))
	{
		FVector4d Actual;
		if (S.Goal.Mode!=Input::EGoalMode::Exact) Observation->SetStringField(TEXT("mode"),Input::Relation::Name(S.Goal.Mode));
		if (const auto* Why=Input::Relation::Observe(S.Goal,AnchorWorld,Ref,Actual))
		{
			Observation->SetStringField(TEXT("unavailable"),Why);
			Value=MakeShared<FJsonValueNull>();
		}
		else Value=Vector(FVector(Actual));
	}
	else if (S.Channel == TEXT("transform"))
	{
		auto PoseValue = NewObjectData();
		PoseValue->SetField(TEXT("translation_cm"), Vector(Ref.GetRotation().UnrotateVector(AnchorWorld.GetTranslation() - Ref.GetTranslation())));
		PoseValue->SetField(TEXT("rotation_xyzw"), Quat(Ref.GetRotation().Inverse() * AnchorWorld.GetRotation()));
		Value = MakeShared<FJsonValueObject>(PoseValue);
	}
	else if (S.Channel == TEXT("orientation"))
		Value = Quat(Ref.GetRotation().Inverse() * AnchorWorld.GetRotation());
	else
	{
		FVector Scale;
		for (int32 Axis = 0; Axis < 3; ++Axis)
		{
			const double D = Ref.GetScale3D()[Axis], N = AnchorWorld.GetScale3D()[Axis];
			if (!D || !FMath::IsFinite(N / D) || N / D <= 0)
				return V.Fail(Item,
				              FString::Printf(TEXT("Scale axis %c has no positive representable target/reference quotient."),
				                              TEXT("xyz")[Axis]));
			Scale[Axis] = N / D;
		}
		Value = Vector(Scale);
	}
	return true;
}
} // namespace
bool PrepareInput(FSourceValidator& V, const FNode& Row, const FPath& Key, FInputSelection& S, Input::FInputSnapshot& Snap,
                  TArray<Input::FBindingRequest>& Requests)
{
	using namespace Input;
	const FString& Alias = Key[1];
	if (!Snap.Owner.IsEmpty() && Snap.Owner != Alias)
		return V.Fail(Row, TEXT("Each authoring window belongs to one binding."));
	Snap.Owner = Alias;
	if (!Decode(V, Row, Key, S) || !V.Range(Row.At(TEXT("range")), nullptr, Snap.Window) || !ReadKeep(V, Row, S.Bone, Snap))
		return false;
	auto GetRequest = [&](const FString& Name) -> FBindingRequest& {
		if (auto* Existing = Requests.FindByPredicate([&](const auto& B) { return B.Alias == Name; }))
			return *Existing;
		auto& New = Requests.AddDefaulted_GetRef();
		New.Alias = Name;
		return New;
	};
	auto& R = GetRequest(Alias);
	R.Bones.AddUnique(S.Bone);
	auto Def = Row.At(TEXT("skeleton_definition"));
	if (!Def.Text())
		return V.Fail(Def, TEXT("Select the bound skeletal definition."));
	R.Definition = Def.Value->AsString();
	R.bReferenceBase = !Row.At(TEXT("base")).Value || Row.At(TEXT("base")).At(TEXT("source")).Named({TEXT("reference")});
	if (S.Reference.Kind == EReferenceKind::SameTreeBone)
		R.Bones.AddUnique(S.Reference.Bone);
	if (!S.Reference.Binding.IsEmpty() && S.Reference.Binding != Alias && S.Reference.Kind != EReferenceKind::SameTreeBone)
	{
		auto& Ext = GetRequest(S.Reference.Binding);
		if (!S.Reference.Bone.IsNone())
			Ext.Bones.AddUnique(S.Reference.Bone);
	}
	return true;
}
bool SampleAt(ULevelSequence& Sequence, FBindings& Bindings, const FJsonObject& Request, const FPath& Key,
              const FObject& Role, const FObject& Events, bool bDraft, const FObject& Rule, AssetEdit::FIssue& Issue)
{
	using namespace Input;
	const FString& Alias = Key[1];
	FSourceValidator V(Sequence, Issue, Bindings);
	V.Events = Events;
	const FNode Row{MakeShared<FJsonValueObject>(Role), {Key[0], Alias}}, Item{nullptr, Key};
	FInputSelection S;
	FInputSnapshot Snap;
	FRational Time;
	TArray<FBindingRequest> Requests;
	if (!V.Time({Request.TryGetField(TEXT("_sample_frame")), Key}, Time) || !PrepareInput(V, Row, Key, S, Snap, Requests))
		return false;
	FString Error;
	TOptional<FRational> Before, After;
	TArray<FRational> Times = {Time};
	if (S.Component != EJointComponent::Count)
	{
		const FName C = ComponentName(S.Component);
		if (Time == Snap.Window.Begin || Time == Snap.Window.End ||
		    Snap.Retains(S.Bone, C, Time, true) != Snap.Retains(S.Bone, C, Time, false))
		{
			V.Clock.AdjacentTicks(Time, Sequence.GetMovieScene()->GetPlaybackRange(), Before, After);
			if (Before)
				Times.Add(*Before);
			if (After)
				Times.Add(*After);
		}
	}
	TUniquePtr<Collision::FContactSurfaceReadback> Surface;
	FVisitObject Observe;
	if (S.bContact && Key.Num() == 5 && Key[4] == TEXT("from"))
	{
		Surface = MakeUnique<Collision::FContactSurfaceReadback>(Alias, S.Bone, S.Reference);
		Observe = [&](FRational At, const FString& Binding, UObject& Object, const FFrozenPose&) {
			if (At == Time) Surface->Observe(Binding, Object);
		};
	}
	if (!Snap.Capture(Sequence, Bindings, Requests, Times, false, Error, {}, Observe))
		return V.Fail(Item, Error, TEXT("native_bone_input_unavailable"));
	auto Sample = NewObjectData();
	if (Surface) Sample->SetObjectField(TEXT("native_surface"), Surface->Measure(Time));
	const auto& Frozen = Snap.Bindings[Alias];
	const auto& Instant = Snap.Times[Time];
	const auto& Pose = Instant.Poses[Alias];
	const bool IsComponent = S.Component != EJointComponent::Count;
	const FName Name = IsComponent ? ComponentName(S.Component) : NAME_None;
	const bool Kept = IsComponent && Snap.Retains(S.Bone, Name, Time, false);
	const bool InWindow = Snap.Window.Contains(Time);
	const bool Pending = bDraft && InWindow && !Kept && NeedsCandidate(Row);
	const bool Reference = bDraft && InWindow && !Kept && Frozen.bReferenceBase;
	FRational Tick, Display;
	Snap.Clock.AtRate(Time, Snap.Clock.Tick, Tick);
	Snap.Clock.AtRate(Time, Snap.Clock.Display, Display);
	auto TimeData = NewObjectData();
	TimeData->SetObjectField(TEXT("seconds"), Ratio(Time));
	TimeData->SetObjectField(TEXT("tick"), Ratio(Tick));
	TimeData->SetObjectField(TEXT("display_frame"), Ratio(Display));
	auto Rate = Row.At(TEXT("output")).At(TEXT("sample_rate"));
	FFrameRate OutputRate = Snap.Clock.Display;
	if (Rate.Object())
	{
		int32 N = 0, D = 0;
		if (!Rate.Object()->TryGetNumberField(TEXT("numerator"), N) ||
		    !Rate.Object()->TryGetNumberField(TEXT("denominator"), D) || N <= 0 || D <= 0)
			return V.Fail(Rate, TEXT("Choose a valid output frame rate."));
		OutputRate = FFrameRate(N, D);
	}
	const auto OutputAsset=Row.At(TEXT("output")).At(TEXT("anim_sequence"));
	const TCHAR* RateSource=Rate.Object()?TEXT("declared"):TEXT("sequence_display");
	if (OutputAsset.Text() && FPackageName::DoesPackageExist(FPackageName::ObjectPathToPackageName(OutputAsset.Value->AsString())))
	{
		const auto* Asset=LoadObject<UAnimSequence>(nullptr,*OutputAsset.Value->AsString());
		const auto* Model=Asset?Asset->GetDataModel():nullptr;
		if (!Model) return V.Fail(OutputAsset,TEXT("The existing output does not expose a native animation frame rate."));
		const FFrameRate NativeRate=Model->GetFrameRate();
		if (Rate.Object()) TimeData->SetBoolField(TEXT("declared_rate_matches_output"),OutputRate==NativeRate);
		OutputRate=NativeRate;RateSource=TEXT("native_animation_model");
	}
	TimeData->SetStringField(TEXT("output_rate_source"),RateSource);
	FRational Offset, Output;
	if (!Time.Add({-Snap.Window.Begin.Numerator, Snap.Window.Begin.Denominator}, Offset) ||
	    !Snap.Clock.AtRate(Offset, OutputRate, Output))
		return V.Fail(Item, TEXT("Time exceeds the selected output grid."));
	auto Start = Row.At(TEXT("output")).At(TEXT("start_frame"));
	if (Start.Value)
	{
		int32 First = 0;
		if (!Start.Value->TryGetNumber(First) || double(First) != Start.Value->AsNumber() || !Output.Add({First, 1}, Output))
			return V.Fail(Start, TEXT("Output start frame must be an integer on the native grid."));
	}
	TimeData->SetObjectField(TEXT("output_frame"), Ratio(Output));
	TimeData->SetBoolField(TEXT("on_output_grid"), Output.Denominator == 1);
	Sample->SetObjectField(TEXT("time"), TimeData);
	Sample->SetStringField(TEXT("source"), bDraft ? TEXT("draft") : TEXT("ue"));
	Sample->SetStringField(TEXT("binding"), Alias);
	Sample->SetStringField(TEXT("mesh"), Frozen.Mesh);
	Sample->SetStringField(TEXT("bone"), S.Bone.ToString());
	Sample->SetObjectField(TEXT("component_world"), SRT(Pose.ComponentWorld));
	Sample->SetBoolField(TEXT("window_left"), Snap.Window.ContainsLeftLimit(Time));
	Sample->SetBoolField(TEXT("window_right"), InWindow);
	if (IsComponent)
	{
		Rule->SetStringField(TEXT("unit"), ComponentUnit(S.Component));
		Sample->SetBoolField(TEXT("keep_native_left"), Snap.Retains(S.Bone, Name, Time, true));
		Sample->SetBoolField(TEXT("keep_native_right"), Kept);
	}
	else if (!S.bContact)
		Rule->SetStringField(TEXT("unit"), S.Channel == TEXT("position") ? Input::Relation::Unit(S.Goal.Mode)
		                                   : S.Channel == TEXT("scale")  ? TEXT("ratio")
		                                                                 : TEXT("quaternion_xyzw"));
	Sample->SetStringField(TEXT("native_source"),
	                       Pose.Clips.IsEmpty() ? TEXT("mesh_reference_gap") : TEXT("skeletal_animation_section"));
	if (!Pose.SectionsAtLeftLimit.IsEmpty() || !Pose.Clips.IsEmpty())
	{
		TArray<FValue> Left;
		for (int32 I : Pose.SectionsAtLeftLimit)
			Left.Add(MakeShared<FJsonValueString>(Frozen.Sections[I].Source));
		Sample->SetArrayField(TEXT("left_native_sections"), MoveTemp(Left));
	}
	if (!Pose.Clips.IsEmpty())
	{
		TArray<FValue> Sections;
		for (const auto& Clip : Pose.Clips)
		{
			auto C = NewObjectData();
			C->SetStringField(TEXT("asset"), Frozen.Sections[Clip.Section].Source);
			C->SetNumberField(TEXT("clip_seconds"), Clip.Seconds);
			C->SetNumberField(TEXT("weight"), Clip.Weight);
			Sections.Add(MakeShared<FJsonValueObject>(C));
		}
		Sample->SetArrayField(TEXT("sections"), MoveTemp(Sections));
	}
	FValue Value;
	if (!Measure(V, Item, S, Snap, Instant, Alias, Reference, Sample, Value))
		return false;
	if (Before || After)
	{
		auto Neighbors = NewObjectData();
		auto Append = [&](const TCHAR* Side, const TOptional<FRational>& T) {
			if (!T)
				return true;
			const auto& At = Snap.Times[*T];
			FValue NativeValue;
			auto N = NewObjectData();
			if (!Measure(V, Item, S, Snap, At, Alias, false, N, NativeValue))
				return false;
			FRational F;
			Snap.Clock.AtRate(*T, Snap.Clock.Tick, F);
			N->SetObjectField(TEXT("tick"), Ratio(F));
			N->SetField(TEXT("value"), NativeValue);
			N->SetStringField(TEXT("native_source"), At.Poses[Alias].Clips.IsEmpty() ? TEXT("mesh_reference_gap")
			                                                                         : TEXT("skeletal_animation_section"));
			Neighbors->SetObjectField(Side, N);
			return true;
		};
		if (!Append(TEXT("before"), Before) || !Append(TEXT("after"), After))
			return false;
		Sample->SetObjectField(TEXT("adjacent_native_ticks"), Neighbors);
	}
	Sample->SetStringField(TEXT("base_source"), Reference ? TEXT("definition_reference") : TEXT("native"));
	if (Pending)
	{
		Sample->SetStringField(TEXT("state"), TEXT("pending"));
		Sample->SetStringField(TEXT("missing"), TEXT("A jointly solved candidate is required for this authored pose."));
		Sample->SetField(TEXT("base_value"), Value);
	}
	else
	{
		Sample->SetStringField(TEXT("state"), TEXT("observed"));
		Sample->SetField(TEXT("value"), Value);
	}
	FPath Relative(Key.GetData() + 2, Key.Num() - 2);
	if (auto ValueAt = AssetEdit::ReadDraftValue(Role, Relative))
		Rule->SetField(TEXT("value"), ValueAt);
	Rule->SetObjectField(TEXT("sample"), Sample);
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Source
