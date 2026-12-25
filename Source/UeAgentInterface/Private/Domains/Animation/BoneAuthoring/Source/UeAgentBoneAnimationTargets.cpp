#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationInput.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneGoalRelation.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneMotionLimits.h"

namespace UE::UAI::BoneAuthoring::Source
{
namespace
{
bool Timing(FSourceValidator& V, const FNode& N)
{
	if (!N.Value || N.Value->Type == EJson::Null)
		return true;
	if (!V.Fields(N, {TEXT("profile"), TEXT("limits"), TEXT("accel_frames"), TEXT("brake_frames"), TEXT("accel_shape"),
	                  TEXT("brake_shape"), TEXT("peak_speed")}))
		return false;
	const auto Profile = N.At(TEXT("profile")), Limits = N.At(TEXT("limits"));
	if (Profile.Value && !Profile.Named({TEXT("hermite"), TEXT("beta")}))
		return V.Fail(Profile, TEXT("Choose hermite or beta."));
	if (Limits.Value)
	{
		if (!Limits.Object())
			return V.Fail(Limits, TEXT("Motion limits require an object."));
		Motion::FLimits Parsed;
		FString Field, Why;
		if (!Parsed.Read(*Limits.Object(), Field, Why))
			return V.Fail(Field.IsEmpty() ? Limits : Limits.At(Field), Why);
		const auto Peak = N.At(TEXT("peak_speed"));
		if (Parsed[Motion::ELimit::Speed] > 0. && Peak.Number() &&
		    Peak.Value->AsNumber() > Parsed[Motion::ELimit::Speed])
			return V.Fail(Limits.At(TEXT("speed_max")),
			              TEXT("timing.peak_speed exceeds timing.limits.speed_max for this action."));
	}
	const bool Beta = Profile.Named({TEXT("beta")});
	for (const TCHAR* Key :
	     {TEXT("accel_frames"), TEXT("brake_frames"), TEXT("accel_shape"), TEXT("brake_shape"), TEXT("peak_speed")})
	{
		auto X = N.At(Key);
		if (!Beta && X.Value)
			return V.Fail(X, TEXT("This parameter belongs to beta timing."));
		if (!Beta)
			continue;
		const FString Name = Key;
		if (Name.EndsWith(TEXT("_frames")))
		{
			if (!X.Number() || X.Value->AsNumber() <= 0.)
				return V.Fail(X, TEXT("Provide a positive display-frame duration."));
		}
		else if (X.Value && Name == TEXT("peak_speed"))
		{
			if (!X.Number() || X.Value->AsNumber() < 0.)
				return V.Fail(X, TEXT("Peak speed must be finite and nonnegative."));
		}
		else if (X.Value && X.Object() && Name == TEXT("brake_shape"))
		{
			if (!V.Fields(X, {TEXT("kind"), TEXT("exponent")}))
				return false;
			if (!X.At(TEXT("kind")).Named({TEXT("power")}) || !X.At(TEXT("exponent")).Number() ||
			    X.At(TEXT("exponent")).Value->AsNumber() <= 1.)
				return V.Fail(X, TEXT("A power brake requires an exponent greater than one."));
		}
		else if (X.Value)
		{
			double Shape[2];
			if (!V.Values(X, 2, Shape))
				return false;
			if (Shape[0] <= 1. || Shape[1] <= 1.)
				return V.Fail(X, TEXT("Each beta shape coefficient must exceed one."));
		}
	}
	return true;
}
struct FAnchorDrivers
{
	FTransform Frame;
	TArray<FDriver> Drivers;
};
} // namespace
bool FSourceValidator::Actions(const FNode& N, const FString& Channel, const FWindow& Scope)
{
	if (!Map(N, true))
		return false;
	TArray<FWindow> Windows;
	for (const auto& Pair : N.Object()->Values)
	{
		const auto A = N.At(UaiJson::Name(Pair.Key));
		if (!Fields(A, {TEXT("range"), TEXT("keys"), TEXT("timing"), TEXT("handoff"), TEXT("model")}))
			return false;
		FWindow W;
		if (!Range(A.At(TEXT("range")), &Scope, W, N.Object()->Values.Num() == 1))
			return false;
		Windows.Add(W);
		if (!Timing(*this, A.At(TEXT("timing"))) ||
		    !ModelFields(A.At(TEXT("model")), {TEXT("path"), TEXT("timing")}, W))
			return false;
		auto H = A.At(TEXT("handoff"));
		if (const auto Normal = A.At(TEXT("timing")).At(TEXT("limits")).At(TEXT("normal_accel_max"));
		    Channel == TEXT("transform") && Normal.Value)
			return Fail(Normal, TEXT("Normal acceleration limits are defined for individual channels. Use speed_max, accel_max or brake_max for joint arc travel."));
		if (Channel == TEXT("transform") && H.Object())
			return Fail(H, TEXT("Use carry or stop for a rigid path. A single xyz velocity does not specify angular motion."));
		if (H.Value && H.Value->Type != EJson::Null && !H.Named({TEXT("carry"), TEXT("stop")}))
		{
			if (!Fields(H, {TEXT("mode"), TEXT("velocity")}))
				return false;
			if (!H.At(TEXT("mode")).Named({TEXT("carry")}))
				return Fail(H.At(TEXT("mode")), TEXT("Explicit velocity requires carry."));
			double Velocity[3];
			if (!Values(H.At(TEXT("velocity")), 3, Velocity))
				return false;
		}
		auto Keys = A.At(TEXT("keys"));
		if (!Keys.Value || Keys.Value->Type != EJson::Array || Keys.Value->AsArray().IsEmpty())
			return Fail(Keys, TEXT("Provide at least one target. A lone key holds from the action start."));
		const auto Count = Keys.Value->AsArray().Num();
		Input::FRational Last = W.Begin;
		for (int32 I = 0; I < Count; ++I)
		{
			auto K = Keys.At(I), V = K.At(TEXT("value")), At = K.At(TEXT("at"));
			if (!Fields(K, {TEXT("at"), TEXT("value")}))
				return false;
			double Value[4]{};
			const bool Rotation = Channel == TEXT("orientation");
			if (Channel == TEXT("transform"))
			{
				if (!V.At(TEXT("translation_cm")).Value || !V.At(TEXT("rotation_xyzw")).Value)
					return Fail(V, TEXT("Supply translation_cm and rotation_xyzw together at each transform knot."));
				FTransform Pose;
				if (!Frame(V, Pose)) return false;
			}
			else if (!Values(V, Rotation ? 4 : 3, Value))
				return false;
			if (Rotation && FMath::Abs(FQuat(Value[0], Value[1], Value[2], Value[3]).Size() - 1.) > 1e-4)
				return Fail(V, TEXT("Orientation keys require a unit quaternion."));
			if (Channel == TEXT("scale") && (Value[0] <= 0. || Value[1] <= 0. || Value[2] <= 0.))
				return Fail(V, TEXT("Scale keys require positive ratios."));
			if (At.Value)
			{
				Input::FRational T;
				if (!Time(At, T))
					return false;
				if ((I == 0 && T != W.Begin) || T > W.End || (I > 0 && T <= Last) ||
				    (I < Count - 1 && T >= W.End))
					return Fail(
					    At, TEXT("Start at the action onset and increase key times within the action. An early last key holds."));
				Last = T;
			}
		}
	}
	Windows.Sort([](const FWindow& A, const FWindow& B) { return A.Begin < B.Begin; });
	Input::FRational Cursor = Scope.Begin;
	for (const auto& W : Windows)
	{
		if (W.Begin != Cursor)
			return Fail(N, TEXT("Actions must cover the active span without gaps or overlap."));
		Cursor = W.End;
	}
	// Only a trailing gap has a defined target: hold the final action in its own reference.
	return true;
}
bool ReadGoalSpec(FSourceValidator& V, const FNode& Relation, Input::FGoalSpec& Goal)
{
	const auto Mode = Relation.At(TEXT("mode"));
	if (Mode.Value && (!Mode.Text() || !Input::Relation::ParseMode(Mode.Value->AsString(), Goal.Mode)))
		return V.Fail(Mode, TEXT("Choose exact, direction, distance, axis_range or camera_projection."));
	auto ReadAxis = [&](const TCHAR* Key, FVector& Axis)
	{
		auto Node = Relation.At(Key);
		if (!Node.Value) return true;
		double A[3];
		if (!V.Values(Node, 3, A)) return false;
		Axis = FVector(A[0], A[1], A[2]);
		return Axis.Normalize() || V.Fail(Node, TEXT("Supply a nonzero axis."));
	};
	if (!ReadAxis(TEXT("axis"), Goal.Axis) || !ReadAxis(TEXT("direction_axis"), Goal.DirectionAxis)) return false;
	for (const TCHAR* Bound : {TEXT("min"), TEXT("max")})
	{
		auto X = Relation.At(Bound);
		if (!X.Value) continue;
		if (!X.Number() || !FMath::IsFinite(X.Value->AsNumber())) return V.Fail(X, TEXT("Relation bounds must be finite numbers."));
		if (FCString::Strcmp(Bound, TEXT("min")) == 0) { Goal.Min = X.Value->AsNumber(); Goal.bHasMin = true; }
		else { Goal.Max = X.Value->AsNumber(); Goal.bHasMax = true; }
	}
	if (Goal.bHasMin && Goal.bHasMax && Goal.Min > Goal.Max)
		return V.Fail(Relation, TEXT("Relation min must not exceed max."));
	for (const TCHAR* CameraField : {TEXT("camera_hfov_deg"), TEXT("camera_aspect")})
	{
		auto X = Relation.At(CameraField);
		if (!X.Value) continue;
		if (!X.Number() || !FMath::IsFinite(X.Value->AsNumber()) || X.Value->AsNumber() <= 0.)
			return V.Fail(X, TEXT("Camera projection parameters must be finite and positive."));
		if (FCString::Strcmp(CameraField, TEXT("camera_hfov_deg")) == 0) Goal.CameraHFovDegrees = X.Value->AsNumber();
		else Goal.CameraAspect = X.Value->AsNumber();
	}
	if (Goal.CameraHFovDegrees >= 180.) return V.Fail(Relation.At(TEXT("camera_hfov_deg")), TEXT("Camera horizontal FOV must be below 180 degrees."));
	auto Occluded = Relation.At(TEXT("occluded"));
	if (Occluded.Value)
	{
		if (Occluded.Value->Type != EJson::Boolean) return V.Fail(Occluded, TEXT("occluded must be boolean."));
		Goal.bOccluded = Occluded.Value->AsBool();
	}
	auto Missing = Relation.At(TEXT("missing"));
	if (Missing.Value)
	{
		if (Missing.Value->Type != EJson::Boolean) return V.Fail(Missing, TEXT("missing must be boolean."));
		Goal.bMissing = Missing.Value->AsBool();
	}
	auto Confidence = Relation.At(TEXT("confidence"));
	if (Confidence.Value)
	{
		if (!Confidence.Number() || !FMath::IsFinite(Confidence.Value->AsNumber()) || Confidence.Value->AsNumber() < 0. || Confidence.Value->AsNumber() > 1.)
			return V.Fail(Confidence, TEXT("Target confidence must be in [0,1]."));
		Goal.Confidence = Confidence.Value->AsNumber();
	}
	return true;
}
bool FSourceValidator::Targets(const FNode& N, const FBinding& Binding, const FWindow& Scope)
{
	if (!Map(N))
		return false;
	if (!N.Object())
		return true;
	TMap<TPair<FName, FString>, TArray<FAnchorDrivers>> Groups;
	for (const auto& Pair : N.Object()->Values)
	{
		const FString& PairName = UaiJson::Name(Pair.Key);
		auto T = N.At(PairName);
		if (!Fields(T,
		            {TEXT("drive_group"), TEXT("bone"), TEXT("frame"), TEXT("reference"), TEXT("position"), TEXT("orientation"), TEXT("transform"), TEXT("scale")}))
			return false;
		if (const auto G=T.At(TEXT("drive_group")); G.Value && (!G.Text() || G.Value->AsString().IsEmpty()))
			return Fail(G,TEXT("Use a drive group from the bound skeleton definition."));
		FName BoneName;
		FTransform Anchor;
		if (!Bone(T.At(TEXT("bone")), Binding, BoneName) || !Frame(T.At(TEXT("frame")), Anchor) ||
		    !Reference(T.At(TEXT("reference")), false))
			return false;
		bool Any = false;
		for (const TCHAR* Name : {TEXT("position"), TEXT("orientation"), TEXT("scale")})
		{
			auto C = T.At(Name);
			if (!C.Value)
				continue;
			Any = true;
			const bool Position = FCString::Strcmp(Name, TEXT("position")) == 0;
			if (Position)
			{
				if (!Fields(C, {TEXT("axes"), TEXT("weight"), TEXT("active"), TEXT("mode"), TEXT("axis"),
				                TEXT("direction_axis"), TEXT("min"), TEXT("max"), TEXT("camera_hfov_deg"),
				                TEXT("camera_aspect"), TEXT("occluded"), TEXT("missing"), TEXT("confidence")}))
					return false;
				Input::FGoalSpec Spec;
				if (!ReadGoalSpec(*this, C, Spec)) return false;
			}
			else if (!Fields(C, {TEXT("axes"), TEXT("weight"), TEXT("active")}))
				return false;
			auto Weight = C.At(TEXT("weight")), AxesNode = C.At(TEXT("axes")), Active = C.At(TEXT("active"));
			if (Weight.Value && (!Weight.Number() || Weight.Value->AsNumber() <= 0.))
				return Fail(Weight, TEXT("Target weight must be positive."));
			if (FCString::Strcmp(Name, TEXT("orientation")) == 0 && AxesNode.Value)
				return Fail(AxesNode, TEXT("Orientation is one whole quaternion."));
			uint8 Mask;
			if (!Axes(AxesNode, Mask) || !Map(Active, true))
				return false;
			// Concurrent physical intentions share one limited motor. Overlap inside
			// one authored curve would instead give two values for a single time.
			auto& List = Groups.FindOrAdd({BoneName, PairName + TEXT("/") + Name});
			auto* G = List.FindByPredicate([&](const FAnchorDrivers& A) {
				return A.Frame.GetTranslation() == Anchor.GetTranslation() &&
				       A.Frame.GetRotation().Equals(Anchor.GetRotation(), 1.e-12);
			});
			if (!G)
			{
				G = &List.AddDefaulted_GetRef();
				G->Frame = Anchor;
			}
			for (const auto& Span : Active.Object()->Values)
			{
				auto S = Active.At(UaiJson::Name(Span.Key));
				FWindow W;
				if (!Fields(S, {TEXT("range"), TEXT("actions")}) ||
				    !Range(S.At(TEXT("range")), &Scope, W, Active.Object()->Values.Num() == 1) ||
				    !Actions(S.At(TEXT("actions")), T.At(TEXT("transform")).Value && FCString::Strcmp(Name, TEXT("scale")) ?
				             TEXT("transform") : Name, W))
					return false;
				G->Drivers.Add({BoneName, Anchor, Name, Mask, W, S.Key});
			}
		}
		if (!Any)
			return Fail(T, TEXT("Provide a transform, position, orientation or scale target channel."));
	}
	for (auto& Set : Groups)
		for (auto& Group : Set.Value)
		{
			Group.Drivers.Sort([](const FDriver& A, const FDriver& B) { return A.Time.Begin < B.Time.Begin; });
			const FDriver* Last[3] = {};
			for (const auto& D : Group.Drivers)
				for (int32 Axis = 0; Axis < 3; ++Axis)
				{
					if (!(D.Axes & (1 << Axis)))
						continue;
					if (Last[Axis] && D.Time.Begin < Last[Axis]->Time.End)
					{
						auto Cause = MakeShared<FJsonObject>();
						TArray<FValue> Other;
						for (const auto& Part : Last[Axis]->Source)
							Other.Add(MakeShared<FJsonValueString>(Part));
						Cause->SetArrayField(TEXT("other_key"), MoveTemp(Other));
						Fail({nullptr, D.Source},
						     TEXT("Same bone, local anchor, channel and axis overlap with ") +
						         FString::Join(Last[Axis]->Source, TEXT(".")),
						     TEXT("animation_driver_overlap"));
						Issue.ConstraintEvidence = Cause;
						return false;
					}
					Last[Axis] = &D;
				}
		}
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Source
