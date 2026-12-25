#include "DomainAdapters/Sequence/UeAgentSequenceMotionEvaluation.h"
#include "UeAgentJsonFields.h"
#include "DomainAdapters/Sequence/UeAgentSequenceMotionCollision.h"
#include "Channels/MovieSceneInterpolation.h"
#include "DomainAdapters/Sequence/UeAgentSequenceJointProjection.h"
#include "DomainAdapters/Sequence/UeAgentSequenceAnimationData.h"
#include "Algo/BinarySearch.h"
#include "ControlRig.h"
#include "Components/SkeletalMeshComponent.h"
#include "Core/Contract/UeAgentContractJson.h"
#include "JsonUtils/JsonPointer.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "Misc/SecureHash.h"
#include "Rigs/RigHierarchy.h"
#include "Rigs/FKControlRig.h"
#include "Sequencer/MovieSceneControlRigParameterSection.h"
#include "Serialization/JsonSerializer.h"
#include "Utilities/AuthoringCore/UeAgentMovieSceneAuthoring.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringDiagnostics.h"

namespace UE::UAI::DomainAdapters::Sequence::Animation
{
namespace
{
struct FWindow { FFrameNumber First,Last; };
struct FSpan
{
	FWindow Window;
	FString Mode,Name,Reference,Path;
	FObject Intent;
	TOptional<FWindow> WriteRange;
	FWindow Output() const {return WriteRange.Get(Window);}
};
struct FWork
{
	const FRigTarget* Target=nullptr;
	FRigElementKey Control;
	FString Component;
	FObject Models;
	TArray<FSpan> Spans;
	TMap<int32,FString> LocalSolveKeys;
	struct FSeam { FVector At,Neighbor; TArray<TOptional<FMovieSceneFloatValue>> Keys; bool bInteriorLock=false; };
	TMap<int32,FSeam> KeptBefore,KeptAfter;
	TMap<int32,TArray<TOptional<FMovieSceneFloatValue>>> GapGuards;
	TArray<FWindow> Changed;
	FName DrivenBone;
	TArray<FWindow> JointWindows;
	TArray<int32> ProjectionTicks;
	TMap<int32,FVector> WorldGoals;
	TMap<int32,double> MovableJoints;
};
struct FAnchor
{
	const FRigTarget* Target;
	FName Control,Bone;
	FString Component;
	FSpan Span;
};
struct FTrack
{
	UMovieSceneControlRigParameterSection* Section=nullptr;
	FControlComponent Component;
};
FString Text(const FObject& O,const TCHAR* K,const FString& Default={})
{
	FString R; return O && O->TryGetStringField(K,R) ? R : Default;
}
FWindow Range(ULevelSequence& Sequence,const FObject& O,const FObject& Events,FWindow W={})
{
	const TArray<FValue>* R=nullptr;
	if (O && O->TryGetArrayField(TEXT("range"),R)) { Time(Sequence,(*R)[0],Events,W.First); Time(Sequence,(*R)[1],Events,W.Last); }
	return W;
}
bool Fail(Contract::FDiagnostic& Error,const TCHAR* Code,const FString& Message,const FString& Path)
{
	Error=Contract::FDiagnostic::Failure(Code,Message,TEXT("animation_solve"));
	Error.PropertyPath=Path;
	Error.Source.SourceFile=File;
	Error.Source.JsonPath=Path;
	return false;
}
FTrack Track(const FWork& W,FFrameNumber Tick)
{
	FTrack Found;
	const FRigControlElement* Control = W.Target->Rig->FindControl(W.Control.Name);
	if (!Control) return Found;
	for (auto* Section:W.Target->Sections)
	{
		if (!Section->GetRange().Contains(Tick)) continue;
		TArray<FControlComponent> All;
		Components(*Section,*Control,All);
		if (auto* Part=All.FindByPredicate([&](const auto& C){return C.Name==W.Component;}))
		{
			if (Found.Section) return {};
			Found={Section,*Part};
		}
	}
	return Found;
}
FVector ValueAt(const FTrack& T,FFrameNumber Tick)
{
	FVector V=FVector::ZeroVector;
	for (int32 I=0; I<T.Component.Axes.Num(); ++I) {float F=0.; T.Component.Axes[I]->Evaluate(Tick,F); V[I]=F;}
	return V;
}
FWork::FSeam ReadSeam(const FTrack& T,FFrameNumber Tick,int32 Outside,bool bInterior=false)
{
	FWork::FSeam Result{ValueAt(T,Tick),ValueAt(T,Tick+Outside)};
	Result.bInteriorLock=bInterior;
	for (auto* Axis:T.Component.Axes)
	{
		const auto Data=Axis->GetData();
		const int32 Index=Algo::LowerBound(Data.GetTimes(),Tick);
		if (Index<Data.GetTimes().Num() && Data.GetTimes()[Index]==Tick) Result.Keys.Add(Data.GetValues()[Index]);
		else Result.Keys.AddDefaulted();
	}
	return Result;
}
TArray<TOptional<FMovieSceneFloatValue>> ReadGapGuard(const FTrack& Track,FFrameNumber Tick)
{
	TArray<TOptional<FMovieSceneFloatValue>> Result;
	for(auto* Channel:Track.Component.Axes)
	{
		auto& Guard=Result.AddDefaulted_GetRef();
		const auto Data=Channel->GetData();
		const int32 Next=Algo::LowerBound(Data.GetTimes(),Tick);
		if(Next<Data.GetTimes().Num() && Data.GetTimes()[Next]==Tick)
		{
			Guard=Data.GetValues()[Next];
			continue;
		}
		float Value=0.;
		if(!Channel->Evaluate(Tick,Value)) continue;
		FMovieSceneFloatValue Key(Value);
		Key.InterpMode=RCIM_Linear;
		if(Next>0 && Next<Data.GetTimes().Num())
		{
			const auto& Left=Data.GetValues()[Next-1];
			Key.InterpMode=Left.InterpMode;
			if(Left.InterpMode==RCIM_Cubic)
			{
				const auto Slope=Channel->GetInterpolationForTime(Tick).ComputeDerivative();
				double Tangent=0.;
				if(Slope.IsSet() && Slope->Evaluate(Tick,Tangent))
				{
					Key.TangentMode=RCTM_Break;
					Key.Tangent.ArriveTangent=Key.Tangent.LeaveTangent=float(Tangent);
				}
			}
		}
		Guard=Key;
	}
	return Result;
}
FVector Delta(const FString& Component,const FVector& From,const FVector& To)
{
	if (Component!=TEXT("rotation")) return To-From;
	return RotationVectorRadians(FQuat::MakeFromEuler(To)*FQuat::MakeFromEuler(From).Inverse())*(180./UE_DOUBLE_PI);
}
FVector Convert(const FString& Component,const FVector& Value,const FTransform& From,const FTransform& To)
{
	if (Component==TEXT("position")) return To.InverseTransformPosition(From.TransformPosition(Value));
	if (Component==TEXT("rotation"))
	{
		if (To.GetRotation().Equals(From.GetRotation(),0.) && To.GetScale3D().Equals(From.GetScale3D(),0.)) return Value;
		// Control offsets may be mirrored even when the bound actor has unit scale.
		// Match the same signed-scale composition Sequencer uses to evaluate the pose.
		const FTransform WorldPose=FTransform(FQuat::MakeFromEuler(Value))*From;
		return WorldPose.GetRelativeTransform(To).GetRotation().Euler();
	}
	if (Component==TEXT("scale")) return Value*From.GetScale3D()*FTransform::GetSafeScaleReciprocal(To.GetScale3D());
	return Value;
}
FVector Advance(const FString& Component,const FVector& Pose,const FVector& Velocity,double Seconds)
{
	if (Component!=TEXT("rotation")) return Pose+Velocity*Seconds;
	const double Speed=Velocity.Size();
	if (Speed<UE_DOUBLE_SMALL_NUMBER) return Pose;
	return (FQuat(Velocity/Speed,FMath::DegreesToRadians(Speed*Seconds))*FQuat::MakeFromEuler(Pose)).Euler();
}
FVector ContactOffset(const FSpan& Contact,const FString& Component,const FVector& OnArrival)
{
	const auto Offset=Contact.Intent->TryGetField(TEXT("offset"));
	if (Offset && Offset->Type==EJson::String && Offset->AsString()==TEXT("keep")) return OnArrival;
	if (Offset && Offset->Type==EJson::Object && Offset->AsObject()->HasField(Component))
		return Vector(Offset->AsObject()->TryGetField(Component));
	return Offset && Offset->Type==EJson::Array ? Vector(Offset) : FVector::ZeroVector;
}
FMovieSceneFloatChannel* Axis(const TArray<FRigTarget>& Targets,const FUeAgentMotionAxisPatch& P,UMovieSceneControlRigParameterSection*& Owner)
{
	for (const auto& Target:Targets)
	{
		if (Target.NativeId!=P.Target) continue;
		const auto* Control=Target.Rig->FindControl(P.Control);
		if (!Control) return nullptr;
		for (auto* Section:Target.Sections)
		{
			if (Section->GetFName()!=P.Section) continue;
			TArray<FControlComponent> All; Components(*Section,*Control,All);
			const auto* C=All.FindByPredicate([&](const auto& V){return V.Name==P.Component;});
			Owner=Section;
			return C && C->Axes.IsValidIndex(P.Axis) ? C->Axes[P.Axis] : nullptr;
		}
	}
	return nullptr;
}
void ReadKeys(const FMovieSceneFloatChannel& C,FFrameNumber First,FFrameNumber Last,TArray<FFrameNumber>& Times,TArray<FMovieSceneFloatValue>& Values)
{
	const auto D=C.GetData();
	const int32 From=Algo::LowerBound(D.GetTimes(),First),To=Algo::UpperBound(D.GetTimes(),Last);
	for (int32 I=From; I<To;++I) {Times.Add(D.GetTimes()[I]); Values.Add(D.GetValues()[I]);}
}
void Replace(FMovieSceneFloatChannel& C,FFrameNumber First,FFrameNumber Last,const TArray<FFrameNumber>& Times,const TArray<FMovieSceneFloatValue>& Values)
{
	auto D=C.GetData();
	const int32 From=Algo::LowerBound(D.GetTimes(),First),To=Algo::UpperBound(D.GetTimes(),Last);
	for (int32 I=To-1; I>=From;--I) D.RemoveKey(I);
	for (int32 I=0; I<Times.Num();++I) D.UpdateOrAddKey(Times[I],Values[I]);
}
bool SameWork(const FWork& A,const FWork& B)
{
	return A.Target->NativeId==B.Target->NativeId && A.Control==B.Control && A.Component==B.Component;
}
bool SameObject(const FObject& A,const FObject& B)
{
	return A==B || (A && B && FJsonValue::CompareEqual(FJsonValueObject(A),FJsonValueObject(B)));
}
bool ReferencesDriver(const FWork& W,const FSpan& Span,const FWork& Driver)
{
	const bool RelatedRig=W.Target->NativeId==Driver.Target->NativeId;
	auto* H=W.Target->Rig->GetHierarchy();
	const auto Bone=[](FName N){return FRigElementKey(N,ERigElementType::Bone);};
	const bool Mapped=RelatedRig && !W.DrivenBone.IsNone() && !Driver.DrivenBone.IsNone() && W.DrivenBone!=Driver.DrivenBone;
	if (Mapped && Span.Mode==TEXT("follow") && W.Component==TEXT("rotation") &&
		H->IsParentedTo(Bone(Driver.DrivenBone),Bone(W.DrivenBone))) return true;
	if (Span.Reference==TEXT("control_local")) return false;
	// Translation cannot rotate a reference, and its scale is independent of translation and rotation.
	if ((W.Component==TEXT("rotation") && Driver.Component==TEXT("position")) ||
		(W.Component==TEXT("scale") && Driver.Component!=TEXT("scale"))) return false;
	const FString Name=Driver.Control.Name.ToString();
	return Span.Reference==Name || Span.Reference==Driver.Target->Alias+TEXT("/")+Name ||
		(RelatedRig && W.Control!=Driver.Control && H->IsParentedTo(W.Control,Driver.Control)) ||
		(Mapped && H->IsParentedTo(Bone(W.DrivenBone),Bone(Driver.DrivenBone)));
}
FUeAgentMotionAxisPatch SlicePatch(const FUeAgentMotionAxisPatch& P,FFrameNumber First,FFrameNumber Last)
{
	FUeAgentMotionAxisPatch Slice;
	Slice.Target=P.Target; Slice.Control=P.Control; Slice.Section=P.Section; Slice.Component=P.Component; Slice.Axis=P.Axis;
	Slice.First=First; Slice.Last=Last;
	auto Copy=[&](const auto& Times,const auto& Values,auto& OutTimes,auto& OutValues)
	{
		const int32 Start=Algo::LowerBound(Times,First),End=Algo::UpperBound(Times,Last);
		if (End>Start) {OutTimes.Append(Times.GetData()+Start,End-Start); OutValues.Append(Values.GetData()+Start,End-Start);}
	};
	Copy(P.OriginalTimes,P.OriginalValues,Slice.OriginalTimes,Slice.OriginalValues);
	Copy(P.WrittenTimes,P.WrittenValues,Slice.WrittenTimes,Slice.WrittenValues);
	return Slice;
}
FString PatchPath(const TArray<FRigTarget>& Targets,const FUeAgentMotionAxisPatch& Patch)
{
	const auto* Target=Targets.FindByPredicate([&](const FRigTarget& Candidate){return Candidate.NativeId==Patch.Target;});
	if (!Target) return TEXT("/targets");
	return TEXT("/targets/")+Json::FJsonPointer::EscapePart(Target->Alias)+TEXT("/controls/")+
		Json::FJsonPointer::EscapePart(Patch.Control.ToString())+TEXT("/")+Patch.Component;
}
bool VerifyPatch(const TArray<FRigTarget>& Targets,const FUeAgentMotionAxisPatch& P,Contract::FDiagnostic& Error,bool bAllowOriginal=false,bool* IsGenerated=nullptr)
{
	UMovieSceneControlRigParameterSection* Section=nullptr;
	const auto* C=Axis(Targets,P,Section);
	TArray<FFrameNumber> Times; TArray<FMovieSceneFloatValue> Values;
	if (C) ReadKeys(*C,P.First,P.Last,Times,Values);
	const bool Matches=C && Times==P.WrittenTimes && Values==P.WrittenValues;
	if (IsGenerated) *IsGenerated=Matches;
	if (C && (Matches ||
		(bAllowOriginal && Times==P.OriginalTimes && Values==P.OriginalValues))) return true;
	FString Reason=TEXT("the original bound section or channel is unavailable");
	if (C)
	{
		int32 I=0;
		while (Times.IsValidIndex(I) && P.WrittenTimes.IsValidIndex(I) &&
			Times[I]==P.WrittenTimes[I] && Values[I]==P.WrittenValues[I]) ++I;
		const FString Expected=P.WrittenTimes.IsValidIndex(I) ? FString::FromInt(P.WrittenTimes[I].Value) : TEXT("end");
		const FString Observed=Times.IsValidIndex(I) ? FString::FromInt(Times[I].Value) : TEXT("end");
		Reason=FString::Printf(TEXT("first differing key %d: expected tick %s, observed tick %s (generated %d keys, observed %d)"),
			I,*Expected,*Observed,P.WrittenTimes.Num(),Times.Num());
		if (Expected==Observed) Reason+=TEXT(", native value, interpolation or tangent differs");
	}
	return Fail(Error,TEXT("animation_native_curve_changed"),FString::Printf(
		TEXT("%s.%s axis %d at ticks %d to %d: %s."),*P.Control.ToString(),*P.Component,P.Axis,P.First.Value,P.Last.Value,*Reason),PatchPath(Targets,P));
}
class FSolver
{
public:
	ULevelSequence& Sequence;
	const FObject& Source;
	TArray<FRigTarget> Targets;
	FObject Events;
	FEvaluation Eval;
	Contract::FDiagnostic& Error;
	FMotionRegistryView ModelRegistry;
	TArray<FWork> Work;
	TArray<FAnchor> Anchors;
	TMap<FString,FString> FollowReviews;
	FSeparationHints* SeparationHints=nullptr;
	TArray<Contract::FDiagnostic> FollowNotices;
	TArray<FUeAgentMotionAxisPatch> NewPatches;
	TMap<FString,FString> Versions;
	TMap<FMovieSceneFloatChannel*,FMovieSceneFloatChannel> Backup;
	bool Success=false;
	FSolver(ULevelSequence& S,const FObject& D,Contract::FDiagnostic& E) : Sequence(S),Source(D),Events(Object(D,TEXT("events"))),Eval(S,Targets),Error(E) { Discover(Sequence,Targets); }
	~FSolver() { if (!Success) for (auto& P:Backup) *P.Key=MoveTemp(P.Value); }
	void Touch(FMovieSceneFloatChannel& C,UMovieSceneControlRigParameterSection& Section)
	{
		if (!Backup.Contains(&C)) {Section.Modify(); Backup.Add(&C,C);}
	}
	FWork& Component(const FRigTarget& Target,FRigControlElement& Control,const FString& Part)
	{
		const FRigElementKey Key = Control.GetKey();
		if (auto* W=Work.FindByPredicate([&](const auto& V){return V.Target==&Target && V.Control==Key && V.Component==Part;})) return *W;
	auto& Added=Work.Add_GetRef({&Target,Key,Part});
	const auto* FK=Cast<UFKControlRig>(Target.Rig);
	if (FK && FK->GetApplyMode()==EControlRigFKRigExecuteMode::Replace)
		Added.DrivenBone=NativeFKBone(*FK,Key.Name);
	return Added;
	}
	bool Collect()
	{
		const auto R=Object(Source,TEXT("targets"));
		for (const auto& Target:Targets)
		{
			const auto T=Object(R,*Target.Alias);
			if (!T) continue;
			auto TargetRange=Range(Sequence,T,Events);
			for (const auto& C:Object(T,TEXT("controls"))->Values)
			{
				const FString& CFieldName = UaiJson::Name(C.Key);
				auto* Native=Target.Rig->FindControl(*C.Key);
				if (!Native) return Fail(Error,TEXT("animation_control_unresolved"),CFieldName,TEXT("/targets/")+Json::FJsonPointer::EscapePart(Target.Alias)+TEXT("/controls/")+Json::FJsonPointer::EscapePart(CFieldName));
				for (const auto& Part:C.Value->AsObject()->Values)
				{
					const FString& PartName = UaiJson::Name(Part.Key);
					auto& W=Component(Target,*Native,PartName); W.Models=Object(T,TEXT("model"));
					const FString Prefix=TEXT("/targets/")+Json::FJsonPointer::EscapePart(Target.Alias)+TEXT("/controls/")+Json::FJsonPointer::EscapePart(CFieldName)+TEXT("/")+PartName;
					for (const auto& Mode:Part.Value->AsObject()->Values)
						for (const auto& Named:Mode.Value->AsObject()->Values)
						{
							const FString& NamedName = UaiJson::Name(Named.Key);
							const auto Span=Named.Value->AsObject(); const auto Window=Range(Sequence,Span,Events,TargetRange);
							const FString Path=Prefix+TEXT("/")+UaiJson::Name(Mode.Key)+TEXT("/")+Json::FJsonPointer::EscapePart(NamedName);
							if (Mode.Key==TEXT("active"))
								for (const auto& Action:Object(Span,TEXT("actions"))->Values)
								{
									const FString& ActionName = UaiJson::Name(Action.Key);
									const auto A=Action.Value->AsObject();
									W.Spans.Add({Range(Sequence,A,Events,Window),UaiJson::Name(Mode.Key),ActionName,Text(A,TEXT("space"),TEXT("control_local")),Path+TEXT("/actions/")+Json::FJsonPointer::EscapePart(ActionName),A});
								}
							else W.Spans.Add({Window,UaiJson::Name(Mode.Key),NamedName,Text(Span,TEXT("source"),TEXT("control_local")),Path,Span});
						}
				}
			}
		}
		if (const auto Contacts=Object(Source,TEXT("contacts")))
			for (const auto& Pair:Contacts->Values)
			{
				const FString& PairName = UaiJson::Name(Pair.Key);
				const auto C=Pair.Value->AsObject(); const FString From=Text(C,TEXT("from"));
				bool Found=false;
				for (const auto& Target:Targets)
				{
					const FString Prefix=Target.Alias+TEXT("/");
					auto* Marker=Target.Rig->FindControl(*(From.StartsWith(Prefix) ? From.Mid(Prefix.Len()) : From));
					if (!Marker) continue;
					Found=true;
					for (const auto& L:C->GetArrayField(TEXT("lock")))
						Component(Target,*Marker,L->AsString()).Spans.Add({Range(Sequence,C,Events),TEXT("contact"),PairName,Text(C,TEXT("target")),TEXT("/contacts/")+Json::FJsonPointer::EscapePart(PairName),C});
				}
				if (!Found) return Fail(Error,TEXT("animation_contact_driver_unresolved"),TEXT("The contact source must resolve to a writable Rig marker."),TEXT("/contacts/")+Json::FJsonPointer::EscapePart(PairName)+TEXT("/from"));
			}
	// A constrained FK endpoint may use explicitly available upstream rotations.
	// The forward mapping is the stock Replace rule on the bound skeleton.
	for (auto& End:Work)
	{
		if (End.DrivenBone.IsNone() || (End.Component!=TEXT("position") && End.Component!=TEXT("rotation"))) continue;
		for (auto& Joint:Work)
		{
			if (Joint.Target!=End.Target || Joint.DrivenBone.IsNone() || Joint.DrivenBone==End.DrivenBone || Joint.Component!=TEXT("rotation")) continue;
			auto* H=Joint.Target->Rig->GetHierarchy();
			if (!H->IsParentedTo(FRigElementKey(End.DrivenBone,ERigElementType::Bone),FRigElementKey(Joint.DrivenBone,ERigElementType::Bone))) continue;
			for (const auto& Goal:End.Spans) if (Goal.Mode!=TEXT("follow") && Goal.Reference!=TEXT("control_local"))
				for (const auto& Free:Joint.Spans) if (Free.Mode==TEXT("follow"))
				{
					const FWindow Both{FMath::Max(Free.Window.First,Goal.Window.First),FMath::Min(Free.Window.Last,Goal.Window.Last)};
					if (Both.First<=Both.Last) {End.JointWindows.Add(Both);Joint.JointWindows.Add(Both);}
				}
		}
	}
	for (const auto& Target:Targets)
	{
		TSet<int32> Ticks;
		const double Step=FMath::Max(1.,Sequence.GetMovieScene()->GetTickResolution().AsDecimal()/(2.*Sequence.GetMovieScene()->GetDisplayRate().AsDecimal()));
		for (const auto& W:Work) if (W.Target==&Target && !W.JointWindows.IsEmpty())
			for (const FSpan& S:W.Spans)
			{
				const auto B=S.Window;
				Ticks.Add(B.First.Value);Ticks.Add(B.Last.Value);
				if ((B.Last-B.First).Value>1) {Ticks.Add(B.First.Value+1);Ticks.Add(B.Last.Value-1);}
				for (int64 K=1;K*Step<(B.Last-B.First).Value;++K) Ticks.Add(B.First.Value+FMath::RoundToInt(K*Step));
				const TArray<FValue>* Keys=nullptr;
				if(S.Intent->TryGetArrayField(TEXT("keys"),Keys))
					for(const auto& Key:*Keys)
					{
						FFrameNumber At;
						if(Time(Sequence,Key->AsObject()->TryGetField(TEXT("at")),Events,At)) Ticks.Add(At.Value);
					}
			}
		if (Ticks.IsEmpty()) continue;
		auto Sorted=Ticks.Array();Sorted.Sort();
		for (auto& W:Work) if (W.Target==&Target && !W.JointWindows.IsEmpty())
			for(int32 At:Sorted) if (W.JointWindows.ContainsByPredicate([At](const FWindow& R){return R.First.Value<=At && At<=R.Last.Value;})) W.ProjectionTicks.Add(At);
	}
	return true;
}
bool Bases(const FWork& W,const FSpan& Span,FFrameNumber T,FTransform& Ref,FTransform& Local)
	{
		Ref=Local=FTransform::Identity;
		if (Span.Reference==TEXT("control_local")) return true;
		FTransform Current;
		if (!Eval.Seek(T) || !Eval.Control(*W.Target,W.Control.Name,Current,Local))
			return Fail(Error,TEXT("animation_reference_not_evaluated"),FString::Printf(TEXT("Binding '%s', control '%s' has no evaluated editor-world pose at tick %d."),*W.Target->BindingName,*W.Control.Name.ToString(),T.Value),Span.Path);
		return Eval.Reference(Span.Reference,W.Target,Ref) ||
			Fail(Error,TEXT("animation_reference_not_evaluated"),FString::Printf(TEXT("Reference '%s' has no evaluated editor-world pose at tick %d."),*Span.Reference,T.Value),Span.Path);
	}
	// Both frames are sampled at the same native instant. A changing reference contributes
	// translation, angular transport of an offset, and rotation of the local velocity.
	bool Frames(const FWork& W,const FSpan& From,const FSpan& To,FFrameNumber Tick,FTransform& A,FTransform& B)
	{
		FTransform World,Local;
		if (!Eval.Seek(Tick) || !Eval.Control(*W.Target,W.Control.Name,World,Local))
			return Fail(Error,TEXT("animation_reference_not_evaluated"),FString::Printf(TEXT("Control '%s' has no evaluated basis at tick %d."),*W.Control.Name.ToString(),Tick.Value),To.Path);
		auto Resolve=[&](const FSpan& S,FTransform& Frame)
		{
			if (S.Reference==TEXT("control_local")) { Frame=Local; return true; }
			return Eval.Reference(S.Reference,W.Target,Frame) || Fail(Error,TEXT("animation_reference_not_evaluated"),
				FString::Printf(TEXT("Reference '%s' has no evaluated pose at tick %d."),*S.Reference,Tick.Value),S.Path);
		};
		return Resolve(From,A) && Resolve(To,B);
	}
	bool BoundaryVelocity(const FWork& W,const FSpan& From,const FSpan& To,FFrameNumber Tick,int32 ProbeStep,
		const FVector& Pose,const FVector& Velocity,FVector& InNewFrame)
	{
		if (From.Reference==To.Reference || (W.Component!=TEXT("position") && W.Component!=TEXT("rotation") && W.Component!=TEXT("scale")))
		{
			InNewFrame=Velocity;
			return true;
		}
		FTransform A0,B0,A1,B1;
		if (!Frames(W,From,To,Tick,A0,B0) || !Frames(W,From,To,Tick+ProbeStep,A1,B1)) return false;
		const double Dt=ProbeStep/Sequence.GetMovieScene()->GetTickResolution().AsDecimal();
		const FVector Start=Convert(W.Component,Pose,A0,B0);
		const FVector End=Convert(W.Component,Advance(W.Component,Pose,Velocity,Dt),A1,B1);
		InNewFrame=Delta(W.Component,Start,End)/Dt;
		return true;
	}
	bool Model(const FWork& W,const FSpan& Span,const FString& Role,const FObject& Request,FObject& Result)
	{
		const auto Choice=SelectMotionModel(Object(Span.Intent,TEXT("model")),W.Models,Role);
		auto M=Choice.Value && Choice.Value->Type==EJson::Object ? Choice.Value->AsObject() : Object(W.Models,*Role);
		const FString Id=Text(M,TEXT("id"),TEXT("theory"));
		const auto* Provider=ModelRegistry.Find(Id,Role,EMotionInput::Rig);
		if (!Provider) return Fail(Error,TEXT("animation_model_unavailable"),Id,Span.Path+TEXT("/model/")+Role);
		auto Scope=Object(Request,TEXT("scope")); Scope->SetStringField(TEXT("role"),Role);
		Request->SetObjectField(TEXT("params"),Object(M,TEXT("params")) ? Object(M,TEXT("params")) : MakeShared<FJsonObject>());
		Versions.Add(Id,Text(Provider->Description,TEXT("version")));
		if (SolveMotion(*Provider,Role,Request,Result,Error)) return true;
		Error.PropertyPath=Span.Path+(Error.PropertyPath.IsEmpty() ? FString() : TEXT("/")+Error.PropertyPath.Replace(TEXT("."),TEXT("/")));
		Error.Source.SourceFile=File;
		Error.Source.JsonPath=Error.PropertyPath;
		return false;
	}
bool SolveSpan(FWork& W,const FSpan& Span,const FTrack& T,const TMap<int32,FVector>& Previous,
		const FVector& Incoming,const FVector& Outgoing,bool JoinedStart,bool JoinedEnd,TMap<int32,FVector>& Values)
	{
		const auto Window=Span.Window;
		const int32 N=T.Component.Axes.Num();
		const auto* Scene=Sequence.GetMovieScene();
		const double Rate=Scene->GetTickResolution().AsDecimal(),Display=Scene->GetDisplayRate().AsDecimal();
		TArray<int32> Times{Window.First.Value,Window.Last.Value};
		const FWindow Output=Span.Output();
		const double HalfStep=FMath::Max(1.,Rate/(2.*Display));
		for (int64 I=1; I*HalfStep<Window.Last.Value-static_cast<double>(Window.First.Value); ++I)
			Times.Add(Window.First.Value+FMath::RoundToInt(I*HalfStep));
		if (!W.ProjectionTicks.IsEmpty())
		{
			TSet<int32> Merged;Merged.Append(Times);
			for(int32 At:W.ProjectionTicks) if(At>=Output.First.Value && At<=Output.Last.Value) Merged.Add(At);
			Times=Merged.Array();
		}
		if (Output.First>Window.First) {Times.AddUnique(Output.First.Value);Times.AddUnique(Output.First.Value+1);}
		if (Output.Last<Window.Last) {Times.AddUnique(Output.Last.Value);Times.AddUnique(Output.Last.Value-1);}
		if (Window.Last.Value-Window.First.Value>1)
		{
			// Linear native channels reproduce the one-sided boundary velocity at tick precision.
			// The relative velocity is constrained inside a contact even without
			// an adjacent authored action on the other side of that boundary.
			if (JoinedStart || Span.Mode==TEXT("contact")) Times.AddUnique(Window.First.Value+1);
			if (JoinedEnd || Span.Mode==TEXT("contact")) Times.AddUnique(Window.Last.Value-1);
		}
		TArray<FValue> Knots;
		TMap<int32,int32> LockedKeys;
		double Distance=0.;
		if (Span.Mode==TEXT("active"))
		{
			const auto& K=Span.Intent->GetArrayField(TEXT("keys"));
			for (int32 I=0;I<K.Num();++I)
			{
				auto P=MakeShared<FJsonObject>(*K[I]->AsObject()); FFrameNumber Locked;
				if (I==0 || I==K.Num()-1 || Time(Sequence,P->TryGetField(TEXT("at")),Events,Locked))
				{
					if (I==0) Locked=Window.First;
					if (I==K.Num()-1) Locked=Window.Last;
					P->SetNumberField(TEXT("tick"),Locked.Value); Times.AddUnique(Locked.Value);
					LockedKeys.Add(Locked.Value,I);
				}
				Knots.Add(MakeShared<FJsonValueObject>(P));
				if (I) Distance+=Delta(W.Component,Vector(K[I-1]->AsObject()->TryGetField(TEXT("value"))),Vector(P->TryGetField(TEXT("value")))).Size();
			}
		}
		const auto Stiff=Object(Span.Intent,TEXT("stiffness")); const TArray<FValue>* Segments=nullptr;
		if (Stiff && Stiff->TryGetArrayField(TEXT("segments"),Segments))
			for (const auto& S:*Segments) {auto R=Range(Sequence,S->AsObject(),Events); Times.AddUnique(R.First.Value); Times.AddUnique(R.Last.Value);}
		Times.Sort();
		auto Scope=MakeShared<FJsonObject>(); TArray<FValue> Ticks;
		for (auto Tick:Times) Ticks.Add(MakeShared<FJsonValueNumber>(Tick));
		Scope->SetArrayField(TEXT("ticks"),Ticks); Scope->SetNumberField(TEXT("first"),Window.First.Value); Scope->SetNumberField(TEXT("last"),Window.Last.Value);
		Scope->SetNumberField(TEXT("tick_rate"),Rate); Scope->SetNumberField(TEXT("display_rate"),Display);
		Scope->SetStringField(TEXT("component"),W.Component); Scope->SetNumberField(TEXT("axes"),N); Scope->SetStringField(TEXT("target"),W.Target->Alias);
		Scope->SetStringField(TEXT("control"),W.Control.Name.ToString()); Scope->SetStringField(TEXT("space"),Span.Reference);
		auto Request=MakeShared<FJsonObject>(), Intent=MakeShared<FJsonObject>(*Span.Intent),Boundary=MakeShared<FJsonObject>(),Rig=MakeShared<FJsonObject>();
		Request->SetObjectField(TEXT("scope"),Scope); Request->SetObjectField(TEXT("intent"),Intent); Request->SetObjectField(TEXT("boundary"),Boundary);
		Rig->SetStringField(TEXT("class"),W.Target->Rig->GetClass()->GetPathName());
		if (const FName Bone=NativeFKBone(*W.Target->Rig,W.Control.Name); !Bone.IsNone())
			Rig->SetStringField(TEXT("driven_bone"),Bone.ToString());
		auto* Hierarchy=W.Target->Rig->GetHierarchy(); TArray<FValue> Bones;
		for (const auto* Bone:Hierarchy->GetBones()) {auto B=MakeShared<FJsonObject>(); B->SetStringField(TEXT("name"),Bone->GetName()); B->SetStringField(TEXT("parent"),Hierarchy->GetFirstParent(Bone->GetKey()).Name.ToString()); Bones.Add(MakeShared<FJsonValueObject>(B));}
		Rig->SetArrayField(TEXT("bones"),Bones); Rig->SetStringField(TEXT("parent"),Hierarchy->GetFirstParent(W.Control).Name.ToString());
		const FRigControlElement* Control = Hierarchy->Find<FRigControlElement>(W.Control);
		if (!Control) return Fail(Error,TEXT("animation_control_unresolved"),W.Control.Name.ToString(),Span.Path);
		// Sequencer may reconstruct the Rig hierarchy when seeking. Keep its identity and copy the settings used below.
		const ERigControlType ControlType = Control->Settings.ControlType;
		const ERigControlAxis PrimaryAxis = Control->Settings.PrimaryAxis;
		const auto Constraints=ControlLimits(*Control,W.Component,N);
		Request->SetObjectField(TEXT("rig"),Rig); Request->SetObjectField(TEXT("constraints"),Constraints);
		const auto& Limits=Constraints->GetArrayField(TEXT("input_axes"));
		FTransform Ref,Local; if (!Bases(W,Span,Window.First,Ref,Local)) return false;
		const FVector Start=Previous.Contains(Window.First.Value) ? Previous[Window.First.Value] : ValueAt(T,Window.First);
		const FVector StartRef=Convert(W.Component,Start,Local,Ref);
		if (JoinedStart && Span.Mode!=TEXT("follow"))
		{
			const FVector Required=Span.Mode==TEXT("contact") ? ContactOffset(Span,W.Component,StartRef) :
				Vector(Knots[0]->AsObject()->TryGetField(TEXT("value")));
			const bool WorldDistance=W.Component==TEXT("position") && Span.Reference!=TEXT("control_local");
			const FVector Observed=WorldDistance ? Ref.TransformPosition(StartRef) : StartRef;
			const FVector Wanted=WorldDistance ? Ref.TransformPosition(Required) : Required;
			const double Difference=Delta(W.Component,Observed,Wanted).Size();
			if (Difference>1.e-3)
			{
				const FString Path=Span.Mode==TEXT("contact") ? Span.Path : Span.Path+TEXT("/keys/0/value");
				Fail(Error,TEXT("animation_boundary_pose_conflict"),FString::Printf(
					TEXT("Both drivers constrain '%s.%s' at tick %d in '%s'. The incoming endpoint is %s and this driver requires %s (difference %.6g)."),
					*W.Control.Name.ToString(),*W.Component,Window.First.Value,WorldDistance ? TEXT("world") : *Span.Reference,*Observed.ToString(),*Wanted.ToString(),Difference),Path);
				Error.Verification=ConstraintEvidence(TEXT("candidate_violation"),W.Control.Name.ToString(),WorldDistance ? TEXT("world") : Span.Reference,
					Window.First,Window.First,W.Component==TEXT("position") ? TEXT("cm") : W.Component==TEXT("rotation") ? TEXT("degrees") : TEXT("units"),Array(Wanted,N),Array(Observed,N));
				return false;
			}
		}
		Boundary->SetField(TEXT("start_value"),Array(StartRef,N));
		Boundary->SetField(TEXT("start_velocity"),Array(Incoming,N)); Boundary->SetField(TEXT("end_velocity"),Array(Outgoing,N));
		FObject Result;
		if (Span.Mode==TEXT("active"))
		{
			Intent->SetArrayField(TEXT("knots"),Knots); Intent->SetNumberField(TEXT("distance"),Distance);
			const auto PathModel=Object(Span.Intent,TEXT("model"));
			const auto Override=Object(PathModel,TEXT("path"));
			Intent->SetBoolField(TEXT("theory_geometry"),Text(Override ? Override : Object(W.Models,TEXT("path")),TEXT("id"),TEXT("theory"))==TEXT("theory"));
			FObject Timing;
			if (!Model(W,Span,TEXT("timing"),Request,Timing)) return false;
			if (Intent->GetBoolField(TEXT("theory_geometry")) && Knots.Num()!=LockedKeys.Num())
			{
				const int32 OriginalCount=Times.Num();
				int32 FailedKnot=INDEX_NONE;
				if (!PlanTheoryPassages(Knots,Timing,W.Component==TEXT("rotation"),Times,LockedKeys,FailedKnot))
					return Fail(Error,TEXT("animation_waypoint_time_unrepresentable"),TEXT("There are insufficient native ticks between the locked poses to visit every requested waypoint."),
						Span.Path+FString::Printf(TEXT("/keys/%d"),FailedKnot));
				if (OriginalCount!=Times.Num())
				{
					Ticks.Reset();
					for (auto Tick:Times) Ticks.Add(MakeShared<FJsonValueNumber>(Tick));
					Scope->SetArrayField(TEXT("ticks"),Ticks);
					if (!Model(W,Span,TEXT("timing"),Request,Timing)) return false;
				}
			}
			Intent->SetArrayField(TEXT("progress"),Timing->GetArrayField(TEXT("samples")));
			for (const auto* RateField:{TEXT("initial_progress_rate"),TEXT("final_progress_rate")})
				if (auto V=Timing->TryGetField(RateField)) Intent->SetField(RateField,V);
			if (!Model(W,Span,TEXT("path"),Request,Result)) return false;
		}
		else if (Span.Mode==TEXT("follow"))
		{
			TArray<FValue> Rests,Stiffness;
			const auto NativeRest=W.Target->Rig->GetHierarchy()->GetControlValue(W.Control,ERigControlValueType::Initial);
			const auto RestTransform=NativeRest.GetAsTransform(ControlType,PrimaryAxis);
			FVector Rest=W.Component==TEXT("rotation") ? RestTransform.GetRotation().Euler() : W.Component==TEXT("scale") ? RestTransform.GetScale3D() : RestTransform.GetLocation();
			if (N==1) Rest.X=NativeRest.Get<float>();
			Rest=Convert(W.Component,Rest,Local,Ref);
			if (auto V=Span.Intent->TryGetField(TEXT("rest"))) Rest=Vector(V);
			for (auto Tick:Times)
			{
				double K=.35;
				if (Stiff) Stiff->TryGetNumberField(TEXT("value"),K);
				if (Segments) for (const auto& S:*Segments) {const auto R=Range(Sequence,S->AsObject(),Events); if (Tick>=R.First.Value && Tick<R.Last.Value) K=S->AsObject()->GetNumberField(TEXT("value"));}
				FVector Goal=Rest;
				if(Span.Reference==TEXT("control_local"))
					for (int32 I=0;I<N;++I) {double L,U;auto A=Limits[I]->AsObject(); if (A->TryGetNumberField(TEXT("min"),L) && A->TryGetNumberField(TEXT("max"),U) && U>L) Goal[I]=FMath::Lerp(Goal[I],FMath::Clamp(Goal[I],L+.1*(U-L),U-.1*(U-L)),K);}
				Rests.Add(Array(Goal,N)); Stiffness.Add(MakeShared<FJsonValueNumber>(K));
			}
			Intent->SetArrayField(TEXT("rest_samples"),Rests); Intent->SetArrayField(TEXT("stiffness_samples"),Stiffness);
			if (!Model(W,Span,TEXT("follow"),Request,Result)) return false;
		}
		const FVector Offset=Span.Mode==TEXT("contact") ? ContactOffset(Span,W.Component,StartRef) : FVector::ZeroVector;
		for (int32 I=0; I<Times.Num();++I)
		{
			const auto Tick=FFrameNumber(Times[I]);
			if (Tick<Output.First || Tick>Output.Last) continue;
			if (!Bases(W,Span,Tick,Ref,Local)) return false;
			FVector V=Result ? Vector(Result->GetArrayField(TEXT("samples"))[I]->AsObject()->TryGetField(TEXT("value"))) : Offset;
			const bool Shared=W.JointWindows.ContainsByPredicate([Tick](const FWindow& B){return B.First<=Tick && Tick<=B.Last;});
			const bool PhysicalGoal=Shared && Span.Mode!=TEXT("follow") && Span.Reference!=TEXT("control_local");
			if (PhysicalGoal) W.WorldGoals.Add(Tick.Value,Convert(W.Component,V,Ref,FTransform::Identity));
			else if (Shared && Span.Mode==TEXT("follow") && W.Component==TEXT("rotation"))
				W.MovableJoints.Add(Tick.Value,Intent->GetArrayField(TEXT("stiffness_samples"))[I]->AsNumber());
			V=Convert(W.Component,V,Ref,Local);
			const auto* LockedKey=LockedKeys.Find(Tick.Value);
			for (int32 A=0; A<N;++A)
			{
				double L,U; const auto Limit=Limits[A]->AsObject(); double B=V[A];
				if (Limit->TryGetNumberField(TEXT("min"),L)) B=FMath::Max(B,L);
				if (Limit->TryGetNumberField(TEXT("max"),U)) B=FMath::Min(B,U);
				if (!PhysicalGoal && !FMath::IsNearlyEqual(V[A],B,1.e-4) && (Span.Mode==TEXT("contact") || LockedKey))
				{
					const FString Path=LockedKey ? Span.Path+FString::Printf(TEXT("/keys/%d/value"),*LockedKey) : Span.Path;
					Fail(Error,TEXT("animation_locked_input_limit"),FString::Printf(TEXT("Control %s axis %d requests %.6g. The native control input limit gives %.6g at tick %d."),*W.Control.Name.ToString(),A,V[A],B,Tick.Value),Path);
					Error.Verification=ConstraintEvidence(LockedKey && Span.Reference==TEXT("control_local") ? TEXT("proven_input_conflict") : TEXT("candidate_violation"),
						W.Control.Name.ToString(),TEXT("control_local"),Tick,Tick,W.Component==TEXT("rotation") ? TEXT("degrees") : W.Component==TEXT("position") ? TEXT("cm") : TEXT("units"),
						MakeShared<FJsonValueObject>(Limit),MakeShared<FJsonValueNumber>(V[A]));
					return false;
				}
				V[A]=B;
			}
			Values.Add(Tick.Value,V);
		}
		return true;
	}
	bool ApplyWork(FWork& W)
	{
		W.Spans.Sort([](const auto& A,const auto& B){return A.Window.First<B.Window.First;});
		TMap<int32,FVector> All;
		TArray<FWindow> Windows;
		FVector Outgoing=FVector::ZeroVector;
		for (int32 I=0; I<W.Spans.Num();++I)
		{
			const auto& S=W.Spans[I];
		const FWindow Window=S.Output();
			if (I && W.Spans[I-1].Window.Last>S.Window.First) return Fail(Error,TEXT("animation_driver_overlap"),TEXT("Two drivers request the same bound component over this interval."),S.Path);
			const auto T=Track(W,S.Window.First);
			if (!T.Section || Track(W,S.Window.Last).Section!=T.Section) return Fail(Error,TEXT("animation_section_unresolved"),TEXT("This interval needs one active native control section."),S.Path);
			const double Rate=Sequence.GetMovieScene()->GetTickResolution().AsDecimal();
			const int32 Step=FMath::Max(1,FMath::RoundToInt(Rate/(2.*Sequence.GetMovieScene()->GetDisplayRate().AsDecimal())));
			const bool Adjacent=I && Window.First==S.Window.First && W.Spans[I-1].Output().Last==S.Window.First;
		const auto* KeptStart=W.KeptBefore.Find(S.Window.First.Value);
		const auto* KeptEnd=W.KeptAfter.Find(S.Window.Last.Value);
			FVector Incoming=FVector::ZeroVector;
		if (KeptStart)
		{
			FSpan Native; Native.Reference=TEXT("control_local"); Native.Path=S.Path;
			All.Add(S.Window.First.Value,KeptStart->At);
			if (!BoundaryVelocity(W,Native,S,S.Window.First,-1,KeptStart->At,Delta(W.Component,KeptStart->Neighbor,KeptStart->At)*Rate,Incoming)) return false;
		}
		else if (Adjacent && W.Spans[I-1].Mode!=TEXT("follow"))
			{
				const auto& Prior=W.Spans[I-1];
				const FVector LocalPose=All.FindChecked(S.Window.First.Value);
				FTransform Ref,Local;
				if (!Bases(W,Prior,S.Window.First,Ref,Local)) return false;
				if (!BoundaryVelocity(W,Prior,S,S.Window.First,-1,Convert(W.Component,LocalPose,Local,Ref),Outgoing,Incoming)) return false;
			}
			else if (S.Mode==TEXT("follow") || Adjacent)
			{
				const int32 T0=S.Window.First.Value;
				const FVector P0=All.Contains(T0) ? All[T0] : ValueAt(T,T0);
				int32 Before=T0-Step;
				if (Adjacent)
				{
					Before=W.Spans[I-1].Window.First.Value;
					for (const auto& Sample:All) if (Sample.Key<T0 && Sample.Key>Before) Before=Sample.Key;
				}
				const FVector P1=All.Contains(Before) ? All[Before] : ValueAt(T,Before);
				FTransform R0,L0,R1,L1;
				if (!Bases(W,S,T0,R0,L0) || !Bases(W,S,Before,R1,L1)) return false;
				Incoming=Delta(W.Component,Convert(W.Component,P1,L1,R1),Convert(W.Component,P0,L0,R0))*Rate/(T0-Before);
			}
			Outgoing=FVector::ZeroVector;
			if (S.Mode==TEXT("active"))
			{
				const auto H=S.Intent->TryGetField(TEXT("handoff"));
				const auto& K=S.Intent->GetArrayField(TEXT("keys"));
				if (H && H->Type==EJson::Object) Outgoing=Vector(H->AsObject()->TryGetField(TEXT("velocity")));
				else if ((H && H->AsString()==TEXT("carry")) || (!H && I+1<W.Spans.Num() && W.Spans[I+1].Window.First==S.Window.Last && W.Spans[I+1].Mode==TEXT("active")))
					Outgoing=Delta(W.Component,Vector(K[K.Num()-2]->AsObject()->TryGetField(TEXT("value"))),Vector(K.Last()->AsObject()->TryGetField(TEXT("value"))))*Rate/(S.Window.Last-S.Window.First).Value;
				if (I+1<W.Spans.Num() && W.Spans[I+1].Window.First==S.Window.Last && W.Spans[I+1].Mode==TEXT("contact"))
				{
					const auto& Contact=W.Spans[I+1];
					if (Text(Contact.Intent,TEXT("arrival"),TEXT("match"))==TEXT("match"))
					{
						FVector Arrival=Vector(K.Last()->AsObject()->TryGetField(TEXT("value")));
						if (S.Reference!=Contact.Reference)
						{
							FTransform A,B;
							if (!Frames(W,S,Contact,S.Window.Last,A,B)) return false;
							Arrival=Convert(W.Component,Arrival,A,B);
						}
						if (!BoundaryVelocity(W,Contact,S,S.Window.Last,1,ContactOffset(Contact,W.Component,Arrival),FVector::ZeroVector,Outgoing)) return false;
					}
				}
			}
		if (KeptEnd)
		{
			FSpan Native; Native.Reference=TEXT("control_local"); Native.Path=S.Path;
			if (!BoundaryVelocity(W,Native,S,S.Window.Last,1,KeptEnd->At,Delta(W.Component,KeptEnd->At,KeptEnd->Neighbor)*Rate,Outgoing)) return false;
		}
		const bool JoinedEnd=KeptEnd || (I+1<W.Spans.Num() && W.Spans[I+1].Window.First==S.Window.Last);
		if (!SolveSpan(W,S,T,All,Incoming,Outgoing,Adjacent || KeptStart,JoinedEnd,All)) return false;
		if (KeptEnd)
		{
			FVector Candidate=All.FindChecked(S.Window.Last.Value),Wanted=KeptEnd->At;
			const bool WorldPosition=W.Component==TEXT("position");
			if (WorldPosition)
			{
				FTransform Reference,Local;
				if (!Bases(W,S,S.Window.Last,Reference,Local)) return false;
				Candidate=Local.TransformPosition(Candidate);
				Wanted=Local.TransformPosition(Wanted);
			}
			if (Delta(W.Component,Candidate,Wanted).Size()>1.e-3)
			{
				Fail(Error,TEXT("animation_boundary_pose_conflict"),FString::Printf(
					TEXT("The candidate endpoint of '%s.%s' differs from its retained native neighbour at tick %d."),
					*W.Control.Name.ToString(),*W.Component,S.Window.Last.Value),S.Path);
				Error.Verification=ConstraintEvidence(TEXT("candidate_violation"),W.Control.Name.ToString(),
					WorldPosition ? TEXT("world") : TEXT("control_local"),S.Window.Last,S.Window.Last,
					WorldPosition ? TEXT("cm") : W.Component==TEXT("rotation") ? TEXT("degrees") : TEXT("units"),
					Array(Wanted,T.Component.Axes.Num()),Array(Candidate,T.Component.Axes.Num()));
				return false;
			}
		}
		// The default path sheds a changed boundary derivative at the next locked pose.
		// On the preserved side keep the measured one-tick slope and the native key.
		for (int32 Side:{-1,1})
		{
			const bool Left=Side<0;
			const FFrameNumber Tick=Left ? Window.First : Window.Last;
			if (Tick==(Left ? S.Window.First : S.Window.Last)) continue;
			const auto* Kept=(Left ? W.KeptBefore : W.KeptAfter).Find(Tick.Value);
			if (!Kept) continue;
			const FVector Candidate=All.FindChecked(Tick.Value);
			FVector Measured=Kept->At,Proposed=Candidate;
			if(W.Component==TEXT("position"))
			{
				FTransform Ref,Local;
				if (!Bases(W,S,Tick,Ref,Local)) return false;
				Measured=Local.TransformPosition(Measured);Proposed=Local.TransformPosition(Proposed);
			}
			if (Delta(W.Component,Measured,Proposed).Size()>1.e-3)
			{
				Fail(Error,TEXT("animation_locked_native_pose_changed"),TEXT("The retained native pose does not reproduce the unchanged interior locked key."),S.Path);
				Error.Verification=ConstraintEvidence(TEXT("candidate_violation"),W.Control.Name.ToString(),
					W.Component==TEXT("position") ? TEXT("world") : TEXT("control_local"),Tick,Tick,
					W.Component==TEXT("position") ? TEXT("cm") : W.Component==TEXT("rotation") ? TEXT("degrees") : TEXT("units"),
					Array(Proposed,T.Component.Axes.Num()),Array(Measured,T.Component.Axes.Num()));
				return false;
			}
			All.Add(Tick.Value,Kept->At);
			if((Window.Last-Window.First).Value>1)
			{
				const FVector Toward=Delta(W.Component,Kept->At,Kept->Neighbor);
				All.Add(Tick.Value-Side,Advance(W.Component,Kept->At,-Toward,1.));
			}
		}
		if (!Windows.IsEmpty() && Windows.Last().Last==Window.First) Windows.Last().Last=Window.Last;
		else Windows.Add(Window);
		}
		TArray<int32> Ticks; All.GetKeys(Ticks); Ticks.Sort();
		for (auto Window:Windows)
		{
			const auto T=Track(W,Window.First);
			for (int32 A=0;A<T.Component.Axes.Num();++A)
			{
				auto& C=*T.Component.Axes[A]; Touch(C,*T.Section);
				FUeAgentMotionAxisPatch P; P.Control=W.Control.Name; P.Component=W.Component; P.Target=W.Target->NativeId; P.Axis=A; P.Section=T.Section->GetFName();
				P.LocalSolveKey=W.LocalSolveKeys.FindRef(Window.First.Value);
				P.First=Window.First; P.Last=Window.Last;
				// Preserve the immediate outside samples when the new endpoint changes an interpolation segment.
			const auto* Before=W.KeptBefore.Find(P.First.Value);
			const auto* After=W.KeptAfter.Find(P.Last.Value);
			if (P.First.Value>MIN_int32 && !All.Contains(P.First.Value-1) && !(Before && Before->bInteriorLock))
			{
				float Guard=0.;
				const auto* Saved=W.GapGuards.Find(P.First.Value-1);
				if (Before || (Saved ? (*Saved)[A].IsSet() : C.Evaluate(P.First-1,Guard)))
				{
					--P.First.Value;
					P.WrittenTimes.Add(P.First);P.WrittenValues.Add(Saved && (*Saved)[A].IsSet() ? (*Saved)[A].GetValue() : FMovieSceneFloatValue(Before ? Before->Neighbor[A] : Guard));
				}
			}
				const int32 Begin=Algo::LowerBound(Ticks,Window.First.Value),End=Algo::UpperBound(Ticks,Window.Last.Value);
				for (int32 Index=Begin;Index<End;++Index)
				{
					const int32 Tick=Ticks[Index];
					const float Value=static_cast<float>(All[Tick][A]);
					// Both ends of a constant run preserve its complete linear native function.
					if (Index>Begin && Index+1<End && static_cast<float>(All[Ticks[Index-1]][A])==Value &&
						static_cast<float>(All[Ticks[Index+1]][A])==Value) continue;
					FMovieSceneFloatValue V(Value); V.InterpMode=RCIM_Linear;
				if (Tick==Window.Last.Value && After && After->bInteriorLock && After->Keys[A].IsSet())
					V=After->Keys[A].GetValue();
				if (Tick==Window.First.Value && Before && Before->bInteriorLock && Before->Keys[A].IsSet())
				{
					// The incoming tangent belongs to the unchanged previous native segment.
					// Keep its mode, weights and tangents. The solved one-tick key sets the new exit.
					V=Before->Keys[A].GetValue();
				}
					P.WrittenTimes.Add(Tick); P.WrittenValues.Add(V);
				}
			if (P.Last.Value<MAX_int32 && !All.Contains(P.Last.Value+1) && !(After && After->bInteriorLock))
			{
				float Guard=0.;
				const auto* Saved=W.GapGuards.Find(P.Last.Value+1);
				if (After || (Saved ? (*Saved)[A].IsSet() : C.Evaluate(P.Last+1,Guard)))
				{
					++P.Last.Value;
					P.WrittenTimes.Add(P.Last);P.WrittenValues.Add(Saved && (*Saved)[A].IsSet() ? (*Saved)[A].GetValue() : FMovieSceneFloatValue(After ? After->Neighbor[A] : Guard));
				}
			}
				ReadKeys(C,P.First,P.Last,P.OriginalTimes,P.OriginalValues);
				Replace(C,P.First,P.Last,P.WrittenTimes,P.WrittenValues); NewPatches.Add(MoveTemp(P));
			}
			T.Section->MarkAsChanged();
			Eval.InvalidatePose();
		}
		return true;
	}
bool CheckMixedWindow(const TArray<FRigTarget>& Before,const FUeAgentMotionAxisPatch& P)
{
	UMovieSceneControlRigParameterSection* Section=nullptr;
	const auto* Prior=Axis(Before,P,Section);
	const auto* Current=Axis(Targets,P,Section);
	TArray<FFrameNumber> PriorTimes,CurrentTimes;
	TArray<FMovieSceneFloatValue> PriorValues,CurrentValues;
	if (Prior) ReadKeys(*Prior,P.First,P.Last,PriorTimes,PriorValues);
	if (Current) ReadKeys(*Current,P.First,P.Last,CurrentTimes,CurrentValues);
	if (Current && PriorTimes==CurrentTimes && PriorValues==CurrentValues) return true;
	return Fail(Error,TEXT("animation_native_intent_overlap"),FString::Printf(
		TEXT("The MovieScene edit and animation both change %s.%s axis %d at ticks %d to %d."),
		*P.Control.ToString(),*P.Component,P.Axis,P.First.Value,P.Last.Value),PatchPath(Targets,P));
}
bool CheckMixedInputs(ULevelSequence& BeforeMovieSceneEdit,const UUeAgentSequenceAnimationData& Data)
{
	TArray<FRigTarget> Before;
	Discover(BeforeMovieSceneEdit,Before);
	// Restoring a prior window also writes it, even if it disappears from the new source.
	for (const auto& P:Data.Generated) if (!CheckMixedWindow(Before,P)) return false;
	for (const auto& W:Work) for (const auto& Span:W.Spans)
	{
		const auto T=Track(W,Span.Window.First);
		if (!T.Section) continue; // SolveSpan reports the missing section at its authored location.
		FUeAgentMotionAxisPatch P;
		P.Target=W.Target->NativeId; P.Section=T.Section->GetFName(); P.Control=W.Control.Name; P.Component=W.Component;
		for (int32 A=0; A<T.Component.Axes.Num(); ++A)
		{
			P.Axis=A; P.First=Span.Window.First; P.Last=Span.Window.Last;
			float Guard;
			if (P.First.Value>MIN_int32 && T.Component.Axes[A]->Evaluate(P.First-1,Guard)) --P.First.Value;
			if (P.Last.Value<MAX_int32 && T.Component.Axes[A]->Evaluate(P.Last+1,Guard)) ++P.Last.Value;
			if (!CheckMixedWindow(Before,P)) return false;
		}
	}
	return true;
}
// A connected set of control-local theory actions has explicit endpoints. Its output
// does not depend on the world, a retained base pose or other controls. Preserve
// its native keys only when all axes still match the exact generated record.
FString LocalInputKey(const FWork& W,int32 First,int32 Last,const FTrack& TrackAtStart)
{
	const auto* Control=W.Target->Rig->FindControl(W.Control.Name);
	if (!Control || !TrackAtStart.Section) return {};
	const auto* Scene=Sequence.GetMovieScene();
	auto Inputs=MakeShared<FJsonObject>();
	Inputs->SetStringField(TEXT("model_version"),Text(ModelDescription(TEXT("theory"),TEXT("path")),TEXT("version")));
	Inputs->SetStringField(TEXT("component"),W.Component);
	Inputs->SetNumberField(TEXT("tick_numerator"),Scene->GetTickResolution().Numerator);
	Inputs->SetNumberField(TEXT("tick_denominator"),Scene->GetTickResolution().Denominator);
	Inputs->SetNumberField(TEXT("display_numerator"),Scene->GetDisplayRate().Numerator);
	Inputs->SetNumberField(TEXT("display_denominator"),Scene->GetDisplayRate().Denominator);
	Inputs->SetObjectField(TEXT("limits"),ControlLimits(*Control,W.Component,TrackAtStart.Component.Axes.Num()));
	TArray<FValue> Spans;
	for (int32 I=First;I<=Last;++I)
	{
		const FSpan& S=W.Spans[I];
		if (S.WriteRange.IsSet() || S.Reference!=TEXT("control_local") || S.Mode!=TEXT("active") || Track(W,S.Window.First).Section!=TrackAtStart.Section ||
			Track(W,S.Window.Last).Section!=TrackAtStart.Section) return {};
		for (auto* Role:{TEXT("timing"),TEXT("path")})
		{
			auto M=Object(Object(S.Intent,TEXT("model")),Role);
			if (!M) M=Object(W.Models,Role);
			if (Text(M,TEXT("id"),TEXT("theory"))!=TEXT("theory")) return {};
		}
		auto Item=MakeShared<FJsonObject>();
		Item->SetNumberField(TEXT("first"),S.Window.First.Value); Item->SetNumberField(TEXT("last"),S.Window.Last.Value);
		Item->SetObjectField(TEXT("intent"),S.Intent);
		TArray<FValue> Locked;
		for (const auto& K:S.Intent->GetArrayField(TEXT("keys")))
		{
			FFrameNumber Tick;
			if (Time(Sequence,K->AsObject()->TryGetField(TEXT("at")),Events,Tick)) Locked.Add(MakeShared<FJsonValueNumber>(Tick.Value));
		}
		Item->SetArrayField(TEXT("resolved_times"),Locked);
		Spans.Add(MakeShared<FJsonValueObject>(Item));
	}
	Inputs->SetArrayField(TEXT("actions"),Spans);
	TArray<uint8> Encoded;
	Contract::FDiagnostic EncodingError;
	if (!Contract::Json::TryCanonicalUtf8(Inputs,Encoded,EncodingError)) return {};
	FSHAHash Digest; FSHA1::HashBuffer(Encoded.GetData(),Encoded.Num(),Digest.Hash);
	return Digest.ToString();
}
void RetainLocalWindows(const UUeAgentSequenceAnimationData& Data,const TSet<int32>& Generated,TSet<int32>& Retained)
{
	for (auto& W:Work)
	{
		W.Spans.Sort([](const FSpan& A,const FSpan& B){return A.Window.First<B.Window.First;});
		TArray<FSpan> Pending;
		for (int32 I=0;I<W.Spans.Num();)
		{
			int32 J=I;
			while (J+1<W.Spans.Num() && W.Spans[J].Window.Last>=W.Spans[J+1].Window.First) ++J;
			const auto T=Track(W,W.Spans[I].Window.First);
			const FString Key=LocalInputKey(W,I,J,T);
			TSet<int32> Axes,Matches;
			if (!Key.IsEmpty())
			{
				W.LocalSolveKeys.Add(W.Spans[I].Window.First.Value,Key);
				for (int32 P:Generated)
				{
					const auto& Patch=Data.Generated[P];
					if (Patch.Target!=W.Target->NativeId || Patch.Section!=T.Section->GetFName() || Patch.Control!=W.Control.Name ||
						Patch.Component!=W.Component || Patch.LocalSolveKey!=Key || !T.Component.Axes.IsValidIndex(Patch.Axis)) continue;
					Matches.Add(P); Axes.Add(Patch.Axis);
				}
			}
			if (!Key.IsEmpty() && Matches.Num()==T.Component.Axes.Num() && Axes.Num()==Matches.Num())
			{
				Retained.Append(Matches);
				Versions.Add(TEXT("theory"),Text(ModelDescription(TEXT("theory"),TEXT("path")),TEXT("version")));
			}
			else for (int32 K=I;K<=J;++K) Pending.Add(MoveTemp(W.Spans[K]));
			I=J+1;
		}
		W.Spans=MoveTemp(Pending);
	}
}
// A source-only edit starts with the exact persisted driver intents and native keys.
// Retain their untouched ranges. Explicit MovieScene edits take the mixed native path.
bool HasLocalTheory(const FWork& W,const FSpan& S) const
{
	if (S.Mode!=TEXT("active") || S.Intent->HasField(TEXT("timing"))) return false;
	for (const TCHAR* Role:{TEXT("timing"),TEXT("path")})
	{
		auto M=Object(Object(S.Intent,TEXT("model")),Role);
		if (!M) M=Object(W.Models,Role);
		if (Text(M,TEXT("id"),TEXT("theory"))!=TEXT("theory")) return false;
	}
	return true;
}
FWindow NeighbourRange(const FWork& W,const FSpan& S,bool bBeginning)
{
	// Ease(U) is independent of boundary speeds. Its derivative correction vanishes
	// through second order at the next time-locked pose. Other timing may couple the action.
	if (!HasLocalTheory(W,S)) return S.Window;
	const auto& Keys=S.Intent->GetArrayField(TEXT("keys"));
	const int32 Index=bBeginning ? 1 : Keys.Num()-2;
	if (Index<=0 || Index>=Keys.Num()-1) return S.Window;
	FFrameNumber Anchor;
	if (!Time(Sequence,Keys[Index]->AsObject()->TryGetField(TEXT("at")),Events,Anchor) ||
		Anchor<=S.Window.First || Anchor>=S.Window.Last) return S.Window;
	return bBeginning ? FWindow{S.Window.First,Anchor} : FWindow{Anchor,S.Window.Last};
}
FWindow ChangedKnots(const FWork& W,const FSpan& S,const FSpan& Before)
{
	if (!HasLocalTheory(W,S) || Before.Mode!=S.Mode) return S.Window;
	auto Old=MakeShared<FJsonObject>(*Before.Intent),Now=MakeShared<FJsonObject>(*S.Intent);
	Old->RemoveField(TEXT("keys"));Now->RemoveField(TEXT("keys"));
	if (!SameObject(Old,Now)) return S.Window;
	const auto& Keys=S.Intent->GetArrayField(TEXT("keys"));
	const auto& Prior=Before.Intent->GetArrayField(TEXT("keys"));
	auto Timed=[&](const TArray<FValue>& K)
	{
		TArray<FFrameNumber> T;
		for(int32 I=0;I<K.Num();++I)
		{
			FFrameNumber At;
			if(I==0) At=S.Window.First;
			else if(I==K.Num()-1) At=S.Window.Last;
			else if(!Time(Sequence,K[I]->AsObject()->TryGetField(TEXT("at")),Events,At)) return TArray<FFrameNumber>{};
			T.Add(At);
		}
		return T;
	};
	const auto Times=Timed(Keys);
	if (Times.IsEmpty() || Timed(Prior).IsEmpty()) return S.Window;
	int32 Prefix=0,Suffix=0;
	const int32 Common=FMath::Min(Keys.Num(),Prior.Num());
	while(Prefix<Common && FJsonValue::CompareEqual(*Keys[Prefix],*Prior[Prefix])) ++Prefix;
	while(Suffix<Common-Prefix && FJsonValue::CompareEqual(*Keys[Keys.Num()-1-Suffix],*Prior[Prior.Num()-1-Suffix])) ++Suffix;
	// Rotation slerps the two endpoint quaternions. Position's Hermite tangent also
	// reads the next unchanged knot. Progress is normalized between each pair of locked times.
	const int32 Support=W.Component==TEXT("rotation") ? 1 : 2;
	const int32 Left=FMath::Max(0,Prefix-Support),Right=FMath::Min(Keys.Num()-1,Keys.Num()-Suffix+Support-1);
	return {Times[Left],Times[Right]};
}
bool RestrictToSourceChanges(const FObject& Previous,const UUeAgentSequenceAnimationData& Data,
	const TSet<int32>& Generated,TSet<int32>& Retained,TMap<int32,TArray<FWindow>>& Partial,
	const Authoring::Timeline::FBoundedTranslationEdit* Translation)
{
	if (!Previous || !SameObject(Events,Object(Previous,TEXT("events")))) return false;
	Contract::FDiagnostic PreviousIssue;
	FSolver Old(Sequence,Previous,PreviousIssue);
	if (!Old.Collect()) return false;
	struct FChange {const FWork* Driver; FWindow Range;};
	TArray<FChange> Changes;
	auto Compare=[&](const TArray<FWork>& From,const TArray<FWork>& To)
	{
		for (const auto& W:From)
		{
			const auto* Other=To.FindByPredicate([&](const FWork& V){return SameWork(W,V);});
			for (const auto& S:W.Spans)
			{
				const auto* Prior=Other ? Other->Spans.FindByPredicate([&](const FSpan& V){return V.Path==S.Path;}) : nullptr;
				if (!Prior || !SameObject(W.Models,Other->Models) || Prior->Window.First!=S.Window.First || Prior->Window.Last!=S.Window.Last ||
					Prior->Reference!=S.Reference) Changes.Add({&W,S.Window});
				else if (!SameObject(Prior->Intent,S.Intent)) Changes.Add({&W,ChangedKnots(W,S,*Prior)});
			}
		}
	};
	Compare(Work,Old.Work); Compare(Old.Work,Work);
	if (Translation)
	{
		// A marker can drive a contact or active action without any collision review.
		// Each affected source enters the same seam, parent and carried-state propagation.
		for (const auto& W:Work) for (const auto& S:W.Spans)
		{
			if (S.Reference!=Translation->Binding) continue;
			FWindow Touch{FFrameNumber(FMath::Max(Translation->FirstTick,S.Window.First.Value)),
				FFrameNumber(FMath::Min(Translation->LastTick,S.Window.Last.Value))};
			if (Touch.First>Touch.Last) continue;
			if (S.Mode==TEXT("follow") || (S.Mode==TEXT("contact") && Text(S.Intent,TEXT("offset"))==TEXT("keep") && Touch.First==S.Window.First))
				Touch.Last=S.Window.Last;
			Changes.Add({&W,Touch});
		}
	}
for(const auto& W:Work) for(const auto& Span:W.Spans)
{
	const auto* Saved=Data.FollowObservations.Find(Span.Path);
	if(!Saved || Span.Mode!=TEXT("follow")) continue;
	FObject Review;
	int32 First=0,Last=0;
	if(FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(*Saved),Review) &&
		Review->TryGetNumberField(TEXT("stale_first_tick"),First) && Review->TryGetNumberField(TEXT("stale_last_tick"),Last))
	{
		const FWindow Intersection{FFrameNumber(FMath::Max(First,Span.Window.First.Value)),FFrameNumber(FMath::Min(Last,Span.Window.Last.Value))};
		if(Intersection.First>Intersection.Last) continue;
		Changes.Add({&W,Intersection});
		const TArray<FValue>* Bindings=nullptr;
		if(Review->TryGetArrayField(TEXT("changed_bindings"),Bindings)) for(const auto& Binding:*Bindings)
			for(const auto& Driver:Work) for(const auto& S:Driver.Spans)
				if(S.Reference==Binding->AsString() && S.Window.First.Value<=Last && S.Window.Last.Value>=First)
					Changes.Add({&Driver,{FFrameNumber(FMath::Max(First,S.Window.First.Value)),FFrameNumber(FMath::Min(Last,S.Window.Last.Value))}});
	}
}
	if (Changes.IsEmpty()) return false;
	TArray<TArray<int32>> Patches;
	Patches.SetNum(Work.Num());
	TArray<TSet<int32>> Dirty;
	Dirty.SetNum(Work.Num());
	for (int32 I=0;I<Work.Num();++I)
	{
		auto& W=Work[I];
		W.Spans.Sort([](const FSpan& A,const FSpan& B){return A.Window.First<B.Window.First;});
		for (int32 P=0;P<Data.Generated.Num();++P)
		{
			const auto& Record=Data.Generated[P];
			if (Record.Target==W.Target->NativeId && Record.Control==W.Control.Name && Record.Component==W.Component)
				Patches[I].Add(P);
		}
		for (int32 J=0;J<W.Spans.Num();++J)
		{
			const auto& S=W.Spans[J]; const auto T=Track(W,S.Window.First);
			if (!T.Section || T.Section!=Track(W,S.Window.Last).Section) {Changes.Add({&W,S.Window});continue;}
			// Every native axis must cover this span, including split records from earlier edits.
			for (int32 A=0;A<T.Component.Axes.Num();++A)
			{
				TArray<FWindow> Coverage;
				for (int32 P:Patches[I])
				{
					const auto& R=Data.Generated[P];
					if (Generated.Contains(P) && R.Axis==A && R.Section==T.Section->GetFName() && R.Last>=S.Window.First && R.First<=S.Window.Last)
						Coverage.Add({R.First,R.Last});
				}
				Coverage.Sort([](const FWindow& X,const FWindow& Y){return X.First<Y.First;});
				int64 Next=S.Window.First.Value;
				for(const auto& Range:Coverage) {if (Range.First.Value>Next) break; Next=FMath::Max(Next,int64(Range.Last.Value)+1);}
				if (Next<=S.Window.Last.Value) {Changes.Add({&W,S.Window});break;}
			}
		}
	}
	// Both sides of an edited authored seam read its boundary state. Neighbours of those
	// neighbours keep their native boundary unless an actual reference or carried state changed.
	const int32 DirectChanges=Changes.Num();
	for (int32 C=0;C<Changes.Num();++C)
	{
		const FChange Change=Changes[C];
		for (int32 I=0;I<Work.Num();++I)
		{
			auto& W=Work[I];
			for (int32 J=0;J<W.Spans.Num();++J)
			{
				auto& S=W.Spans[J];
				const bool Same=SameWork(W,*Change.Driver);
				const bool Overlap=Change.Range.Last>S.Window.First && Change.Range.First<S.Window.Last;
				const bool DirectSeam=Same && C<DirectChanges && (Change.Range.Last==S.Window.First || Change.Range.First==S.Window.Last);
				if ((!Overlap && !DirectSeam) || (!Same && !ReferencesDriver(W,S,*Change.Driver))) continue;
				// A fixed marker contact is fully determined by its reference. Editing
				// its successor cannot change the preceding contact. The successor still
				// reads the saved pose and one-sided velocity at their shared seam.
				if(DirectSeam && !Overlap && Change.Range.First==S.Window.Last &&
					S.Mode==TEXT("contact") && Text(S.Intent,TEXT("offset"))!=TEXT("keep")) continue;
				FWindow Touched=S.Window;
				if (DirectSeam && !Overlap) Touched=NeighbourRange(W,S,Change.Range.Last==S.Window.First);
				else if (Overlap && (Same || S.Mode==TEXT("active") ||
					(S.Mode==TEXT("contact") && (Text(S.Intent,TEXT("offset"))!=TEXT("keep") || Change.Range.First>S.Window.First))))
					Touched={FMath::Max(Change.Range.First,S.Window.First),FMath::Min(Change.Range.Last,S.Window.Last)};
				if (Dirty[I].Contains(J))
				{
					const auto Existing=S.Output();
					if (!S.WriteRange.IsSet() || (Overlap && Existing.First<=Change.Range.First && Existing.Last>=Change.Range.Last) ||
						(Existing.First<=Touched.First && Existing.Last>=Touched.Last)) continue;
					Touched={FMath::Min(Existing.First,Touched.First),FMath::Max(Existing.Last,Touched.Last)};
					S.WriteRange=Touched;
				}
				else if (Touched.First!=S.Window.First || Touched.Last!=S.Window.Last) S.WriteRange=Touched;
				Dirty[I].Add(J); Changes.Add({&W,S.Output()});
				// A following free or held-offset driver takes its boundary state from this span.
				if (S.Output().Last<S.Window.Last) continue;
				for (int32 K=J+1;K<W.Spans.Num() && W.Spans[K-1].Window.Last==W.Spans[K].Window.First;++K)
				{
					const auto& Next=W.Spans[K];
					if (Next.Mode!=TEXT("follow") && !(Next.Mode==TEXT("contact") && Text(Next.Intent,TEXT("offset"))==TEXT("keep"))) break;
					if (!Dirty[I].Contains(K)) {Dirty[I].Add(K);Changes.Add({&W,Next.Window});}
				}
			}
		}
	}
	int32 KeptSpans=0,ChangedComponents=0,FirstChanged=MAX_int32,LastChanged=MIN_int32;
	for (int32 I=0;I<Work.Num();++I)
	{
		auto& W=Work[I];
		const TSet<int32>& Affected=Dirty[I];
		TArray<FSpan> Pending;
		for (int32 J=0;J<W.Spans.Num();++J)
		{
			const auto& S=W.Spans[J];
			if (!Affected.Contains(J)) {++KeptSpans;continue;}
			const auto T=Track(W,S.Window.First);
			if (T.Section)
			{
				const auto Out=S.Output();
				if (Out.First>S.Window.First || (J>0 && !Affected.Contains(J-1) && W.Spans[J-1].Window.Last==S.Window.First))
					W.KeptBefore.Add(Out.First.Value,ReadSeam(T,Out.First,-1,Out.First>S.Window.First));
				if (Out.Last<S.Window.Last || (J+1<W.Spans.Num() && !Affected.Contains(J+1) && S.Window.Last==W.Spans[J+1].Window.First))
					W.KeptAfter.Add(Out.Last.Value,ReadSeam(T,Out.Last,1,Out.Last<S.Window.Last));
				// The native gap is still intact here. After generated keys have
				// been restored to their underlay its interpolated value can differ.
				auto CaptureGap=[&](FFrameNumber Tick)
				{
					const auto Covers=[Tick](const FSpan& Span){return Span.Window.First<=Tick && Tick<=Span.Window.Last;};
					if(W.Spans.ContainsByPredicate(Covers)) return;
					for(const auto& PreviousWork:Old.Work)
						if(SameWork(W,PreviousWork) && PreviousWork.Spans.ContainsByPredicate(Covers)) return;
					W.GapGuards.Add(Tick.Value,ReadGapGuard(T,Tick));
				};
				if(Out.First.Value>MIN_int32 && Out.First==S.Window.First) CaptureGap(Out.First-1);
				if(Out.Last.Value<MAX_int32 && Out.Last==S.Window.Last) CaptureGap(Out.Last+1);
			}
			W.Changed.Add(S.Output());
			Pending.Add(S);
		}
		// Removed and moved drivers also restore their former native interval.
		for (const auto& OldW:Old.Work) if (SameWork(W,OldW))
			for (const FSpan& S:OldW.Spans)
				if (!W.Spans.ContainsByPredicate([&](const FSpan& V){return V.Path==S.Path && V.Window.First==S.Window.First && V.Window.Last==S.Window.Last;}))
					W.Changed.Add(S.Window);
		W.Spans=MoveTemp(Pending);
		W.Changed.Sort([](const FWindow& A,const FWindow& B){return A.First<B.First;});
		if (!W.Changed.IsEmpty())
		{
			++ChangedComponents;
			for (const auto& Range:W.Changed)
			{
				FirstChanged=FMath::Min(FirstChanged,Range.First.Value);
				LastChanged=FMath::Max(LastChanged,Range.Last.Value);
			}
		}
		for (int32 P:Patches[I])
		{
			if (!Generated.Contains(P)) continue;
			const auto& Record=Data.Generated[P];
			TArray<FWindow> Cuts;
			for(const FWindow& Range:W.Changed)
			{
				const auto* Left=W.KeptBefore.Find(Range.First.Value);
				const auto* Right=W.KeptAfter.Find(Range.Last.Value);
				const int64 First=FMath::Max(int64(Record.First.Value),int64(Range.First.Value)-(Left && Left->bInteriorLock ? 0 : 1));
				const int64 Last=FMath::Min(int64(Record.Last.Value),int64(Range.Last.Value)+(Right && Right->bInteriorLock ? 0 : 1));
				if (First>Last) continue;
				if (!Cuts.IsEmpty() && First<=int64(Cuts.Last().Last.Value)+1) Cuts.Last().Last=FFrameNumber(int32(FMath::Max(int64(Cuts.Last().Last.Value),Last)));
				else Cuts.Add({FFrameNumber(int32(First)),FFrameNumber(int32(Last))});
			}
			if (Cuts.IsEmpty()) Retained.Add(P);
			else if (Cuts.Num()!=1 || Cuts[0].First!=Record.First || Cuts[0].Last!=Record.Last) Partial.Add(P,MoveTemp(Cuts));
		}
	}
	UE_LOG(LogTemp,Display,TEXT("UAI Sequence source edit retained_spans=%d retained_axes=%d split_axes=%d changed_components=%d first_tick=%d last_tick=%d"),
		KeptSpans,Retained.Num(),Partial.Num(),ChangedComponents,FirstChanged,LastChanged);
	return true;
}
	struct FWrite
	{
		FWork* Work=nullptr;
		FTrack Track;
		TArray<FUeAgentMotionAxisPatch*> Records;
	};
	bool Prepare(FWork& W,FFrameNumber At,FWrite& Out)
	{
		Out.Work=&W;Out.Track=Track(W,At);
		if (!Out.Track.Section || Out.Track.Component.Axes.Num()!=3) return false;
		for (int32 A=0;A<3;++A)
		{
			auto* Record=NewPatches.FindByPredicate([&](const FUeAgentMotionAxisPatch& P)
			{
				return P.Target==W.Target->NativeId && P.Control==W.Control.Name && P.Component==W.Component && P.Axis==A &&
					P.Section==Out.Track.Section->GetFName() && P.First<=At && At<=P.Last;
			});
			if (!Record) return false;
			Out.Records.Add(Record);
		}
		return true;
	}
	void WriteKey(const FWrite& Dest,int32 A,FFrameNumber At,const FMovieSceneFloatValue& K)
	{
		auto& C=*Dest.Track.Component.Axes[A];
		Touch(C,*Dest.Track.Section);
		auto& P=*Dest.Records[A];
		const int32 Index=Algo::LowerBound(P.WrittenTimes,At);
		if (P.WrittenTimes.IsValidIndex(Index) && P.WrittenTimes[Index]==At) P.WrittenValues[Index]=K;
		else {P.WrittenTimes.Insert(At,Index);P.WrittenValues.Insert(K,Index);}
		C.GetData().UpdateOrAddKey(At,K);
	}
	void WriteAt(const FWrite& Dest,FFrameNumber At,FVector Value)
	{
		for(int32 A=0;A<3;++A)
		{
			auto& P=*Dest.Records[A];
			auto K=FMovieSceneFloatValue(float(Value[A]));K.InterpMode=RCIM_Linear;
			const int32 Index=Algo::LowerBound(P.WrittenTimes,At);
			if (P.WrittenTimes.IsValidIndex(Index) && P.WrittenTimes[Index]==At)
				{K=P.WrittenValues[Index];K.Value=float(Value[A]);}
			WriteKey(Dest,A,At,K);
		}
		Dest.Track.Section->MarkAsChanged();
	}
using FJointTicks=TMap<const FRigTarget*,TSet<int32>>;
bool ProjectNativeChains(const FJointTicks* Refit=nullptr)
{
	TMap<FMovieSceneFloatChannel*,FMovieSceneFloatChannel> Underlay;
	auto Unknown=[&](const FWork& W,FFrameNumber At,const FString& Why)
	{
		const auto* S=W.Spans.FindByPredicate([&](const FSpan& Row){return Row.Output().First<=At && At<=Row.Output().Last;});
		Fail(Error,TEXT("animation_joint_constraint_unknown"),Why,S ? S->Path : TEXT("/targets"));
		Error.Verification=ConstraintEvidence(TEXT("constraint_unknown"),W.Control.Name.ToString(),TEXT("world"),At,At,TEXT("native_pose"));
		Error.Verification->SetStringField(TEXT("missing"),Why);
		return false;
	};
	for (const auto& Target:Targets)
	{
		TSet<int32> SampleTicks;
		for(const auto& W:Work) if(W.Target==&Target) for(const auto& G:W.WorldGoals) SampleTicks.Add(G.Key);
		if (SampleTicks.IsEmpty()) continue;
		auto Sorted=SampleTicks.Array();Sorted.Sort();
		struct FPriorCorrection { FFrameNumber At; FVector Correction; };
		TMap<const FWork*,FPriorCorrection> PriorCorrections;
		for (int32 Value:Sorted)
		{
		if(Refit && (!Refit->Contains(&Target) || !Refit->FindChecked(&Target).Contains(Value))) continue;
			const FFrameNumber At(Value);
			TArray<FJointGoal> Goals;TArray<FWrite> Ends,Joints;TArray<FJointVariable> Variables;
			TArray<FName> BoneNames;
			for (auto& W:Work) if (W.Target==&Target)
			{
				const auto* Wanted=W.WorldGoals.Find(Value);
				if (!Wanted) continue;
				FWrite Dest;
				if (!Prepare(W,At,Dest)) return Unknown(W,At,TEXT("The physical endpoint has no writable generated native section at this tick."));
				Ends.Add(MoveTemp(Dest));Goals.Add({W.DrivenBone,W.Component==TEXT("rotation"),*Wanted});BoneNames.Add(W.DrivenBone);
			}
			auto* H=Target.Rig->GetHierarchy();
			bool HasFreeAncestor=false;
			for(auto& W:Work) if(W.Target==&Target && W.Component==TEXT("rotation") && !W.DrivenBone.IsNone())
			{
			const double* Free=W.MovableJoints.Find(Value);
			double SampledStiffness=.35;
			if (!Free)
				for(const auto& S:W.Spans)
				{
					if (S.Mode!=TEXT("follow") || At<S.Output().First || At>S.Output().Last) continue;
					if(const auto Stiff=Object(S.Intent,TEXT("stiffness")))
					{
						Stiff->TryGetNumberField(TEXT("value"),SampledStiffness);
						const TArray<FValue>* Parts=nullptr;
						if(Stiff->TryGetArrayField(TEXT("segments"),Parts)) for(const auto& V:*Parts)
						{
							const auto Interval=Range(Sequence,V->AsObject(),Events);
							if(At>=Interval.First && At<Interval.Last) V->AsObject()->TryGetNumberField(TEXT("value"),SampledStiffness);
						}
					}
					Free=&SampledStiffness;break;
				}
				const bool Orient=W.WorldGoals.Contains(Value);
				if (!Free && !Orient) continue;
				FJointVariable Joint;Joint.Rigidity=Free ? *Free : 0.;
				for(int32 G=0;G<Goals.Num();++G)
				{
					if (W.DrivenBone==Goals[G].Bone)
					{
						if (Goals[G].bRotation) Joint.Goals.Add(G);
					}
					else if(H->IsParentedTo(FRigElementKey(Goals[G].Bone,ERigElementType::Bone),FRigElementKey(W.DrivenBone,ERigElementType::Bone)))
					{
						Joint.Goals.Add(G);HasFreeAncestor|=Free!=nullptr;
					}
				}
				if (Joint.Goals.IsEmpty()) continue;
				FWrite Dest;
				if (!Prepare(W,At,Dest)) return Unknown(W,At,TEXT("The mapped joint has no writable native rotation channels at this tick."));
				Joint.Angles=ValueAt(Dest.Track,At);
				const auto Constraints=ControlLimits(*Target.Rig->FindControl(W.Control.Name),W.Component,3);
				const auto& Axes=Constraints->GetArrayField(TEXT("input_axes"));
				for(int32 A=0;A<3;++A)
				{
					Axes[A]->AsObject()->TryGetNumberField(TEXT("min"),Joint.Min[A]);
					Axes[A]->AsObject()->TryGetNumberField(TEXT("max"),Joint.Max[A]);
				}
				Variables.Add(MoveTemp(Joint));Joints.Add(MoveTemp(Dest));
			}
			if (!HasFreeAncestor)
			{
				// A direct endpoint may already satisfy its lock at a shared boundary.
				TArray<FTransform> Native;
				if (!Eval.Seek(At) || !Eval.Bones(Target,BoneNames,Native))
					return Unknown(*Ends[0].Work,At,TEXT("The mesh endpoints cannot be measured at this shared FK boundary."));
				for(int32 G=0;G<Goals.Num();++G)
				{
					const FVector V=Goals[G].bRotation ? Native[G].GetRotation().Euler() : Native[G].GetLocation();
					if(Delta(Ends[G].Work->Component,V,Goals[G].Wanted).Size()>1.e-3)
						return Unknown(*Ends[G].Work,At,TEXT("No writable upstream FK rotation is available at this sampled constraint."));
				}
				continue;
			}
			for (int32 G=0;G<Goals.Num();++G)
			{
				if (Goals[G].bRotation) continue;
				auto& End=Ends[G];
				// Keep the incoming bone translation and length; an external FK target
				// can then move through the declared upstream degrees of freedom.
				FVector Position=ValueAt(End.Track,At);
				const auto Bounds=ControlLimits(*Target.Rig->FindControl(End.Work->Control.Name),TEXT("position"),3);
				for(int32 A=0;A<3;++A)
				{
					auto* C=End.Track.Component.Axes[A];auto* Base=Underlay.Find(C);
					if(!Base)
					{
						Base=&Underlay.Add(C,*C);
						for (const auto& P:NewPatches) if(P.Target==Target.NativeId && P.Control==End.Work->Control.Name &&
							P.Component==End.Work->Component && P.Axis==A && P.Section==End.Track.Section->GetFName())
							Replace(*Base,P.First,P.Last,P.OriginalTimes,P.OriginalValues);
					}
					float Input=0.;
					if (Base->Evaluate(At,Input)) Position[A]=Input;
					else Position[A]=0.; // stock FK Replace translation is relative to the rig offset
					const auto L=Bounds->GetArrayField(TEXT("input_axes"))[A]->AsObject();double Limit;
					if (L->TryGetNumberField(TEXT("min"),Limit)) Position[A]=FMath::Max(Position[A],Limit);
					if (L->TryGetNumberField(TEXT("max"),Limit)) Position[A]=FMath::Min(Position[A],Limit);
				}
				WriteAt(End,At,Position);
			}
			TArray<FName> ObservedBones=BoneNames;
			for(const auto& Joint:Joints) ObservedBones.Add(Joint.Work->DrivenBone);
			const int32 Index=Algo::LowerBound(Sorted,Value);
			const FFrameNumber PriorTick=Index>0 ? FFrameNumber(Sorted[Index-1]) : At;
			TArray<FVector> Original;
			for(int32 J=0;J<Joints.Num();++J)
			{
				auto& Variable=Variables[J];Original.Add(Variable.Angles);
				const auto* Prior=PriorCorrections.Find(Joints[J].Work);
				if(Prior && Prior->At==PriorTick && Joints[J].Work->Spans.ContainsByPredicate([&](const FSpan& S)
					{return S.Mode==TEXT("follow") && S.Output().First<=PriorTick && At<=S.Output().Last;}))
					Variable.PriorCorrection=Prior->Correction;
			}
			auto Observe=[&](FJointObservation& Out,bool bFromSamePrior)
			{
			if(Refit) Eval.ResetPlayer();
			else Eval.InvalidatePose();
				// UE may retain infinitesimal changes relative to the last evaluated
				// transform. Use the same actual preceding sample for derivative trials.
			if(!Refit && bFromSamePrior && PriorTick!=At && !Eval.Seek(PriorTick)) return false;
				TArray<FTransform> Pose;
				if (!Eval.Seek(At) || !Eval.Bones(Target,ObservedBones,Pose)) return false;
				Out.Ends.Append(Pose.GetData(),BoneNames.Num());
				for(int32 J=0;J<Joints.Num();++J)
				{
					FTransform Control,Basis;
					if (!Eval.Control(Target,Joints[J].Work->Control.Name,Control,Basis)) return false;
					Out.Joints.Add(Pose[BoneNames.Num()+J]);Out.Bases.Add(Basis);
				}
				return true;
			};
			auto Write=[&](const TArray<FJointVariable>& State)
			{
				for(int32 J=0;J<Joints.Num();++J) WriteAt(Joints[J],At,State[J].Angles);
			};
			const auto Result=ProjectJointGoals(Goals,Variables,Observe,Write);
			if (!Result.bObservable) return Unknown(*Ends[0].Work,At,TEXT("The bound skeletal component, evaluated mesh bones or native FK axes could not be observed."));
		// Later keys on a shared axis can change an unkeyed sample that was
		// already within tolerance. Anchor its native inputs when refitting it.
		if(Refit && Result.bReached) Write(Variables);
			if(Result.bReached) for(int32 J=0;J<Joints.Num();++J)
				PriorCorrections.Add(Joints[J].Work,FPriorCorrection{At,Variables[J].Angles-Original[J]});
			if (!Result.bReached)
			{
				for(int32 G=0;G<Goals.Num();++G)
				{
					const FVector Actual=Goals[G].bRotation ? Result.Pose.Ends[G].GetRotation().Euler() : Result.Pose.Ends[G].GetLocation();
					const auto& W=*Ends[G].Work;
					if (Delta(W.Component,Actual,Goals[G].Wanted).Size()<=1.e-3) continue;
					const auto* Span=W.Spans.FindByPredicate([&](const FSpan& S){return S.Output().First<=At && At<=S.Output().Last;});
					Fail(Error,TEXT("animation_joint_projection_not_converged"),TEXT("The local joint solve did not reach the measured mesh endpoint with the available bounded rotations."),
						Span ? Span->Path : TEXT("/targets"));
					Error.Verification=ConstraintEvidence(TEXT("solver_not_converged"),W.Control.Name.ToString(),TEXT("world"),At,At,
						Goals[G].bRotation ? TEXT("degrees") : TEXT("cm"),Array(Goals[G].Wanted,3),Array(Actual,3));
					Error.Verification->SetNumberField(TEXT("iterations"),Result.Iterations);
					return false;
				}
			}
		}
	}
	return true;
}
bool CheckJointGoals(FJointTicks* Misses)
{
	for(const auto& Target:Targets)
	{
		TMap<int32,TArray<const FWork*>> ByTick;
		for(const auto& W:Work) if(W.Target==&Target)
			for(const auto& Goal:W.WorldGoals) ByTick.FindOrAdd(Goal.Key).Add(&W);
		for(const auto& Row:ByTick)
		{
			const FFrameNumber Tick(Row.Key);
			TArray<FName> Bones;
			for(const FWork* W:Row.Value) Bones.Add(W->DrivenBone);
			// A public single-frame query creates a player and jumps directly to
			// this sample. Match that observation after the other joint keys exist.
			Eval.ResetPlayer();
			TArray<FTransform> Pose;
			const bool Available=Eval.Seek(Tick) && Eval.Bones(Target,Bones,Pose);
			for(int32 I=0;I<Row.Value.Num();++I)
			{
				const FWork& W=*Row.Value[I];
				const bool Rotation=W.Component==TEXT("rotation");
				const FVector& Goal=W.WorldGoals.FindChecked(Row.Key);
				const FVector Actual=Available ? (Rotation ? Pose[I].GetRotation().Euler() : Pose[I].GetLocation()) : FVector::ZeroVector;
				if(Available && Delta(W.Component,Actual,Goal).Size()<=1.e-3) continue;
				if(Available && Misses) {Misses->FindOrAdd(&Target).Add(Row.Key);break;}
				const auto* Span=W.Spans.FindByPredicate([&](const FSpan& S){return S.Output().First<=Tick && Tick<=S.Output().Last;});
				const FString Why=Available ? TEXT("The final native joint curves miss the mesh endpoint on an independent seek.") :
					TEXT("The bound physical endpoint cannot be measured on an independent seek.");
				Fail(Error,Available ? TEXT("animation_joint_projection_not_converged") : TEXT("animation_joint_constraint_unknown"),
					Why,Span ? Span->Path : TEXT("/targets"));
				Error.Verification=ConstraintEvidence(Available ? TEXT("solver_not_converged") : TEXT("constraint_unknown"),
					W.Control.Name.ToString(),TEXT("world"),Tick,Tick,Rotation ? TEXT("degrees") : TEXT("cm"),Array(Goal,3),
					Available ? Array(Actual,3) : FValue{});
				Error.Verification->SetStringField(TEXT("bone"),W.DrivenBone.ToString());
				if(!Available) Error.Verification->SetStringField(TEXT("missing"),Why);
				return false;
			}
		}
	}
	return true;
}
bool RefineContacts()
{
	int32 Observations=0,TangentWindows=0,AddedSamples=0;
	for(auto& W:Work) for(const auto& S:W.Spans)
	{
		if (S.Mode!=TEXT("contact") || (W.Component!=TEXT("position") && W.Component!=TEXT("rotation"))) continue;
		const bool Rot=W.Component==TEXT("rotation");
		const FWindow Scope=S.Output();
		const int32 PriorEdits=AddedSamples+TangentWindows;
		FTransform InitialRef,InitialBasis;
		if (!Bases(W,S,S.Window.First,InitialRef,InitialBasis)) return false;
		FVector Initial=ValueAt(Track(W,S.Window.First),S.Window.First);
		const FVector Offset=ContactOffset(S,W.Component,Convert(W.Component,Initial,InitialBasis,InitialRef));
		const double Tolerance=Rot ? .03 : .01;
		const auto* Native=W.Target->Rig->FindControl(W.Control.Name);
		const auto Constraints=ControlLimits(*Native,W.Component,3);
		const auto& Limits=Constraints->GetArrayField(TEXT("input_axes"));
		auto Measure=[&](FFrameNumber At,FVector& Local,FVector& Expected,FVector& Actual,double& ErrorSize)
		{
			++Observations;
			FTransform P,Basis,Ref;
			if (!Eval.Seek(At) || !Eval.Control(*W.Target,W.Control.Name,P,Basis) || !Eval.Reference(S.Reference,W.Target,Ref)) return false;
			Expected=Convert(W.Component,Offset,Ref,FTransform::Identity);
			Actual=Rot ? P.GetRotation().Euler() : P.GetLocation();
			Local=Convert(W.Component,Offset,Ref,Basis);
			ErrorSize=Delta(W.Component,Actual,Expected).Size();
			return true;
		};
		auto Unavailable=[&](FFrameNumber At)
		{
			Fail(Error,TEXT("animation_contact_reference_unavailable"),TEXT("The local contact and its live target cannot both be evaluated."),S.Path);
			Error.Verification=ConstraintEvidence(TEXT("constraint_unknown"),W.Control.Name.ToString(),TEXT("world"),At,At,Rot ? TEXT("degrees") : TEXT("cm"));
			Error.Verification->SetStringField(TEXT("missing"),TEXT("evaluated control or target reference"));
			return false;
		};
		TSet<int32> Times,Checked;Times.Add(Scope.First.Value);Times.Add(Scope.Last.Value);
		for(const auto& P:NewPatches) if(P.Control==W.Control.Name && P.Target==W.Target->NativeId && P.Component==W.Component)
			for(const auto T:P.WrittenTimes) if(T>Scope.First && T<Scope.Last) Times.Add(T.Value);
		auto Cuts=Times.Array();Cuts.Sort();
		TSet<int32> EditedIntervals;
		struct FInterval {int32 Left,Right,Depth;};
		TArray<FInterval> Pending;
		for(int32 I=Cuts.Num()-1;I>0;--I) Pending.Add({Cuts[I-1],Cuts[I],0});
		while(!Pending.IsEmpty())
		{
			const auto Interval=Pending.Pop(EAllowShrinking::No);
			const int32 L=Interval.Left,R=Interval.Right,M=L+(R-L)/2;
			if (M<=L || M>=R) continue;
			FVector Local,Expected,Actual;double Residual;
			if (!Measure(M,Local,Expected,Actual,Residual)) return Unavailable(M);
			Checked.Add(M);
			if(Residual<=Tolerance) continue;
			EditedIntervals.Add(Algo::UpperBound(Cuts,M)-1);
			FWrite Dest;
			if (!Prepare(W,M,Dest)) return Unavailable(M);
			const FVector Current=ValueAt(Dest.Track,M);
			for(int32 A=0;A<3;++A)
			{
				if(Rot) Local[A]=Current[A]+FMath::FindDeltaAngleDegrees(Current[A],Local[A]);
				double Bound;
				if(Limits[A]->AsObject()->TryGetNumberField(TEXT("min"),Bound)) Local[A]=FMath::Max(Local[A],Bound);
				if(Limits[A]->AsObject()->TryGetNumberField(TEXT("max"),Bound)) Local[A]=FMath::Min(Local[A],Bound);
			}
			struct FCandidate {int32 A;FMovieSceneFloatValue Left,Right,LeftNew,RightNew;};
			TArray<FCandidate> Candidates;
			const double U=double(M-L)/(R-L),H0=(R-L)*U*FMath::Square(1.-U),H1=-(R-L)*U*U*(1.-U);
			for(int32 A=0;A<3;++A)
			{
				if (FMath::Abs(Local[A]-Current[A])<1.e-6) continue;
				auto& P=*Dest.Records[A];
				const int32 IL=Algo::LowerBound(P.WrittenTimes,FFrameNumber(L)),IR=Algo::LowerBound(P.WrittenTimes,FFrameNumber(R));
				if (!P.WrittenTimes.IsValidIndex(IR) || !P.WrittenTimes.IsValidIndex(IL) || P.WrittenTimes[IL].Value!=L || P.WrittenTimes[IR].Value!=R) continue;
				auto Left=P.WrittenValues[IL],Right=P.WrittenValues[IR];
				// Do not change authored or weighted tangents. These are native generated channels.
				if (Left.Tangent.TangentWeightMode!=RCTWM_WeightedNone || Right.Tangent.TangentWeightMode!=RCTWM_WeightedNone) continue;
				auto NewL=Left,NewR=Right;
				const bool FreeL=L>Scope.First.Value+1,FreeR=R<Scope.Last.Value-1;
				const double Norm=(FreeL ? H0*H0 : 0.)+(FreeR ? H1*H1 : 0.);
				if (Norm<1.e-12) continue;
				const float Secant=(Right.Value-Left.Value)/float(R-L);
				const bool Linear=Left.InterpMode==RCIM_Linear;
				NewL.InterpMode=RCIM_Cubic;NewL.TangentMode=RCTM_Break;NewR.TangentMode=RCTM_Break;
				NewL.Tangent.LeaveTangent=(Linear ? Secant : Left.Tangent.LeaveTangent)+(FreeL ? (Local[A]-Current[A])*H0/Norm : 0.);
				NewR.Tangent.ArriveTangent=(Linear ? Secant : Right.Tangent.ArriveTangent)+(FreeR ? (Local[A]-Current[A])*H1/Norm : 0.);
				// Cubic Bezier control points bound the entire scalar segment.
				const double B0=Left.Value+NewL.Tangent.LeaveTangent*(R-L)/3.,B1=Right.Value-NewR.Tangent.ArriveTangent*(R-L)/3.;
				double Limit;
				if ((Limits[A]->AsObject()->TryGetNumberField(TEXT("min"),Limit) && FMath::Min(B0,B1)<Limit) ||
					(Limits[A]->AsObject()->TryGetNumberField(TEXT("max"),Limit) && FMath::Max(B0,B1)>Limit)) continue;
				Candidates.Add({A,Left,Right,NewL,NewR});
			}
			if (!Candidates.IsEmpty())
			{
				for(const auto& C:Candidates) {WriteKey(Dest,C.A,L,C.LeftNew);WriteKey(Dest,C.A,R,C.RightNew);}
				Dest.Track.Section->MarkAsChanged();Eval.InvalidatePose();
				FVector Target,Observed,AfterLocal;double After;
				if(!Measure(M,AfterLocal,Target,Observed,After)) return Unavailable(M);
				if(After<Residual) {Residual=After;++TangentWindows;}
				else
				{
					for(const auto& C:Candidates) {WriteKey(Dest,C.A,L,C.Left);WriteKey(Dest,C.A,R,C.Right);}
					Dest.Track.Section->MarkAsChanged();Eval.InvalidatePose();
				}
			}
			if(Residual>Tolerance)
			{
				WriteAt(Dest,M,Local);Eval.InvalidatePose();++AddedSamples;
				FVector Target,Observed,AfterLocal;double After;
				if(!Measure(M,AfterLocal,Target,Observed,After)) return Unavailable(M);
				if(W.JointWindows.ContainsByPredicate([M](const FWindow& B){return B.First.Value<=M && M<=B.Last.Value;}))
					W.WorldGoals.Add(M,Expected);
				else if (After>Tolerance)
				{
					Fail(Error,TEXT("animation_contact_refinement_not_converged"),TEXT("The bounded local contact edit leaves a measured native residual."),S.Path);
					Error.Verification=ConstraintEvidence(TEXT("solver_not_converged"),W.Control.Name.ToString(),TEXT("world"),L,R,Rot ? TEXT("degrees") : TEXT("cm"),Array(Target,3),Array(Observed,3));
					Error.Verification->SetNumberField(TEXT("iterations"),Candidates.IsEmpty() ? 1 : 2);return false;
				}
			}
			if (Interval.Depth<5)
			{
				Pending.Add({M,R,Interval.Depth+1});Pending.Add({L,M,Interval.Depth+1});
			}
		}
		// A neighbouring tangent edit may displace an earlier midpoint. Pin only
		// newly observed residuals in this contact, then remeasure the final curve.
		if(AddedSamples+TangentWindows!=PriorEdits)
		{
			// A new key can repair a sample while moving either adjacent curve.
			// Probe those pieces while they are still local to an edited native interval.
			TSet<int32> Brackets=Checked;
			Brackets.Append(Times);
			auto Edges=Brackets.Array();Edges.Sort();
			for(int32 I=1;I<Edges.Num();++I)
			{
				const int32 L=Edges[I-1],R=Edges[I],M=L+(R-L)/2;
				if(M>L && EditedIntervals.Contains(Algo::UpperBound(Cuts,M)-1)) Checked.Add(M);
			}
			const int32 ProbeBudget=Checked.Num()+128*EditedIntervals.Num();
			TSet<int32> Projected;
			constexpr int32 MaxCorrectionPasses=6;
			for(int32 Pass=0;Pass<=MaxCorrectionPasses;++Pass)
			{
				auto TimesToCheck=Checked.Array();TimesToCheck.Sort();
				Brackets.Append(Checked);Edges=Brackets.Array();Edges.Sort();
				bool Changed=false;
				for(int32 At:TimesToCheck)
				{
					FVector Local,Expected,Actual;double Residual;
					if(!Measure(At,Local,Expected,Actual,Residual)) return Unavailable(At);
					if(Residual<=Tolerance) continue;
					if(W.JointWindows.ContainsByPredicate([At](const FWindow& B){return B.First.Value<=At && At<=B.Last.Value;}))
					{ W.WorldGoals.Add(At,Expected);continue; }
					const int32 Index=Algo::LowerBound(Edges,At);
					const int32 L=Index>0 ? Edges[Index-1] : At;
					const int32 R=Index+1<Edges.Num() ? Edges[Index+1] : At;
					const int32 Before=L+(At-L)/2,After=At+(R-At)/2;
					const int32 NewProbes=int32(L<Before && !Checked.Contains(Before))+int32(At<After && !Checked.Contains(After));
					if(Pass<MaxCorrectionPasses && Checked.Num()+NewProbes<=ProbeBudget &&
						!Projected.Contains(At) && At>Scope.First.Value+1 && At<Scope.Last.Value-1)
					{
						FWrite Dest;
						if(!Prepare(W,At,Dest)) return Unavailable(At);
						const FVector Current=ValueAt(Dest.Track,At);
						for(int32 A=0;A<3;++A)
						{
							if(Rot) Local[A]=Current[A]+FMath::FindDeltaAngleDegrees(Current[A],Local[A]);
							double Limit;
							if(Limits[A]->AsObject()->TryGetNumberField(TEXT("min"),Limit)) Local[A]=FMath::Max(Local[A],Limit);
							if(Limits[A]->AsObject()->TryGetNumberField(TEXT("max"),Limit)) Local[A]=FMath::Min(Local[A],Limit);
						}
						WriteAt(Dest,At,Local);Eval.InvalidatePose();Projected.Add(At);++AddedSamples;Changed=true;
						if(L<Before) Checked.Add(Before);
						if(At<After) Checked.Add(After);
						continue;
					}
					Fail(Error,TEXT("animation_contact_refinement_not_converged"),TEXT("The final native contact still drifts after bounded neighbouring curve corrections."),S.Path);
					Error.Verification=ConstraintEvidence(TEXT("solver_not_converged"),W.Control.Name.ToString(),TEXT("world"),At,At,Rot ? TEXT("degrees") : TEXT("cm"),Array(Expected,3),Array(Actual,3));
					Error.Verification->SetNumberField(TEXT("left_tick"),L);
					Error.Verification->SetNumberField(TEXT("right_tick"),R);
					Error.Verification->SetNumberField(TEXT("measured_residual"),Residual);
					Error.Verification->SetNumberField(TEXT("iterations"),Pass);return false;
				}
				if(!Changed) break;
			}
		}
	}
	if(Observations) UE_LOG(LogTemp,Display,TEXT("UAI contact refinement seeks=%d tangent_windows=%d refined_samples=%d"),Observations,TangentWindows,AddedSamples);
	return true;
}
bool AvoidFollowerCollisions(bool& bChangedSharedJoint)
{
	struct FSample
	{
		FSurfaceResidual Surface;
		FBox Bounds{ForceInit};
		TArray<FTransform> Anchors;
	};
	struct FVerify {FWork* W;FSpan S;TSharedPtr<FSequenceCollisionGeometry> Geometry;TMap<int32,FSample> Before;FObject Review;};
	TArray<FVerify> Verification;
	const double Rate=Sequence.GetMovieScene()->GetTickResolution().AsDecimal();
	const double Half=FMath::Max(1.,Rate/(2.*Sequence.GetMovieScene()->GetDisplayRate().AsDecimal()));
	auto Active=[](const FAnchor& A,FFrameNumber T){return A.Span.Window.First<=T && T<=A.Span.Window.Last;};
	auto Observe=[&](const FWork& W,FFrameNumber T,FSequenceCollisionGeometry& Geometry,FSample& Sample)
	{
		if(!Eval.Seek(T)) {Sample.Surface.Unknown=TEXT("The evaluated Sequence pose is unavailable.");return false;}
		TArray<FContactPatch> Contacts;
		for(const auto& A:Anchors)
		{
			if(!Active(A,T)) continue;
			FTransform P,Basis;
			if(!Eval.Control(*A.Target,A.Control,P,Basis)) {Sample.Surface.Unknown=TEXT("A protected control pose is unavailable.");return false;}
			if(!A.Bone.IsNone())
			{
				TArray<FTransform> Bones;
				if(!Eval.Bones(*A.Target,{A.Bone},Bones)) {Sample.Surface.Unknown=TEXT("A protected physical endpoint is unavailable.");return false;}
				P=Bones[0];
			}
			FTransform Ref;USceneComponent* Other=nullptr;
			if(!Eval.Reference(A.Span.Reference,A.Target,Ref,&Other)) {Sample.Surface.Unknown=TEXT("A protected pose reference cannot be evaluated.");return false;}
			// Preserve a moving reference in its oriented basis, using physical world
			// centimetres for distances even when its transform has a non-unit scale.
			Sample.Anchors.Add(FTransform(Ref.GetRotation().Inverse()*P.GetRotation(),
				Ref.GetRotation().UnrotateVector(P.GetLocation()-Ref.GetLocation())));
			if(A.Target==W.Target && A.Span.Mode==TEXT("contact") && A.Component==TEXT("position") && !A.Bone.IsNone())
			{
				if(Other)
				{
					const FVector Offset=ContactOffset(A.Span,TEXT("position"),Ref.InverseTransformPosition(P.GetLocation()));
					Contacts.Add({A.Bone,Other,Ref.TransformPosition(Offset)});
				}
			}
		}
		if(!Geometry.Evaluate(W.DrivenBone,Contacts,Sample.Surface)) return false;
		Sample.Bounds=Geometry.MovingBounds(W.DrivenBone);return true;
	};
	auto Preserves=[&](const FWork& W,int32 T,const FSample& Base,const FSample& Candidate)
	{
		int32 I=0;
		for(const auto& A:Anchors) if(Active(A,T))
		{
			const auto& Before=Base.Anchors[I];const auto& After=Candidate.Anchors[I];++I;
			if(A.Component==TEXT("position") && !Before.GetLocation().Equals(After.GetLocation(),.001)) return false;
			if(A.Component==TEXT("rotation") && FMath::RadiansToDegrees(Before.GetRotation().AngularDistance(After.GetRotation()))>.003) return false;
		}
		return true;
	};
	auto Save=[&](const FSpan& S,const FObject& Review)
	{
		FString Encoded;
		FJsonSerializer::Serialize(Review.ToSharedRef(),TJsonWriterFactory<TCHAR,TCondensedJsonPrintPolicy<TCHAR>>::Create(&Encoded));
		FollowReviews.Add(S.Path,MoveTemp(Encoded));
		FString Missing;
		if(Review->TryGetStringField(TEXT("missing"),Missing))
		{
			const auto Scope=S.Output();
			auto Notice=Contract::FDiagnostic::Failure(TEXT("animation_collision_constraint_unknown"),
				FString::Printf(TEXT("Follower '%s' at ticks %d..%d: %s"),*S.Name,Scope.First.Value,Scope.Last.Value,*Missing),TEXT("animation_solve"));
			Notice.Source.SourceFile=File;Notice.Source.JsonPath=S.Path;Notice.PropertyPath=S.Path;
			FollowNotices.Add(MoveTemp(Notice));
		}
	};
	auto Witness=[](const FSurfaceResidual& R)
	{
		auto O=MakeShared<FJsonObject>();
		O->SetStringField(TEXT("moving_bone"),R.MovingBone.ToString());O->SetStringField(TEXT("other_object"),R.OtherObject);
		if(!R.OtherBone.IsNone()) O->SetStringField(TEXT("other_bone"),R.OtherBone.ToString());
		O->SetNumberField(TEXT("moving_triangle"),R.MovingTriangle);O->SetNumberField(TEXT("other_triangle"),R.OtherTriangle);
		O->SetNumberField(TEXT("pairs"),R.Crossings);O->SetNumberField(TEXT("largest_cm"),R.Largest);
		O->SetStringField(TEXT("measure"),R.bContainment ? TEXT("enclosed_surface_depth") :
			R.bCoplanar ? TEXT("sqrt_coplanar_area") : TEXT("crossing_length"));
		O->SetField(TEXT("world_cm"),Array(R.Witness,3));return O;
	};
	auto Failure=[&](const FWork& W,const FSpan& S,FFrameNumber T,const FSurfaceResidual& R,const FString& Why,int32 Trials)
	{
		const bool Known=R.Unknown.IsEmpty();
		Fail(Error,Known ? TEXT("animation_collision_not_converged") : TEXT("animation_collision_constraint_unknown"),Why,S.Path);
		Error.Verification=ConstraintEvidence(Known ? TEXT("solver_not_converged") : TEXT("constraint_unknown"),
			W.Control.Name.ToString(),TEXT("world"),T,T,TEXT("cm"),MakeShared<FJsonValueNumber>(0.),MakeShared<FJsonValueObject>(Witness(R)));
		Error.Verification->SetNumberField(TEXT("iterations"),Trials);
		if(!Known) Error.Verification->SetStringField(TEXT("missing"),R.Unknown);
		return false;
	};
	for(const auto& Target:Targets)
	{
		TSharedPtr<FSequenceCollisionGeometry> Geometry;
		for(auto& W:Work) if(W.Target==&Target) for(const auto& S:W.Spans)
		{
			if(S.Mode!=TEXT("follow")) continue;
			const double Started=FPlatformTime::Seconds();
			const FCollisionCosts StartCosts=Geometry ? Geometry->Costs() : FCollisionCosts{};
			const auto Scope=S.Output();auto Review=MakeShared<FJsonObject>();
			Review->SetStringField(TEXT("source"),S.Path);
			Review->SetStringField(TEXT("reference"),TEXT("world"));
			Review->SetNumberField(TEXT("first_tick"),Scope.First.Value);Review->SetNumberField(TEXT("last_tick"),Scope.Last.Value);
			FString Missing;
			if(W.DrivenBone.IsNone()) Missing=TEXT("The bound Rig exposes no verified native FK Replace control-to-bone influence for this component.");
			else if(W.Component!=TEXT("rotation") && W.Component!=TEXT("position")) Missing=TEXT("This follower has no supported bounded rotation or translation channels.");
			if(Missing.IsEmpty() && !Geometry)
			{
				FTransform P,Basis;USceneComponent* C=nullptr;
				if(!Eval.Seek(Scope.First) || !Eval.Control(Target,W.Control.Name,P,Basis,&C) || !Cast<USkeletalMeshComponent>(C))
					Missing=TEXT("The live bound skeletal mesh is unavailable.");
				else
				{
					TSet<const USceneComponent*> Props;
					for(const auto& A:Anchors) if(A.Target==&Target && A.Span.Mode==TEXT("contact"))
					{
						FTransform Ref;USceneComponent* Other=nullptr;
						if(Eval.Reference(A.Span.Reference,A.Target,Ref,&Other) && Other) Props.Add(Other);
					}
					Geometry=MakeShared<FSequenceCollisionGeometry>();
					if(!Geometry->Initialize(*CastChecked<USkeletalMeshComponent>(C),Props,Missing,SeparationHints ? &SeparationHints->Reference : nullptr))
					{Geometry.Reset();if(Missing.IsEmpty()) Missing=TEXT("The skeletal component pose is unavailable.");}
				}
			}
			if(!Missing.IsEmpty())
			{
				Review->SetStringField(TEXT("classification"),TEXT("constraint_unknown"));Review->SetStringField(TEXT("missing"),Missing);
				Save(S,Review);continue;
			}
			auto& V=Verification.Add_GetRef({&W,S,Geometry,{},Review});
			TArray<FValue> ObstaclePaths;
			for(const auto& Path:Geometry->ObstaclePaths()) ObstaclePaths.Add(MakeShared<FJsonValueString>(Path));
			Review->SetArrayField(TEXT("geometry_sources"),MoveTemp(ObstaclePaths));
			V.Review->SetStringField(TEXT("driven_bone"),W.DrivenBone.ToString());
			TSet<int32> Grid;Grid.Add(Scope.First.Value);Grid.Add(Scope.Last.Value);
			for(int64 K=1;K*Half<(Scope.Last-Scope.First).Value;++K) Grid.Add(Scope.First.Value+FMath::RoundToInt(K*Half));
			for(const auto& A:Anchors) if(A.Target==&Target)
				for(const auto T:{A.Span.Window.First,A.Span.Window.Last}) if(T>=Scope.First && T<=Scope.Last) Grid.Add(T.Value);
			auto Times=Grid.Array();Times.Sort();
			int32 BeforePairs=0,Trials=0,Edited=0,Skinned=0,Reused=0;int64 Broad=0,Narrow=0;
			auto Baseline=[&](int32 T)
			{
				auto& B=V.Before.Add(T);
				if(!Observe(W,T,*Geometry,B)) {Missing=B.Surface.Unknown;return false;}
				BeforePairs+=B.Surface.Crossings;Broad+=B.Surface.BroadPairs;Narrow+=B.Surface.NarrowPairs;Skinned+=B.Surface.SkinnedVertices;
				if(B.Surface.Crossings && !Review->HasField(TEXT("first_witness")))
				{Review->SetNumberField(TEXT("first_witness_tick"),T);Review->SetObjectField(TEXT("first_witness"),Witness(B.Surface));}
				return true;
			};
			for(int32 At:Times) if(!Baseline(At)) break;
			// Only subdivide half-frame intervals with a witness or moving bounds close
			// enough to bridge the measured clearance. Keep unaffected regions on the coarse clock.
			for(int32 Depth=0;Depth<2 && Missing.IsEmpty();++Depth)
			{
				TArray<int32> Extra;
				for(int32 I=1;I<Times.Num();++I)
				{
					const FSample& A=V.Before[Times[I-1]],&B=V.Before[Times[I]];
					const int32 Mid=Times[I-1]+(Times[I]-Times[I-1])/2;
					if(Mid==Times[I-1] || Mid==Times[I]) continue;
					double ObstacleMotion=0.;
					for(int32 J=0;J<FMath::Min(A.Surface.ObstacleBounds.Num(),B.Surface.ObstacleBounds.Num());++J)
					{
						const auto& L=A.Surface.ObstacleBounds[J];const auto& R=B.Surface.ObstacleBounds[J];
						ObstacleMotion=FMath::Max3(ObstacleMotion,FVector::Dist(L.Min,R.Min),FVector::Dist(L.Max,R.Max));
					}
					const double Sweep=ObstacleMotion+FMath::Max(FVector::Dist(A.Bounds.Min,B.Bounds.Min),FVector::Dist(A.Bounds.Max,B.Bounds.Max));
					if(A.Surface.Crossings || B.Surface.Crossings || (Sweep>1.e-4 && FMath::Min(A.Surface.NearestGap,B.Surface.NearestGap)<=Sweep+.01)) Extra.Add(Mid);
				}
				if(Extra.IsEmpty()) break;
				for(int32 At:Extra) if(!Baseline(At)) break;
				Times.Append(Extra);Times.Sort();
			}
			if(!Missing.IsEmpty())
			{
				Review->SetStringField(TEXT("classification"),TEXT("constraint_unknown"));Review->SetStringField(TEXT("missing"),Missing);
				Save(S,Review);Verification.Pop();continue;
			}
			const auto Limits=ControlLimits(*Target.Rig->FindControl(W.Control.Name),W.Component,3);
			FVector Lower(-MAX_dbl),Upper(MAX_dbl);
			for(int32 A=0;A<3;++A)
			{
				const auto Axis=Limits->GetArrayField(TEXT("input_axes"))[A]->AsObject();
				Axis->TryGetNumberField(TEXT("min"),Lower[A]);Axis->TryGetNumberField(TEXT("max"),Upper[A]);
			}
			TMap<int32,FVector> Inputs;
			for(int32 T:Times) {const FTrack Native=Track(W,T);if(Native.Section) Inputs.Add(T,ValueAt(Native,T));}
			for(int32 T:Times)
			{
				const auto& Before=V.Before[T];if(!Before.Surface.Crossings) continue;
				FSample Current;
				if(!Observe(W,T,*Geometry,Current)) return Failure(W,S,T,Current.Surface,Current.Surface.Unknown,Trials);
				if(!Current.Surface.Crossings) continue;
				if(T<=Scope.First.Value+1 || T>=Scope.Last.Value-1)
					return Failure(W,S,T,Current.Surface,TEXT("Separation at the preserved boundary would change its existing pose or motion."),0);
				FWrite Dest;
				if(!Prepare(W,T,Dest)) {Current.Surface.Unknown=TEXT("No writable native follower axes at this tick.");return Failure(W,S,T,Current.Surface,Current.Surface.Unknown,0);}
				const FVector Initial=ValueAt(Dest.Track,T);
				auto Probe=[&](const FVector& Input,FSurfaceResidual& Surface,bool& Allowed)
				{
					WriteAt(Dest,T,Input);Eval.InvalidatePose();FSample Trial;
					const bool Observed=Observe(W,T,*Geometry,Trial);
					Allowed=Observed && Preserves(W,T,Before,Trial);Surface=MoveTemp(Trial.Surface);return Observed;
				};
				FSeparationResult Best{Initial,Current.Surface};
				const auto* SpanHints=SeparationHints ? SeparationHints->BySpan.Find(S.Path) : nullptr;
				const auto* Hint=SpanHints ? SpanHints->Find(T) : nullptr;
				if(Hint && Hint->ComponentMax(Lower).ComponentMin(Upper)==*Hint)
				{
					bool Allowed=false;FSurfaceResidual Check;
					++Trials;
					if(!Probe(*Hint,Check,Allowed)) return Failure(W,S,T,Check,Check.Unknown,Trials);
					if(Allowed && Check.Crossings==0) {Best.Input=*Hint;Best.Residual=MoveTemp(Check);++Reused;}
					else {WriteAt(Dest,T,Initial);Eval.InvalidatePose();if(!Eval.Seek(T)) return Failure(W,S,T,Check,TEXT("The native follower pose could not be restored for the local search."),Trials);}
				}
				if(Best.Residual.Crossings)
				{
					TOptional<FVector> SurfaceCandidate;
					FTransform Control,Basis;
					TArray<FTransform> Pivot;
					const bool Rotation=W.Component==TEXT("rotation");
					if(!Current.Surface.SeparationDirection.IsZero() && Eval.Control(Target,W.Control.Name,Control,Basis) &&
						(!Rotation || Eval.Bones(Target,{W.DrivenBone},Pivot)))
					{
						FVector BestStep=FVector::ZeroVector;double BestGain=0.;
						const FQuat World=(FTransform(FQuat::MakeFromEuler(Initial))*Basis).GetRotation();
						for(int32 A=0;A<3;++A)
						{
							FVector Unit=FVector::ZeroVector;Unit[A]=1.;
							FVector Response=Basis.TransformVector(Unit);
							if(Rotation)
							{
								const FQuat Turn=(FTransform(FQuat::MakeFromEuler(Initial+Unit*.25))*Basis).GetRotation();
								Response=FVector::CrossProduct(RotationVectorRadians(Turn*World.Inverse())/.25,Current.Surface.Witness-Pivot[0].GetLocation());
							}
							const double Gain=Response.Dot(Current.Surface.SeparationDirection);
							if(FMath::Abs(Gain)<=BestGain || FMath::Abs(Gain)<1.e-6) continue;
							const double MaxStep=Rotation ? 36. : 9.;
							const double Step=FMath::Clamp((Current.Surface.BoundsOverlapCm+.01)/Gain,-MaxStep,MaxStep);
							const double Clamped=FMath::Clamp(Initial[A]+Step,Lower[A],Upper[A])-Initial[A];
							if(FMath::IsNearlyZero(Clamped)) continue;
							BestGain=FMath::Abs(Gain);BestStep=Unit*Clamped;
						}
						if(BestGain>0.) SurfaceCandidate=Initial+BestStep;
					}
					Best=SeparateFollower(Initial,Lower,Upper,Rotation,Current.Surface,SurfaceCandidate,Probe);
				}
				Trials+=Best.Trials;
				if(!Best.bObserved || Best.Residual.Crossings)
					return Failure(W,S,T,Best.Residual,TEXT("The available bounded follower axes did not separate the measured surfaces while retaining the active endpoints and contacts."),Best.Trials);
				WriteAt(Dest,T,Best.Input);Eval.InvalidatePose();++Edited;
				if(W.JointWindows.ContainsByPredicate([T](const FWindow& R){return R.First<=T && T<=R.Last;}))
					bChangedSharedJoint=true;
				if(SeparationHints) SeparationHints->BySpan.FindOrAdd(S.Path).Add(T,Best.Input);
				// Preserve the incoming/outgoing native sample on each side of this
				// local edit. A later colliding neighbour remains available to move.
				const int32 I=Algo::LowerBound(Times,T);
				for(int32 J:{I-1,I+1}) if(Times.IsValidIndex(J) && !V.Before[Times[J]].Surface.Crossings)
				{
					FWrite Guard;const int32 At=Times[J];
					if(Inputs.Contains(At) && Prepare(W,At,Guard)) WriteAt(Guard,At,Inputs[At]);
				}
				Eval.InvalidatePose();
			}
			Review->SetNumberField(TEXT("before_pairs"),BeforePairs);Review->SetNumberField(TEXT("samples"),Times.Num());
			Review->SetNumberField(TEXT("broad_pairs"),Broad);Review->SetNumberField(TEXT("narrow_pairs"),Narrow);
			Review->SetNumberField(TEXT("skinned_vertices"),Skinned);Review->SetNumberField(TEXT("trial_seeks"),Trials);
			Review->SetNumberField(TEXT("corrected_ticks"),Edited);Review->SetNumberField(TEXT("solve_seconds"),FPlatformTime::Seconds()-Started);
			Review->SetNumberField(TEXT("reused_candidates"),Reused);
			const auto& Costs=Geometry->Costs();
			Review->SetNumberField(TEXT("geometry_setup_seconds"),Costs.Setup-StartCosts.Setup);
			Review->SetNumberField(TEXT("mesh_pose_seconds"),Costs.Pose-StartCosts.Pose);
			Review->SetNumberField(TEXT("vertex_seconds"),Costs.Vertices-StartCosts.Vertices);
			Review->SetNumberField(TEXT("pair_build_seconds"),Costs.BuildPairs-StartCosts.BuildPairs);
			Review->SetNumberField(TEXT("pair_scan_seconds"),Costs.ScanPairs-StartCosts.ScanPairs);
			Review->SetNumberField(TEXT("reused_pair_samples"),Costs.ReusedPairs-StartCosts.ReusedPairs);
			Review->SetNumberField(TEXT("total_skinned_vertices"),Costs.NewVertices-StartCosts.NewVertices);
			UE_LOG(LogTemp,Display,TEXT("UAI follower solve object=%s control=%s ticks=%d..%d seeks=%d reused=%d solve_s=%.6f"),
				*Sequence.GetName(),*W.Control.Name.ToString(),Scope.First.Value,Scope.Last.Value,Trials,Reused,FPlatformTime::Seconds()-Started);
			if(!Edited)
			{
				Review->SetStringField(TEXT("classification"),TEXT("sampled_clear"));Review->SetNumberField(TEXT("after_pairs"),0);Save(S,Review);
			}
		}
	}
	const bool AnyWrites=Verification.ContainsByPredicate([](const FVerify& V){return V.Review->GetNumberField(TEXT("corrected_ticks"))>0.;});
	if(!AnyWrites) return true;
	for(const auto& V:Verification)
	{
		const double Started=FPlatformTime::Seconds();
		for(const auto& B:V.Before)
		{
			FSample P;
			if(!Observe(*V.W,B.Key,*V.Geometry,P)) return Failure(*V.W,V.S,B.Key,P.Surface,P.Surface.Unknown,0);
			if(P.Surface.Crossings || !Preserves(*V.W,B.Key,B.Value,P))
				return Failure(*V.W,V.S,B.Key,P.Surface,TEXT("Final native evaluation still intersects or changes a protected endpoint after local separation."),0);
		}
		V.Review->SetStringField(TEXT("classification"),TEXT("sampled_clear"));V.Review->SetNumberField(TEXT("after_pairs"),0);
		V.Review->SetNumberField(TEXT("verification_seconds"),FPlatformTime::Seconds()-Started);
		Save(V.S,V.Review);
	}
	return true;
}
bool Run(UUeAgentSequenceAnimationData& Data,ULevelSequence* BeforeMovieSceneEdit,bool bSourceChanged,
	const Authoring::Timeline::FBoundedTranslationEdit* Translation)
	{
		if (!Collect()) return false;
		TSet<FString> FollowPaths;
		for(const auto& W:Work) for(const auto& S:W.Spans)
		{
			if(S.Mode==TEXT("follow")) FollowPaths.Add(S.Path);
			else if(S.Reference!=TEXT("control_local") && (W.Component==TEXT("position") || W.Component==TEXT("rotation")))
				Anchors.Add({W.Target,W.Control.Name,W.DrivenBone,W.Component,S});
		}
		for(const auto& Old:Data.FollowObservations) if(FollowPaths.Contains(Old.Key)) FollowReviews.Add(Old.Key,Old.Value);
		if (BeforeMovieSceneEdit && !CheckMixedInputs(*BeforeMovieSceneEdit,Data)) return false;
		TSet<int32> Generated,Retained;
		for (int32 I=0;I<Data.Generated.Num();++I)
		{
			bool Matches=false;
			if (!VerifyPatch(Targets,Data.Generated[I],Error,bSourceChanged,&Matches)) return false;
			if (Matches) Generated.Add(I);
		}
		TMap<int32,TArray<FWindow>> Partial;
		bool StaleReview=false;
		for(const auto& Entry:Data.FollowObservations) if(Entry.Value.Contains(TEXT("\"stale_first_tick\""))) {StaleReview=true;break;}
		if ((bSourceChanged || StaleReview || Translation) && (!BeforeMovieSceneEdit || Translation))
		{
			FObject Previous;
			if (FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Data.SourceJson),Previous))
			{
				const bool Restricted=RestrictToSourceChanges(Previous,Data,Generated,Retained,Partial,Translation);
				if (Translation) UE_LOG(LogTemp,Display,TEXT("UAI Sequence mixed translation binding=%s channel=%s first_tick=%d last_tick=%d restricted=%d"),
					*Translation->Binding,*Translation->Channel,Translation->FirstTick,Translation->LastTick,Restricted ? 1 : 0);
			}
		}
		RetainLocalWindows(Data,Generated,Retained);
		if (!Data.Generated.IsEmpty())
			UE_LOG(LogTemp,Display,TEXT("UAI Sequence motion retained_local_axes=%d prior_axes=%d"),Retained.Num(),Data.Generated.Num());
		for (int32 I=0;I<Data.Generated.Num();++I)
		{
			const auto& P=Data.Generated[I];
			if (Retained.Contains(I)) {NewPatches.Add(P); continue;}
			UMovieSceneControlRigParameterSection* Owner=nullptr; auto* C=Axis(Targets,P,Owner); Touch(*C,*Owner);
			if (const auto* Cuts=Partial.Find(I))
			{
				int64 Next=P.First.Value;
				for(const FWindow& Cut:*Cuts)
				{
					if (Next<Cut.First.Value) NewPatches.Add(SlicePatch(P,FFrameNumber(int32(Next)),Cut.First-1));
					const auto Changed=SlicePatch(P,Cut.First,Cut.Last);
					Replace(*C,Cut.First,Cut.Last,Changed.OriginalTimes,Changed.OriginalValues);
					Next=int64(Cut.Last.Value)+1;
				}
				if (Next<=P.Last.Value) NewPatches.Add(SlicePatch(P,FFrameNumber(int32(Next)),P.Last));
				continue;
			}
			Replace(*C,P.First,P.Last,P.OriginalTimes,P.OriginalValues);
		}
		TSet<int32> Solved;
		TArray<TSet<int32>> Dependencies;
		Dependencies.SetNum(Work.Num());
		for (int32 I=0;I<Work.Num();++I)
		{
			const auto& W=Work[I];
			const auto Parents=W.Target->Rig->GetHierarchy()->GetParents(W.Control,true);
			for (const auto& S:W.Spans)
			{
				if (S.Reference==TEXT("control_local")) continue;
				for (int32 J=0;J<Work.Num();++J)
				{
					if (I==J) continue;
					const auto& Driver=Work[J];
					const bool Explicit=S.Reference==Driver.Control.Name.ToString() || S.Reference==Driver.Target->Alias+TEXT("/")+Driver.Control.Name.ToString();
					const bool NativeParent=W.Target==Driver.Target && Parents.Contains(Driver.Control);
					if ((Explicit || NativeParent) && Driver.Spans.ContainsByPredicate([&](const FSpan& Candidate)
						{return Candidate.Window.Last>=S.Window.First && Candidate.Window.First<=S.Window.Last;}))
						Dependencies[I].Add(J);
				}
			}
		}
		while (Solved.Num()<Work.Num())
		{
			const int32 Before=Solved.Num();
			for (int32 I=0; I<Work.Num();++I)
			{
				if (Solved.Contains(I)) continue;
				bool Ready=true;
				for (const int32 J:Dependencies[I]) if (!Solved.Contains(J)) {Ready=false; break;}
				if (!Ready) continue;
				if (!ApplyWork(Work[I])) return false;
				Solved.Add(I);
			}
			if (Before==Solved.Num()) return Fail(Error,TEXT("animation_reference_cycle"),TEXT("The motion references form a dependency cycle."),TEXT("/targets"));
		}
		if (!RefineContacts() || !ProjectNativeChains()) return false;
		FJointTicks Misses;
		if(!CheckJointGoals(&Misses)) return false;
		if(!Misses.IsEmpty() && (!ProjectNativeChains(&Misses) || !CheckJointGoals(nullptr))) return false;
		bool bCollisionChangedSharedJoint=false;
		if(!AvoidFollowerCollisions(bCollisionChangedSharedJoint) || (bCollisionChangedSharedJoint && !CheckJointGoals(nullptr))) return false;
		if (!Retained.IsEmpty() || !Partial.IsEmpty())
			for (const auto& Previous:Data.ModelVersions) if (!Versions.Contains(Previous.Key)) Versions.Add(Previous.Key,Previous.Value);
		Data.Generated=MoveTemp(NewPatches); Data.ModelVersions=MoveTemp(Versions);Data.FollowObservations=MoveTemp(FollowReviews);Success=true;
		for(const auto& Notice:FollowNotices) UeAgentAuthoringDiagnostics::ReportAuthoringObservation(Notice);
		return true;
	}
};
}
bool Generate(ULevelSequence& Sequence,const FObject& Document,UUeAgentSequenceAnimationData& Data,Contract::FDiagnostic& Error,
	ULevelSequence* BeforeMovieSceneEdit,bool bSourceChanged,FSeparationHints* Hints,const Authoring::Timeline::FBoundedTranslationEdit* Translation)
{
	FSolver Solve(Sequence,Document,Error);
	Solve.SeparationHints=Hints;
	return Solve.Run(Data,BeforeMovieSceneEdit,bSourceChanged,Translation);
}
void CollectGeneratedKeyRanges(ULevelSequence& Sequence,Authoring::Timeline::FMovieSceneFloatKeyRanges& Ranges)
{
	const auto* Data=Cast<UUeAgentSequenceAnimationData>(Sequence.GetAssetUserDataOfClass(UUeAgentSequenceAnimationData::StaticClass()));
	if (!Data || Data->Generated.IsEmpty()) return;
	TArray<FRigTarget> Targets;
	Discover(Sequence,Targets);
	for (const auto& Patch:Data->Generated)
	{
		UMovieSceneControlRigParameterSection* Owner=nullptr;
		if (const auto* Channel=Axis(Targets,Patch,Owner))
			Ranges.Channels.FindOrAdd(Channel).Add(TRange<FFrameNumber>(TRangeBound<FFrameNumber>::Inclusive(Patch.First),TRangeBound<FFrameNumber>::Inclusive(Patch.Last)));
	}
}
bool VerifyTracks(ULevelSequence& Sequence,const UUeAgentSequenceAnimationData& Data,Contract::FDiagnostic& Error)
{
	TArray<FRigTarget> Targets; Discover(Sequence,Targets);
	for (const auto& P:Data.Generated) if (!VerifyPatch(Targets,P,Error)) return false;
	return true;
}
}
