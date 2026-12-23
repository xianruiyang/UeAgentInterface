#include "Domains/Animation/BoneAuthoring/Output/UeAgentPhysicalObjectTracks.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "UeAgentAssetEdit.h"
#include "DomainAdapters/Sequence/UeAgentSequenceAnimationData.h"
#include "Algo/BinarySearch.h"
#include "Channels/MovieSceneDoubleChannel.h"
#include "Components/SceneComponent.h"
#include "GameFramework/Actor.h"
#include "LevelSequence.h"
#include "LevelSequencePlayer.h"
#include "MovieScene.h"
#include "MovieSceneBinding.h"
#include "MovieSceneObjectBindingID.h"
#include "Tracks/MovieScene3DTransformTrack.h"
#include "Sections/MovieScene3DTransformSection.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Output
{
namespace ObjectMotion
{
static FTransform Native(FTransform Pose)
{
	Pose.ScaleTranslation(100.);
	return Pose;
}

static FTransform Parent(const Dynamics::FScene& Scene,const Input::FFrozenTime& Time,const Input::FFrozenPose& Pose)
{
	if (Pose.ParentPath.IsEmpty()) return FTransform::Identity;
	// Overlay only physical parents. A prescribed parent and its socket
	// have already been evaluated on the real native sequence clock.
	for (const auto& P:Scene.Sites)
	{
		if (P.Mode!=Dynamics::EBase::Free) continue;
		const auto* Other=Time.Poses.Find(P.Skeleton?P.Alias:P.Output);
		if (!Other || Other->NodePath!=Pose.ParentPath) continue;
		const int32* Bone=P.Nodes.Find(Pose.ParentSocket);
		if (P.Skeleton)
		{
			// Free skeleton motion lives in the root bone track. It never
			// drives the component transform a second time.
			if (Bone) return Native(Scene.Step.World[*Bone]);
			continue;
		}
		const auto Socket=Pose.TrackParent.GetRelativeTransform(Other->BindingWorld);
		return Socket*Native(Scene.Step.World[P.Base]);
	}
	return Pose.TrackParent;
}

static FTransform Relative(const FTransform& World,const FTransform& Parent,uint8 Abs)
{
	auto L=World.GetRelativeTransform(Parent);
	if (Abs&1) L.SetLocation(World.GetLocation());
	if (Abs&2) L.SetRotation(World.GetRotation());
	if (Abs&4) L.SetScale3D(World.GetScale3D());
	return L;
}

static bool Failure(const FObjectChannel& C,AssetEdit::FIssue& Issue,FString Why)
{
	Issue={TEXT("animation_object_track"),MoveTemp(Why),{TEXT("physics_scene"),TEXT("participants"),C.Source,TEXT("output")}};
	Issue.File=TEXT("animation.hjson");
	return false;
}
}

FTransform FObjectTracks::ComponentWorld(const Dynamics::FScene& Scene,const Input::FFrozenTime& Frame,const FString& Alias)
{
	const auto& Pose=Frame.Poses.FindChecked(Alias);
	const auto Parent=ObjectMotion::Parent(Scene,Frame,Pose);
	if (Parent.Equals(Pose.TrackParent,1.e-10)) return Pose.ComponentWorld;
	const auto& Original=Pose.BindingWorld;
	auto Binding=Original.GetRelativeTransform(Pose.TrackParent)*Parent;
	if (Pose.Absolute&1) Binding.SetLocation(Original.GetLocation());
	if (Pose.Absolute&2) Binding.SetRotation(Original.GetRotation());
	if (Pose.Absolute&4) Binding.SetScale3D(Original.GetScale3D());
	return Pose.ComponentWorld.GetRelativeTransform(Original)*Binding;
}

bool FObjectTracks::Bind(Dynamics::FScene& Scene)
{
	Rate=Scene.Snap.Clock.Tick;
	for (int I=0;I<Scene.Sites.Num();++I)
	{
		const auto& Site=Scene.Sites[I];
		if (Site.Skeleton || Site.Mode!=Dynamics::EBase::Free) continue;
		const auto* Binding=Scene.Snap.Bindings.Find(Site.Output);
		if (!Binding) return Scene.Bad(Site.Alias,TEXT("output"),TEXT("No native transform binding: ")+Site.Output);
		if (Items.ContainsByPredicate([&](const auto& It){return It.Id==Binding->Id;}) ||
			(Site.Output!=Site.Alias && Scene.Index.Contains(Site.Output)))
			return Scene.Bad(Site.Alias,TEXT("output"),TEXT("This output would overwrite another participating binding: ")+Site.Output);
		auto& C=Items.AddDefaulted_GetRef();
		C.Site=I;
		C.Source=Site.Alias;
		C.Target=Site.Output;
		C.Id=Binding->Id;
	}
	return true;
}

bool FObjectTracks::Emit(Dynamics::FScene& Scene,Input::FRational Time)
{
	const auto* Frame=Scene.Snap.Times.Find(Time);
	if (Items.IsEmpty() || !Frame) return true; // an internal event is not an output sample
	Input::FRational T;
	FFrameTime Tick;
	if (!Scene.Snap.Clock.AtRate(Time,Rate,T) || !T.ToNativeFrame(Tick))
		return Scene.Bad({},TEXT("output"),TEXT("The transform sample is outside the native frame range."));
	const auto Key=Tick.RoundToFrame();
	if (Items[0].Ticks.IsEmpty())
	{
		for (const auto& Site:Scene.Sites)
		{
			if (Site.Mode==Dynamics::EBase::Prescribed) continue;
			if (!Site.Skeleton && (Site.Mode!=Dynamics::EBase::Free || Site.Alias!=Site.Output)) continue;
			const auto* Pose=Frame->Poses.Find(Site.Alias);
			if (!Pose) continue;
			const auto Written=Site.Skeleton ? ComponentWorld(Scene,*Frame,Site.Alias) :
				ObjectMotion::Native(Scene.Step.World[Site.Base]);
			Entries.Add(Site.Id,FEntry{Key,ObjectMotion::Native(Site.Original),Written});
		}
	}
	for (auto& C:Items)
	{
		const auto* Pose=Frame->Poses.Find(C.Target);
		if (!Pose) return ObjectMotion::Failure(C,Scene.Issue,TEXT("The parent is unavailable at the selected key."));
		const auto Parent=ObjectMotion::Parent(Scene,*Frame,*Pose);
		const auto World=ObjectMotion::Native(Scene.Step.World[Scene.Sites[C.Site].Base]);
		if ((Pose->Absolute&5)!=5 && Parent.GetScale3D().GetAbsMin()<=UE_SMALL_NUMBER)
			return ObjectMotion::Failure(C,Scene.Issue,TEXT("The transform parent has a singular scale."));
		const auto Local=ObjectMotion::Relative(World,Parent,Pose->Absolute);
		if (!C.Ticks.IsEmpty() && C.Ticks.Last()==Key)
		{
			if (!C.Local.Last().Equals(Local,1.e-7))
				return ObjectMotion::Failure(C,Scene.Issue,TEXT("Different object samples occupy the same native tick. Increase the sequence tick resolution."));
			continue;
		}
		C.Ticks.Add(Key);
		C.Local.Add(Local);
		C.World.Add(World);
		C.MaxTimeError=FMath::Max(C.MaxTimeError,FMath::Abs(Key.Value-T.AsDouble())/Rate.AsDecimal());
	}
	return true;
}

FTransform FObjectChannel::SampleWorld(FFrameTime Tick) const
{
	const int Right=Algo::UpperBound(Ticks,Tick.FloorToFrame());
	if (Right<1) return World[0];
	if (Right>=Ticks.Num()) return World.Last();
	const int Left=Right-1;
	const double A=(Tick.AsDecimal()-Ticks[Left].Value)/double(Ticks[Right].Value-Ticks[Left].Value);
	return FTransform(FQuat::Slerp(World[Left].GetRotation(),World[Right].GetRotation(),A),
		FMath::Lerp(World[Left].GetLocation(),World[Right].GetLocation(),A),
		FMath::Lerp(World[Left].GetScale3D(),World[Right].GetScale3D(),A));
}

bool FObjectTracks::Install(ULevelSequence& Sequence,AssetEdit::FIssue& Issue) const
{
	auto* Scene=Sequence.GetMovieScene();
	for (const auto& C:Items)
	{
		auto Fail=[&](FString M){return ObjectMotion::Failure(C,Issue,MoveTemp(M));};
		const auto* Binding=Scene?Scene->FindBinding(C.Id):nullptr;
		if (!Binding || Scene->GetTickResolution()!=Rate || C.Ticks.IsEmpty() || C.Ticks.Last().Value==MAX_int32)
			return Fail(TEXT("Missing transform binding, keys or matching tick resolution for ")+C.Target);
		// The terminal key drives interpolation from the left. Its tick
		// belongs to the next interval, matching FTimeWindow::Contains.
		const auto Begin=C.Ticks[0],End=C.Ticks.Last();
		if (Begin==End) continue;
		const TRange<FFrameNumber> Span(Begin,End);
		UMovieScene3DTransformTrack* Track=nullptr;
		for (auto* T:Binding->GetTracks())
		{
			auto* X=Cast<UMovieScene3DTransformTrack>(T);
			if (!X || X->IsEvalDisabled()) continue;
			if (Track) return Fail(TEXT("Ambiguous native transform tracks for ")+C.Target);
			Track=X;
		}
		if (!Track)
		{
			Track=Scene->AddTrack<UMovieScene3DTransformTrack>(C.Id);
			if (!Track) return Fail(TEXT("Could not allocate transform track for ")+C.Target);
			Track->SetPropertyNameAndPath(TEXT("Transform"),TEXT("Transform"));
		}
		// Retain the real keys, tangents and extrapolation on both sides.
		const auto Sections=Track->GetAllSections();
		for (auto* S:Sections)
		{
			if (!S || !S->IsActive() || !S->GetRange().Overlaps(Span)) continue;
			if (S->IsLocked()) return Fail(TEXT("Unlock the selected native transform section on ")+C.Target);
			if (!S->HasEndFrame() || S->GetExclusiveEndFrame()>End)
				if (!S->SplitSection(FQualifiedFrameTime(End,Rate),false)) return Fail(TEXT("Cannot preserve the trailing transform section."));
			if (!S->HasStartFrame() || S->GetInclusiveStartFrame()<Begin)
			{
				S=S->SplitSection(FQualifiedFrameTime(Begin,Rate),false);
				if (!S) return Fail(TEXT("Cannot preserve the leading transform section."));
			}
			Track->RemoveSection(*S);
		}
		auto* S=Cast<UMovieScene3DTransformSection>(static_cast<UMovieSceneTrack*>(Track)->CreateNewSection());
		if (!S) return Fail(TEXT("No native transform section."));
		S->SetRange(Span);
		S->SetUseQuaternionInterpolation(true);
		const auto Channels=S->GetChannelProxy().GetChannels<FMovieSceneDoubleChannel>();
		if (Channels.Num()<9) return Fail(TEXT("The transform section lacks nine native channels."));
		FVector Last=FVector::ZeroVector;
		for (int I=0;I<C.Local.Num();++I)
		{
			const auto& P=C.Local[I];
			// FQuat::Rotator snaps a band around +/-90 degrees to the pole.
			// Small physical deflections in that band carry actual angular
			// momentum. Read pitch with atan2 from the orthonormal axes and
			// recover the residual roll, including for an exactly vertical axis.
			FVector R=P.ToMatrixNoScale().Rotator().Euler();
			if (I) for (int K=0;K<3;++K) R[K]=Last[K]+FMath::UnwindDegrees(R[K]-Last[K]);
			Last=R;
			for (int K=0;K<3;++K)
			{
				Channels[K]->AddLinearKey(C.Ticks[I],P.GetLocation()[K]);
				Channels[K+3]->AddLinearKey(C.Ticks[I],R[K]);
				Channels[K+6]->AddLinearKey(C.Ticks[I],P.GetScale3D()[K]);
			}
		}
		Track->AddSection(*S);
		Track->MarkAsChanged();
		Scene->MarkAsChanged();
	}
	if (auto* Data=Cast<UUeAgentSequenceAnimationData>(Sequence.GetAssetUserDataOfClass(UUeAgentSequenceAnimationData::StaticClass())))
	{
		Data->Modify();
		for (const auto& KV:Entries)
		{
			auto& Record=Data->PhysicalEntries.FindOrAdd(KV.Key);
			Record.Tick=KV.Value.Tick;
			Record.Rate=Rate;
			Record.Before=KV.Value.Before;
			Record.Written=KV.Value.Written;
		}
	}
	return true;
}

bool FObjectTracks::Verify(ULevelSequence& Sequence,AssetEdit::FIssue& Issue) const
{
	const auto* Scene=Sequence.GetMovieScene();
	const auto* SourceData=Cast<UUeAgentSequenceAnimationData>(Sequence.GetAssetUserDataOfClass(UUeAgentSequenceAnimationData::StaticClass()));
	for (const auto& KV:Entries)
	{
		const auto* E=SourceData?SourceData->PhysicalEntries.Find(KV.Key):nullptr;
		if (!E || E->Tick!=KV.Value.Tick || E->Rate!=Rate ||
			!E->Before.Equals(KV.Value.Before,1.e-7) || !E->Written.Equals(KV.Value.Written,1.e-7))
			return ObjectMotion::Failure(Items[0],Issue,TEXT("Missing physical entry after native publication."));
	}
	for (const auto& C:Items)
	{
		if (C.Ticks.Num()<2) continue;
		auto Fail=[&](const FString& Detail){return ObjectMotion::Failure(C,Issue,TEXT("Native transform readback for ")+C.Target+TEXT(": ")+Detail);};
		const auto* Binding=Scene?Scene->FindBinding(C.Id):nullptr;
		if (!Binding || Scene->GetTickResolution()!=Rate) return Fail(TEXT("binding or clock changed"));
		const TRange<FFrameNumber> Span(C.Ticks[0],C.Ticks.Last());
		const UMovieScene3DTransformSection* Section=nullptr;
		for (const auto* Track:Binding->GetTracks())
		{
			if (!Track->IsA<UMovieScene3DTransformTrack>() || Track->IsEvalDisabled()) continue;
			for (const auto* S:Track->GetAllSections())
			{
				if (!S || !S->IsActive() || !S->GetRange().Overlaps(Span)) continue;
				if (Section || S->GetRange()!=Span) return Fail(TEXT("overlapping or different transform range"));
				Section=Cast<UMovieScene3DTransformSection>(S);
			}
		}
		if (!Section || !Section->GetUseQuaternionInterpolation()) return Fail(TEXT("missing quaternion transform section"));
		auto Channels=Section->GetChannelProxy().GetChannels<FMovieSceneDoubleChannel>();
		if (Channels.Num()<9) return Fail(TEXT("missing transform channels"));
		for (int D=0;D<9;++D)
		{
			const auto Data=Channels[D]->GetData();
			if (Data.GetTimes().Num()!=C.Ticks.Num()) return Fail(TEXT("sample count changed"));
			for (int I=0;I<C.Ticks.Num();++I)
				if (Data.GetTimes()[I]!=C.Ticks[I] || Data.GetValues()[I].InterpMode!=RCIM_Linear)
					return Fail(TEXT("key times or interpolation changed"));
		}
		auto Triple=[&](int D,int I)
		{
			return FVector(Channels[D]->GetData().GetValues()[I].Value,Channels[D+1]->GetData().GetValues()[I].Value,
				Channels[D+2]->GetData().GetValues()[I].Value);
		};
		for (int I=0;I<C.Ticks.Num();++I)
		{
			const FTransform Recorded(FQuat::MakeFromEuler(Triple(3,I)),Triple(0,I),Triple(6,I));
			if (!Recorded.IsValid() || !Recorded.Equals(C.Local[I],1.e-7))
				return Fail(FString::Printf(TEXT("local transform changed at tick %d (%.9g cm, %.9g rad, scale %.9g)"),C.Ticks[I].Value,
					FVector::Distance(Recorded.GetLocation(),C.Local[I].GetLocation()),
					Recorded.GetRotation().AngularDistance(C.Local[I].GetRotation()),
					FVector::Distance(Recorded.GetScale3D(),C.Local[I].GetScale3D())));
		}
	}
	return true;
}

void FObjectTracks::Observe(ULevelSequencePlayer& Player,FFrameTime Tick,FJsonObject& Frame) const
{
	TArray<TSharedPtr<FJsonValue>> Read;
	for (const auto& C:Items)
	{
		if (C.Ticks.IsEmpty() || Tick<FFrameTime(C.Ticks[0]) || Tick>=FFrameTime(C.Ticks.Last())) continue;
		auto O=MakeShared<FJsonObject>();
		O->SetStringField(TEXT("source"),C.Source);
		O->SetStringField(TEXT("binding"),C.Target);
		const auto Bound=Player.GetBoundObjects(FMovieSceneObjectBindingID(C.Id));
		UObject* Object=Bound.Num()==1 ? Bound[0]:nullptr;
		auto* Actor=Cast<AActor>(Object);
		const auto* Node=Actor?Actor->GetRootComponent():Cast<USceneComponent>(Object);
		O->SetBoolField(TEXT("measured"),Node!=nullptr);
		if (Node)
		{
			const auto& Actual=Node->GetComponentTransform();
			const auto Expected=C.SampleWorld(Tick);
			const auto X=Actual.GetLocation();
			O->SetArrayField(TEXT("position_cm"),{MakeShared<FJsonValueNumber>(X.X),MakeShared<FJsonValueNumber>(X.Y),MakeShared<FJsonValueNumber>(X.Z)});
			O->SetNumberField(TEXT("position_error_cm"),FVector::Dist(Expected.GetLocation(),X));
			O->SetNumberField(TEXT("angle_error_rad"),Actual.GetRotation().AngularDistance(Expected.GetRotation()));
			O->SetNumberField(TEXT("scale_error"),(Actual.GetScale3D()-Expected.GetScale3D()).Size());
		}
		Read.Add(MakeShared<FJsonValueObject>(O));
	}
	if (Read.Num()) Frame.SetArrayField(TEXT("physical_objects"),MoveTemp(Read));
}

TSharedPtr<FJsonObject> FObjectTracks::Describe() const
{
	auto Summary=MakeShared<FJsonObject>();
	for (const auto& C:Items)
	{
		auto R=MakeShared<FJsonObject>();
		R->SetStringField(TEXT("binding"),C.Target);
		R->SetNumberField(TEXT("samples"),C.Ticks.Num());
		R->SetNumberField(TEXT("tick_error_s"),C.MaxTimeError);
		if (C.Ticks.Num())
		{
			R->SetNumberField(TEXT("first_tick"),C.Ticks[0].Value);
			R->SetNumberField(TEXT("last_tick"),C.Ticks.Last().Value);
		}
		Summary->SetObjectField(C.Source,R);
	}
	return Summary;
}
}
