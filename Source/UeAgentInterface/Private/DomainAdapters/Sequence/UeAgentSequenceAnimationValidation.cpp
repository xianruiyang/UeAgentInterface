#include "DomainAdapters/Sequence/UeAgentSequenceAnimation.h"
#include "UeAgentJsonFields.h"
#include "DomainAdapters/Sequence/UeAgentSequenceAnimationNode.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationSource.h"
#include "ControlRig.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "Utilities/AuthoringCore/UeAgentMovieSceneBindingName.h"
#include "Rigs/RigHierarchy.h"
#include "Sequencer/MovieSceneControlRigParameterSection.h"

namespace UE::UAI::DomainAdapters::Sequence::Animation
{
namespace
{
struct FWindow { FFrameNumber Begin, End; };
class FValidator
{
public:
	ULevelSequence& Sequence;
	AssetEdit::FIssue& Issue;
	TArray<FRigTarget> Rigs;
	FObject Events;

	bool Fail(const FNode& N, const TCHAR* Message, const TCHAR* Code = TEXT("invalid_animation_field"))
	{
		Issue = {Code, Message, N.Key};
		Issue.File = File;
		return false;
	}
	bool Fields(const FNode& N, std::initializer_list<const TCHAR*> Allowed)
	{
		if (!N.Object()) return Fail(N, TEXT("Supply a named object."));
		for (const auto& Pair : N.Object()->Values)
		{
			const FString& PairName = UaiJson::Name(Pair.Key);
			bool Found = false;
			for (const auto* Name : Allowed) if (PairName == Name) { Found = true; break; }
			if (!Found) return Fail(N.At(PairName), TEXT("This animation field is unknown."));
		}
		return true;
	}
	bool Range(const FNode& N, const FWindow* Parent, FWindow& Out, bool Inherit = false)
	{
		if (!N.Value && Parent && Inherit) { Out = *Parent; return true; }
		if (!N.Value || N.Value->Type != EJson::Array || N.Value->AsArray().Num() != 2)
			return Fail(N, TEXT("Supply a two-point half-open range in display frames, event names or native ticks."));
		if (!Time(Sequence, N.At(0).Value, Events, Out.Begin)) return Fail(N.At(0), TEXT("The start must resolve exactly to a native tick."));
		if (!Time(Sequence, N.At(1).Value, Events, Out.End)) return Fail(N.At(1), TEXT("The end must resolve exactly to a native tick."));
		if (Out.Begin >= Out.End || (Parent && (Out.Begin < Parent->Begin || Out.End > Parent->End)))
			return Fail(N, TEXT("The range must be increasing and contained in the enclosing range."));
		return true;
	}
	bool Insert(const FNode& N, const FWindow& W, TArray<FWindow>& Windows)
	{
		for (const auto& Other : Windows)
			if (W.Begin < Other.End && Other.Begin < W.End) return Fail(N, TEXT("Two drivers overlap on this component."), TEXT("animation_driver_overlap"));
		Windows.Add(W);
		return true;
	}
	bool Numeric(const FNode& N, int32 Axes)
	{
		if (Axes == 1 && N.Number()) return true;
		if (!N.Value || N.Value->Type != EJson::Array || N.Value->AsArray().Num() != Axes)
			return Fail(N, TEXT("Supply the number of axes reported by the bound control's rules."));
		for (int32 I=0; I<Axes; ++I) if (!N.At(I).Number()) return Fail(N.At(I), TEXT("Supply a finite numeric value."));
		return true;
	}
	bool Reference(const FNode& N, const FRigTarget* Local)
	{
		if (!N.Text()) return Fail(N, TEXT("Select a named Sequence binding or Rig control."));
		const FString Name = N.Value->AsString();
		if (Name == TEXT("control_local")) return true;
		if (Local && Local->Rig->GetHierarchy()->Contains(FRigElementKey(FName(*Name), ERigElementType::Control))) return true;
		int32 Count = 0;
		for (const auto& Rig : Rigs)
			for (const auto* Control : Rig.Rig->GetHierarchy()->GetControls())
				if (Name == Control->GetName() || Name == Rig.Alias + TEXT("/") + Control->GetName()) ++Count;
		for (const auto& Binding : Sequence.GetMovieScene()->GetBindings())
			if (Name == UeAgentTimeline::NativeBindingName(*Sequence.GetMovieScene(), Binding)) ++Count;
		return Count == 1 || Fail(N, Count ? TEXT("The reference matches multiple native objects. Qualify the control with its target.") :
			TEXT("The reference is absent from the current sequence and bound rigs."), TEXT("animation_reference_unresolved"));
	}
	bool Model(const FNode& N, std::initializer_list<const TCHAR*> Roles)
	{
		if (N.Null()) return true;
		if (!Fields(N, Roles)) return false;
		for (const auto& Pair : N.Object()->Values)
		{
			const FString& PairName = UaiJson::Name(Pair.Key);
			const auto M = N.At(PairName);
			if (M.Null()) continue;
			if (!Fields(M, {TEXT("id"),TEXT("params")})) return false;
			const auto Id=M.At(TEXT("id"));
			const auto Descriptor=Id.Text() ? ModelDescription(Id.Value->AsString(),PairName) : nullptr;
			if (!Descriptor) return Fail(Id, TEXT("No provider with this model ID is registered for this role."), TEXT("animation_model_unavailable"));
			const auto Params = M.At(TEXT("params"));
			if (Params.Value && !Params.Object()) return Fail(Params,TEXT("Model parameters must be an object."));
			if (Params.Value && Id.Value->AsString()==TEXT("theory") && !Fields(Params, {})) return false;
		}
		return true;
	}
	bool Timing(const FNode& N)
	{
		if (N.Null()) return true;
		if (!Fields(N, {TEXT("profile"),TEXT("accel_frames"),TEXT("brake_frames"),TEXT("accel_shape"),TEXT("brake_shape"),TEXT("peak_speed")})) return false;
		if (N.At(TEXT("profile")).Value && !N.At(TEXT("profile")).Named({TEXT("hermite"),TEXT("beta")})) return Fail(N.At(TEXT("profile")), TEXT("Choose hermite or beta."));
		if (!N.At(TEXT("profile")).Named({TEXT("beta")})) return N.Object()->Values.Num() <= 1 || Fail(N, TEXT("Acceleration, braking and peak-speed options belong to the beta profile."));
		for (const auto* Name : {TEXT("accel_frames"),TEXT("brake_frames")})
		{
			const auto V = N.At(Name); FFrameNumber T;
			if (!V.Number() || !Time(Sequence,V.Value,nullptr,T) || T.Value <= 0) return Fail(V,TEXT("Supply a positive display-frame duration exactly representable in the Sequence clock."));
		}
		const auto Peak = N.At(TEXT("peak_speed"));
		if (Peak.Value && (!Peak.Number() || Peak.Value->AsNumber() < 0)) return Fail(Peak,TEXT("Peak speed must be a finite nonnegative number."));
		for (const auto* Name : {TEXT("accel_shape"),TEXT("brake_shape")})
		{
			const auto Shape = N.At(Name);
			if (!Shape.Value) continue;
			if (Shape.Object() && FString(Name)==TEXT("brake_shape"))
			{
				if (!Fields(Shape,{TEXT("kind"),TEXT("exponent")})) return false;
				if (!Shape.At(TEXT("kind")).Named({TEXT("power")}) || !Shape.At(TEXT("exponent")).Number() || Shape.At(TEXT("exponent")).Value->AsNumber()<=1)
					return Fail(Shape,TEXT("A power brake needs an exponent greater than one."));
			}
			else if (!Numeric(Shape,2) || Shape.At(0).Value->AsNumber()<=1 || Shape.At(1).Value->AsNumber()<=1)
				return Fail(Shape,TEXT("Both beta shape parameters must be greater than one."));
		}
		return true;
	}
	bool Actions(const FNode& Active, const FWindow& Parent, const FRigTarget& Rig, int32 Axes)
	{
		const FNode Items = Active.At(TEXT("actions"));
		if (!Items.Object() || Items.Object()->Values.IsEmpty()) return Fail(Items,TEXT("An active interval requires at least one action."));
		TArray<FWindow> Windows;
		for (const auto& Pair : Items.Object()->Values)
		{
			const auto A=Items.At(UaiJson::Name(Pair.Key));
			if (!Fields(A,{TEXT("range"),TEXT("keys"),TEXT("space"),TEXT("timing"),TEXT("handoff"),TEXT("model")})) return false;
			FWindow W;
			if (!Range(A.At(TEXT("range")),&Parent,W,Items.Object()->Values.Num()==1) || !Insert(A,W,Windows)) return false;
			if (A.At(TEXT("space")).Value && !Reference(A.At(TEXT("space")),&Rig)) return false;
			if (!Model(A.At(TEXT("model")),{TEXT("path"),TEXT("timing")}) || !Timing(A.At(TEXT("timing")))) return false;
			const auto H=A.At(TEXT("handoff"));
			if (H.Value && !H.Named({TEXT("stop"),TEXT("carry")}))
			{
				if (!Fields(H,{TEXT("mode"),TEXT("velocity")}) || !H.At(TEXT("mode")).Named({TEXT("carry")}) || !Numeric(H.At(TEXT("velocity")),Axes))
					return Fail(H,TEXT("Choose stop, carry, or a carry velocity in this component's space."));
			}
			const auto Keys=A.At(TEXT("keys"));
			if (!Keys.Value || Keys.Value->Type!=EJson::Array || Keys.Value->AsArray().Num()<2) return Fail(Keys,TEXT("An action must pass through at least two keys."));
			FFrameNumber Previous=W.Begin;
			for (int32 I=0; I<Keys.Value->AsArray().Num(); ++I)
			{
				const auto K=Keys.At(I);
				if (!Fields(K,{TEXT("value"),TEXT("at")}) || !Numeric(K.At(TEXT("value")),Axes)) return false;
				if (K.At(TEXT("at")).Value)
				{
					FFrameNumber T;
					if (!Time(Sequence,K.At(TEXT("at")).Value,Events,T) ||
						(I==0 ? T!=W.Begin : I==Keys.Value->AsArray().Num()-1 ? T!=W.End : T<=Previous || T>=W.End))
						return Fail(K.At(TEXT("at")),TEXT("Locked keys must be increasing, with endpoints at the action boundaries."));
					Previous=T;
				}
			}
		}
		Windows.Sort([](const auto& A,const auto& B){return A.Begin<B.Begin;});
		FFrameNumber Cursor=Parent.Begin;
		for (const auto& W : Windows) { if (W.Begin!=Cursor) return Fail(Items,TEXT("Actions must cover their active interval without gaps.")); Cursor=W.End; }
		return Cursor==Parent.End || Fail(Items,TEXT("Actions must reach the end of the active interval."));
	}
	bool Stiffness(const FNode& N,const FWindow& W)
	{
		if (N.Null()) return true;
		if (!Fields(N,{TEXT("value"),TEXT("segments")})) return false;
		auto Value=[&](const FNode& V){return (V.Number() && V.Value->AsNumber()>=0 && V.Value->AsNumber()<=1) || Fail(V,TEXT("Stiffness is between zero and one."));};
		if (N.At(TEXT("value")).Value && !Value(N.At(TEXT("value")))) return false;
		const auto Segments=N.At(TEXT("segments"));
		if (!Segments.Value) return true;
		if (Segments.Value->Type!=EJson::Array) return Fail(Segments,TEXT("Supply an array of non-overlapping stiffness segments."));
		TArray<FWindow> Windows;
		for (int32 I=0; I<Segments.Value->AsArray().Num(); ++I)
		{
			const auto S=Segments.At(I); FWindow Part;
			if (!Fields(S,{TEXT("range"),TEXT("value")}) || !Range(S.At(TEXT("range")),&W,Part) || !Insert(S,Part,Windows) || !Value(S.At(TEXT("value")))) return false;
		}
		return true;
	}
	bool Component(const FNode& C,const FRigTarget& Rig,const FWindow& W,int32 Axes)
	{
		if (!Fields(C,{TEXT("active"),TEXT("follow")})) return false;
		TArray<FWindow> Windows;
		for (const auto& Mode : C.Object()->Values)
		{
			const auto Group=C.At(UaiJson::Name(Mode.Key));
			if (!Group.Object()) return Fail(Group,TEXT("Supply named time intervals."));
			for (const auto& Entry : Group.Object()->Values)
			{
				const auto Span=Group.At(UaiJson::Name(Entry.Key));
				const bool Active=Mode.Key==TEXT("active");
				if (Active ? !Fields(Span,{TEXT("range"),TEXT("actions")}) : !Fields(Span,{TEXT("range"),TEXT("source"),TEXT("rest"),TEXT("stiffness"),TEXT("model")})) return false;
				FWindow SpanRange;
				if (!Range(Span.At(TEXT("range")),&W,SpanRange,Active && Group.Object()->Values.Num()==1) || !Insert(Span,SpanRange,Windows)) return false;
				if (Active) {if (!Actions(Span,SpanRange,Rig,Axes)) return false;}
				else if ((Span.At(TEXT("source")).Value && !Reference(Span.At(TEXT("source")),&Rig)) ||
					(Span.At(TEXT("rest")).Value && !Numeric(Span.At(TEXT("rest")),Axes)) ||
					!Model(Span.At(TEXT("model")),{TEXT("follow")}) || !Stiffness(Span.At(TEXT("stiffness")),SpanRange)) return false;
			}
		}
		return true;
	}
	bool Run(const FNode& Root)
	{
		if (!Fields(Root,{TEXT("events"),TEXT("targets"),TEXT("contacts"),TEXT("bone_animation"),TEXT("physics_scene")})) return false;
		const auto BoneSource=Root.At(TEXT("bone_animation"));
		if(BoneSource.Value && !BoneAuthoring::Source::Validate(Sequence,*Root.Object(),Issue)) return false;
		const auto E=Root.At(TEXT("events"));
		Events=E.Object();
		if (E.Value && !Events) return Fail(E,TEXT("Supply a map of named display frames or exact ticks."));
		if (Events && !BoneSource.Value) for (const auto& Event : Events->Values) { FFrameNumber T; if (!Time(Sequence,Event.Value,nullptr,T)) return Fail(E.At(UaiJson::Name(Event.Key)),TEXT("The event is not an exact sequence time.")); }
		const auto Targets=Root.At(TEXT("targets"));
		if (!Targets.Object()) return Fail(Targets,TEXT("Supply a map of bound rig targets."));
		if(!Targets.Object()->Values.IsEmpty() || (Root.At(TEXT("contacts")).Object() && !Root.At(TEXT("contacts")).Object()->Values.IsEmpty())) Discover(Sequence,Rigs);
		for (const auto& Entry : Targets.Object()->Values)
		{
			const FString& EntryName = UaiJson::Name(Entry.Key);
			const auto Target=Targets.At(EntryName);
			const auto* Rig=Rigs.FindByPredicate([&](const auto& R){return R.Alias==EntryName;});
			if (!Rig) return Fail(Target,TEXT("Select a current target from the sequence's rig_control query."),TEXT("animation_rig_unresolved"));
			if (!Fields(Target,{TEXT("range"),TEXT("controls"),TEXT("model")}) || !Model(Target.At(TEXT("model")),{TEXT("path"),TEXT("timing"),TEXT("follow")})) return false;
			FWindow W;
			if (!Range(Target.At(TEXT("range")),nullptr,W)) return false;
			const auto Controls=Target.At(TEXT("controls"));
			if (!Controls.Object()) return Fail(Controls,TEXT("Supply a map keyed by native control name."));
			for (const auto& ControlEntry : Controls.Object()->Values)
			{
				const auto C=Controls.At(UaiJson::Name(ControlEntry.Key));
				const auto* Native=Rig->Rig->GetHierarchy()->Find<FRigControlElement>(FRigElementKey(FName(*ControlEntry.Key),ERigElementType::Control));
				if (!Native || !C.Object()) return Fail(C,TEXT("This control must be an existing native Rig control."),TEXT("animation_control_unresolved"));
				TArray<FControlComponent> Actual;
				for (auto* Section : Rig->Sections) Components(*Section,*Native,Actual);
				for (const auto& Part : C.Object()->Values)
				{
					const FString& PartName = UaiJson::Name(Part.Key);
					const auto* Channel=Actual.FindByPredicate([&](const auto& Item){return Item.Name==PartName;});
					if (!Channel) return Fail(C.At(PartName),TEXT("This native control has no writable channel for the selected component."),TEXT("component_unavailable"));
					if (!Component(C.At(PartName),*Rig,W,Channel->Axes.Num())) return false;
				}
			}
		}
		const auto Contacts=Root.At(TEXT("contacts"));
		if (!Contacts.Value) return true;
		if (!Contacts.Object()) return Fail(Contacts,TEXT("Supply named contacts."));
		for (const auto& Pair : Contacts.Object()->Values)
		{
			const auto C=Contacts.At(UaiJson::Name(Pair.Key)); FWindow W;
			if (!Fields(C,{TEXT("range"),TEXT("from"),TEXT("target"),TEXT("offset"),TEXT("arrival"),TEXT("lock")}) ||
				!Range(C.At(TEXT("range")),nullptr,W) || !Reference(C.At(TEXT("from")),nullptr) || !Reference(C.At(TEXT("target")),nullptr)) return false;
			const auto Lock=C.At(TEXT("lock"));
			if (!Lock.Value || Lock.Value->Type!=EJson::Array || Lock.Value->AsArray().IsEmpty()) return Fail(Lock,TEXT("List contact components to constrain."));
			for (int32 I=0; I<Lock.Value->AsArray().Num(); ++I) if (!Lock.At(I).Named({TEXT("position"),TEXT("rotation")})) return Fail(Lock.At(I),TEXT("Contact locking supports position and rotation."));
			if (C.At(TEXT("arrival")).Value && !C.At(TEXT("arrival")).Named({TEXT("match"),TEXT("impact")})) return Fail(C.At(TEXT("arrival")),TEXT("Choose match or impact."));
		}
		return true;
	}
};
}
bool Validate(ULevelSequence& Sequence,const FObject& Document,AssetEdit::FIssue& Issue)
{
	FValidator Validator{Sequence,Issue};
	return Validator.Run({MakeShared<FJsonValueObject>(Document),{}});
}
bool ValidateModelFields(ULevelSequence& Sequence,const FNode& Node,std::initializer_list<const TCHAR*> Roles,AssetEdit::FIssue& Issue)
{
	FValidator Validator{Sequence,Issue};
	return Validator.Model(Node,Roles);
}
}
