#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Misc/ScopeExit.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneSelectedSource.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputScene.h"
#include "DomainAdapters/Sequence/UeAgentSequenceAnimationEvaluation.h"
#include "DomainAdapters/Sequence/UeAgentSequenceAnimationData.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentSkeletonDefinition.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationSource.h"
#include "Algo/BinarySearch.h"
#include "Animation/AnimInstance.h"
#include "Animation/AnimSequence.h"
#include "Animation/Skeleton.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/Level.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "Sections/MovieSceneSkeletalAnimationSection.h"
#include "Tracks/MovieSceneSkeletalAnimationTrack.h"

namespace UE::UAI::BoneAuthoring::Input
{
DEFINE_LOG_CATEGORY_STATIC(LogUaiBoneInput, Log, All);
namespace
{
using FSection = UMovieSceneSkeletalAnimationSection;
struct FNativePlan
{
	FGuid Id;
	USkeletalMesh* Mesh = nullptr;
	TArray<FSection*> Sections;
	TSet<FGuid> TrackBindings;
};
// Optional native diagnostics compare only the selected registered components and requested parent chains.
struct FObservedState
{
	TWeakObjectPtr<USkeletalMeshComponent> Component;
	FTransform World;
	EAnimationMode::Type Mode = EAnimationMode::AnimationBlueprint;
	TArray<int32> Indices;
	TArray<FTransform> Local;
	int32 WorldActors = 0;
	bool Dirty = false;
	static int32 ActorCount(const USkeletalMeshComponent& C)
	{
		int32 Count = 0;
		for (const auto& Actor : C.GetWorld()->PersistentLevel->Actors)
			if (IsValid(Actor.Get()))
				++Count;
		return Count;
	}
	void Read(USkeletalMeshComponent& C, const FFrozenBinding& B)
	{
		Component = &C;
		World = C.GetComponentTransform();
		Mode = C.GetAnimationMode();
		WorldActors = ActorCount(C);
		Dirty = C.GetWorld()->GetPackage()->IsDirty();
		const auto Pose = C.GetBoneSpaceTransformsView();
		for (const auto& Bone : B.Skeleton.Bones)
			if (Pose.IsValidIndex(Bone.MeshIndex))
			{
				Indices.Add(Bone.MeshIndex);
				Local.Add(Pose[Bone.MeshIndex]);
			}
	}
	void Compare() const
	{
		auto* C = Component.Get();
		if (!C)
			return;
		const auto Pose = C->GetBoneSpaceTransformsView();
		int32 Changed = 0;
		for (int32 I = 0; I < Indices.Num(); ++I)
			if (!Pose.IsValidIndex(Indices[I]) || !Local[I].Equals(Pose[Indices[I]], 1.e-6))
				++Changed;
		UE_LOG(LogUaiBoneInput, Verbose,
		       TEXT("restored component=%s world=%d mode=%d changed_local=%d/%d actor_delta=%d dirty_same=%d"),
		       *C->GetName(), World.Equals(C->GetComponentTransform(), 1.e-6), Mode == C->GetAnimationMode(), Changed,
		       Local.Num(), ActorCount(*C) - WorldActors, Dirty == C->GetWorld()->GetPackage()->IsDirty());
	}
};
bool ErrorOut(FString& Error, FString Message)
{
	Error = MoveTemp(Message);
	return false;
}
bool SectionBound(const TRangeBound<FFrameNumber>& Bound, bool Lower, const FFrameRate& Rate, TOptional<FRational>& Out)
{
	if (Bound.IsOpen())
		return true;
	const int64 N = int64(Bound.GetValue().Value) + (Lower ? Bound.IsExclusive() : Bound.IsInclusive());
	FRational Seconds;
	if (!FRational{N, 1}.Scale(Rate.Denominator, Rate.Numerator, Seconds))
		return false;
	Out = Seconds;
	return true;
}
bool Prepare(ULevelSequence& Sequence, Source::FBindings& Native, const FBindingRequest& R, const FTimeWindow& Window,
             const FFrameRate& Rate, FFrozenBinding& Frozen, FNativePlan& Plan, FString& Error)
{
	auto* B = Native.Find(R.Alias);
	if (!B || !B->Object)
		return ErrorOut(Error, TEXT("Binding cannot be resolved: ") + R.Alias);
	Frozen.Id = Plan.Id = B->Id;
	if (const auto* Data=Cast<UUeAgentSequenceAnimationData>(Sequence.GetAssetUserDataOfClass(UUeAgentSequenceAnimationData::StaticClass())))
		if (const auto* Last=Data->PhysicalEntries.Find(B->Id); Last && Last->Rate==Rate)
		{
			Frozen.ProjectedTick=Last->Tick;
			Frozen.EntryBefore=Last->Before;
			Frozen.EntryWritten=Last->Written;
		}
	Frozen.bReferenceBase = R.bReferenceBase;
	Frozen.Component = B->Component ? B->Component->GetPathName() : B->Object->GetPathName();
	Plan.Mesh = B->Mesh;
	if (B->Mesh)
		Frozen.Mesh = B->Mesh->GetPathName();
	if (R.Bones.IsEmpty())
		return true;
	if (!B->Mesh || !B->Mesh->GetSkeleton())
		return ErrorOut(Error, TEXT("Binding has no unique skeletal mesh: ") + R.Alias);
	AssetEdit::FIssue Issue;
	if (!R.Definition.IsEmpty())
	{
		auto* Def = Source::SelectedDefinition(R.Definition,Issue);
		if (!Def || !FCompiledSkeletonDefinition::Compile(*Def, B->Mesh, R.Bones, Frozen.Skeleton, Issue))
			return ErrorOut(Error, TEXT("Binding definition: ") + R.Alias + TEXT(". ") + Issue.Message);
	}
	else if (!FCompiledSkeletonDefinition::Compile(*B->Mesh->GetSkeleton(), nullptr, B->Mesh, FJsonObject{}, R.Bones,
	                                               Frozen.Skeleton, Issue))
		return ErrorOut(Error, Issue.Message);
	auto* Scene = Sequence.GetMovieScene();
	auto* Poss = Scene->FindPossessable(B->Id);
	const FGuid Parent = Poss ? Poss->GetParent() : FGuid{};
	for (const auto& NativeBinding : Scene->GetBindings())
	{
		const auto Id = NativeBinding.GetObjectGuid();
		auto* Child = Scene->FindPossessable(Id);
		if (Id != B->Id && Id != Parent && (!Child || Child->GetParent() != B->Id))
			continue;
		for (auto* BaseTrack : NativeBinding.GetTracks())
		{
			auto* Track = Cast<UMovieSceneSkeletalAnimationTrack>(BaseTrack);
			if (!Track || Track->IsEvalDisabled())
				continue;
			if (Id != B->Id)
			{
				auto* Entry = Native.Entries.FindByPredicate([&](const auto& E) { return E.Id == Id; });
				if (!Entry)
					continue;
				Native.Resolve(*Entry);
				if (Entry->Component != B->Component)
					continue;
			}
			for (auto* S : Track->GetAllSections())
			{
				auto* Section = Cast<FSection>(S);
				if (!Section || !Section->IsActive() || Track->IsRowEvalDisabled(Section->GetRowIndex()))
					continue;
				FNativeSection Span;
				if (!SectionBound(S->GetRange().GetLowerBound(), true, Rate, Span.Begin) ||
				    !SectionBound(S->GetRange().GetUpperBound(), false, Rate, Span.End))
					return ErrorOut(Error, TEXT("Section time exceeds the clock."));
				// Include touching endpoints for one-sided boundaries and the new section at the right edge.
				if ((Span.Begin && Window.End < *Span.Begin) || (Span.End && *Span.End < Window.Begin))
					continue;
				if (Section->Params.Animation)
					Span.Source = Section->Params.Animation->GetPathName();
				Plan.Sections.Add(Section);
				Plan.TrackBindings.Add(Id);
				Frozen.Sections.Add(MoveTemp(Span));
			}
		}
	}
	return true;
}
void SettlePlayableClips(const TMap<FString, FNativePlan>& Plans, const FInputSnapshot& Input,
                         TConstArrayView<FRational> Times,TSet<UAnimSequence*>& Visited)
{
	for (const auto& Pair : Plans)
	{
		const auto& Binding = Input.Bindings[Pair.Key];
		for (int32 I = 0; I < Pair.Value.Sections.Num(); ++I)
		{
			const auto* Section = Pair.Value.Sections[I];
			auto* Clip = Cast<UAnimSequence>(Section->Params.Animation);
			if (!Clip || Visited.Contains(Clip))
				continue;
			const auto& Span = Binding.Sections[I];
			const int32 First = Span.Begin ? Algo::LowerBound(Times, *Span.Begin) : 0;
			if (!Times.IsValidIndex(First) || !Span.ActiveAt(Times[First]))
				continue;
			Visited.Add(Clip);
			// Editor playback can otherwise use raw data on the first seek and compressed data on the next.
			const bool bTrace = UE_LOG_ACTIVE(LogUaiBoneInput, Verbose);
			const int32 Bytes = bTrace ? Clip->GetApproxBoneCompressedSize() : 0;
			const bool bVirtualBonesMatch =
			    bTrace && Clip->GetSkeleton() && Clip->GetSkeletonVirtualBoneGuid() == Clip->GetSkeleton()->GetVirtualBoneGuid();
			const double Start = FPlatformTime::Seconds();
			// The native manager filters its registered tasks by this object. A valid empty track map alone
			// does not establish that the platform compression result has been published.
			Clip->WaitOnExistingCompression();
			UE_LOG(LogUaiBoneInput, Verbose,
			       TEXT("clip=%s compressed_bytes=%d->%d virtual_bones_match=%d->%d wait_s=%.6f"),
			       *Clip->GetName(), Bytes, Clip->GetApproxBoneCompressedSize(), bVirtualBonesMatch,
			       Clip->GetSkeleton() && Clip->GetSkeletonVirtualBoneGuid() == Clip->GetSkeleton()->GetVirtualBoneGuid(),
			       FPlatformTime::Seconds() - Start);
		}
	}
}
bool Sample(DomainAdapters::Sequence::Animation::FSequenceEvaluation& Player, const FNativePlan& Plan,
            const FFrozenBinding& Binding, const FRational& Seconds, FFrameTime Tick, FFrameRate Rate, FFrozenPose& Out,
            UObject*& Object,
            FString& Error)
{
	Object = Player.BoundObject(Plan.Id);
	if (!Object)
		return ErrorOut(Error, TEXT("The native player did not resolve a unique object at this time."));
	if (auto* Actor = Cast<AActor>(Object))
		Out.BindingWorld = Actor->GetActorTransform();
	else if (auto* Component = Cast<USceneComponent>(Object))
		Out.BindingWorld = Component->GetComponentTransform();
	else
		return ErrorOut(Error, TEXT("The bound object has no scene transform."));
	const auto* ActorOwner=Cast<AActor>(Object);
	const auto* Node=ActorOwner?ActorOwner->GetRootComponent():Cast<USceneComponent>(Object);
	if (Node)
	{
		Out.NodePath=Node->GetPathName();
		Out.Absolute=(Node->IsUsingAbsoluteLocation()?1:0)|(Node->IsUsingAbsoluteRotation()?2:0)|(Node->IsUsingAbsoluteScale()?4:0);
		if (const auto* Parent=Node->GetAttachParent())
		{
			Out.ParentPath=Parent->GetPathName();
			Out.ParentSocket=Node->GetAttachSocketName();
			Out.TrackParent=Parent->GetSocketTransform(Out.ParentSocket);
		}
	}
	auto* Mesh = Source::BoundMeshComponent(Object);
	Out.ComponentWorld = Mesh ? Mesh->GetComponentTransform() : Out.BindingWorld;
	if (Out.ComponentWorld.ContainsNaN() || Out.BindingWorld.ContainsNaN())
		return ErrorOut(Error, TEXT("The bound transform is nonfinite."));
	if (Binding.Skeleton.Bones.IsEmpty())
		return true;
	if (!Mesh || Mesh->GetSkeletalMeshAsset() != Plan.Mesh || !Mesh->IsRegistered())
		return ErrorOut(Error, TEXT("The evaluated component differs from the bound mesh or is unregistered."));
	for (int32 I = 0; I < Plan.Sections.Num(); ++I)
	{
		const auto& Span = Binding.Sections[I];
		if ((!Span.Begin || *Span.Begin < Seconds) && (!Span.End || Seconds <= *Span.End))
			Out.SectionsAtLeftLimit.Add(I);
		if (!Span.ActiveAt(Seconds))
			continue;
		auto* S = Plan.Sections[I];
		if (!S->Params.Animation)
			return ErrorOut(Error, TEXT("A contributing skeletal animation section has no playable clip."));
		const UMovieSceneSection& Section = *S;
		Out.Clips.Add({I, S->MapTimeToAnimation(Tick, Rate), Section.GetTotalWeightValue(Tick)});
	}
	TArrayView<const FTransform> Animated;
	if (!Out.Clips.IsEmpty())
	{
		if (Mesh->LeaderPoseComponent.IsValid())
			return ErrorOut(Error, TEXT("The active mesh obtains its evaluated bones from a leader."));
		Mesh->RefreshBoneTransforms();
		Animated = Mesh->GetBoneSpaceTransformsView();
		UE_LOG(LogUaiBoneInput, Verbose, TEXT("component=%s anim=%s post=%s lod=%d required=%d"),
		       *Mesh->GetName(), *GetNameSafe(Mesh->GetAnimInstance() ? Mesh->GetAnimInstance()->GetClass() : nullptr),
		       *GetNameSafe(Mesh->GetPostProcessInstance() ? Mesh->GetPostProcessInstance()->GetClass() : nullptr),
		       Mesh->GetPredictedLODLevel(), Mesh->RequiredBones.Num());
	}
	Out.NativeLocal.Reserve(Binding.Skeleton.Bones.Num());
	for (const auto& Bone : Binding.Skeleton.Bones)
	{
		if (!Bone.Frame.bHasReference || Bone.MeshIndex == INDEX_NONE)
			return ErrorOut(Error, TEXT("No native mesh bone for ") + Bone.Frame.Name.ToString());
		if (!Out.Clips.IsEmpty() &&
		    (!Animated.IsValidIndex(Bone.MeshIndex) || !Mesh->RequiredBones.Contains(Bone.MeshIndex)))
			return ErrorOut(Error, TEXT("Native evaluation did not supply ") + Bone.Frame.Name.ToString());
		Out.NativeLocal.Add(Out.Clips.IsEmpty() ? Plan.Mesh->GetRefSkeleton().GetRawRefBonePose()[Bone.MeshIndex]
		                                        : Animated[Bone.MeshIndex]);
	}
	return Binding.Skeleton.BuildComponentPose(Out.NativeLocal, Out.NativeComponent, Error);
}
} // namespace
bool FNativeSection::ActiveAt(const FRational& Time) const
{
	return (!Begin || *Begin <= Time) && (!End || Time < *End);
}
bool FInputSnapshot::Capture(ULevelSequence& Sequence, Source::FBindings& Native, TConstArrayView<FBindingRequest> Requests,
                             TConstArrayView<FRational> Instants, bool bIncludeBoundaries, FString& Error,const FVisitFrozen& Visit,const FVisitObject& Observe)
{
	FInputSnapshot Result;
	TMap<FString,FNativePlan> Plans;
	TArray<FObservedState> Observed;
	TArray<FRational> Sorted;
	TSet<UAnimSequence*> Settled;
	FTimeWindow Coverage=Window;
	TUniquePtr<FInputScene> SceneInput;
	TUniquePtr<DomainAdapters::Sequence::Animation::FSequenceEvaluation> Player;
	auto Release=[&]
	{
		if(Player)Player->ResetPlayer();
		for(const auto& State:Observed)State.Compare();
		Player.Reset();SceneInput.Reset();return true;
	};
	ON_SCOPE_EXIT { if(Player || SceneInput)FNativePhase::Native(Release,true); };
	const double Begin=FPlatformTime::Seconds();
	auto PrepareScene=[&]
	{
	auto* Scene=Sequence.GetMovieScene();
	if(!Scene)return ErrorOut(Error,TEXT("Missing native MovieScene."));
	Result.Owner = Owner;
	Result.Clock = {Scene->GetDisplayRate(), Scene->GetTickResolution()};
	Result.Window = Window;
	Result.Retained = Retained;

	TSet<FRational> Unique;
	for (const auto& T : Instants)
		Unique.Add(T);
	auto AddBoundary = [&](const FRational& T) {
		Unique.Add(T);
		TOptional<FRational> Before, After;
		Result.Clock.AdjacentTicks(T, Scene->GetPlaybackRange(), Before, After);
		if (Before)
			Unique.Add(*Before);
		if (After)
			Unique.Add(*After);
	};
	if (bIncludeBoundaries)
	{
		AddBoundary(Window.Begin);
		AddBoundary(Window.End);
		for (const auto& Keep : Retained)
		{
			AddBoundary(Keep.Window.Begin);
			AddBoundary(Keep.Window.End);
		}
	}
	// A positioned query can sample outside its authoring window to inspect native boundaries.

	if (!bIncludeBoundaries && !Instants.IsEmpty())
		Coverage = {Instants[0], Instants[0]};
	for (const auto& T : Unique)
	{
		if (T < Coverage.Begin)
			Coverage.Begin = T;
		if (T > Coverage.End)
			Coverage.End = T;
	}
	if(Visit)
	{
		TOptional<FRational> Before,After;
		Result.Clock.AdjacentTicks(Coverage.Begin,Scene->GetPlaybackRange(),Before,After);if(Before)Coverage.Begin=*Before;
		Result.Clock.AdjacentTicks(Coverage.End,Scene->GetPlaybackRange(),Before,After);if(After)Coverage.End=*After;
	}
	for (const auto& R : Requests)
	{
		if (Plans.Contains(R.Alias))
			return ErrorOut(Error, TEXT("Merge requested bones of each binding before capture."));
		auto& B = Result.Bindings.Add(R.Alias);
		if (!Prepare(Sequence, Native, R, Coverage, Result.Clock.Tick, B, Plans.Add(R.Alias), Error))
			return false;
		if (bIncludeBoundaries)
			for (const auto& S : B.Sections)
			{
				if (S.Begin && Window.Contains(*S.Begin))
					AddBoundary(*S.Begin);
				if (S.End && Window.Contains(*S.End))
					AddBoundary(*S.End);
			}
	}
	Sorted = Unique.Array();
	Sorted.Sort();
	SettlePlayableClips(Plans, Result, Sorted,Settled);
	if (UE_LOG_ACTIVE(LogUaiBoneInput, Verbose))
		for (const auto& Pair : Plans)
		{
			auto* B = Native.Find(Pair.Key);
			if (B && B->Component && B->Component->IsRegistered() && B->Component->GetWorld())
				Observed.AddDefaulted_GetRef().Read(*B->Component, Result.Bindings[Pair.Key]);
		}
	TSet<FGuid> Required;
	for (const auto& Pair : Plans)
	{
		Required.Add(Pair.Value.Id);
		Required.Append(Pair.Value.TrackBindings);
	}
	for(const auto& Entry:Plans)
	{
		const auto* Bound=Native.Find(Entry.Key);
		if(Bound){FNativePhase::Observe(Bound->Object);FNativePhase::Observe(Bound->Component);}
		FNativePhase::Observe(Entry.Value.Mesh);
		for(auto* Section:Entry.Value.Sections)if(Section)FNativePhase::Observe(Section->Params.Animation);
	}
	SceneInput=MakeUnique<FInputScene>();
	Player=MakeUnique<DomainAdapters::Sequence::Animation::FSequenceEvaluation>(Sequence);
	return SceneInput->Bind(Sequence, Native, Required, *Player, Error);
	};
	auto SampleTime = [&](FRational T) {
		if(Result.Times.Contains(T))
			return true;
		FRational Frame;
		FFrameTime NativeTime;
		if (!Result.Clock.AtRate(T, Result.Clock.Tick, Frame) || !Frame.ToNativeFrame(NativeTime) ||
		    !Player->Seek(NativeTime))
			return ErrorOut(Error, TEXT("Could not seek the native Sequence at the requested time."));
		++Result.SeekCount;
		FFrozenTime At;
		TArray<TPair<FString,UObject*>,TInlineAllocator<4>> ObservedBindings;
		for (const auto& Pair : Plans)
		{
			UObject* Resolved=nullptr;
			auto& Pose=At.Poses.Add(Pair.Key);
			if (!Sample(*Player, Pair.Value, Result.Bindings[Pair.Key], T, NativeTime, Result.Clock.Tick,
			            Pose, Resolved, Error))
			{
				Error = Pair.Key + TEXT(": ") + Error;
				return false;
			}
			if (Observe) ObservedBindings.Emplace(Pair.Key,Resolved);
		}
		// A failed binding leaves this time eligible for the original individual retry.
		auto& Frozen = Result.Times.Add(T,MoveTemp(At));
		for (const auto& Item : ObservedBindings) Observe(T,Item.Key,*Item.Value,Frozen.Poses.FindChecked(Item.Key));
		return true;
	};
	// The initial sorted set is known during binding. No worker-side
	// decision separates it from preparation, so share one native turn.
	// Adaptive samples still use their own dispatch below.
	if (!FNativePhase::Native([&]
	{
		if (!PrepareScene() || FNativePhase::Cancelled()) return false;
		for (auto T:Sorted) if (!SampleTime(T)) return false;
		return true;
	})) return false;
	if (Visit)
	{
		const auto More = [&](TConstArrayView<FRational> Requested) {
			TArray<FRational,TInlineAllocator<16>> Missing;
			for(auto T:Requested)
			{
				if(Result.Times.Contains(T))continue;
				if(T<Coverage.Begin || Coverage.End<T)return ErrorOut(Error,TEXT("Native substep lies outside the prepared binding window."));
				Missing.AddUnique(T);
			}
			if(FNativePhase::Cancelled())return ErrorOut(Error,TEXT("The native sampling request was cancelled."));
			if(Missing.IsEmpty())return true;
			return FNativePhase::Native([&]
			{
				const double Started=FPlatformTime::Seconds();
				SettlePlayableClips(Plans,Result,Missing,Settled);
				for(auto T:Missing)
				{
					++Result.AdditionalSeeks;
					if(!SampleTime(T))return false;
				}
				Result.AdditionalSeekMs+=(FPlatformTime::Seconds()-Started)*1000.;return true;
			});
		};
		const FEnsureTime Ensure{More};
		if (!Visit(Result, Ensure))
			return false;
	}
	FNativePhase::Native(Release,true);
	UE_LOG(LogUaiBoneInput, Verbose, TEXT("frozen bindings=%d seeks=%d seconds=%.6f"), Plans.Num(), Result.SeekCount,
	       FPlatformTime::Seconds() - Begin);
	*this = MoveTemp(Result);
	return true;
}
bool FInputSnapshot::ReferenceWorld(const FReference& Ref, const FFrozenTime& At,
                                    TConstArrayView<FTransform> Candidate, FTransform& World) const
{
	if (Ref.Kind == EReferenceKind::SequenceWorld)
	{
		World = Ref.Anchor;
		return true;
	}
	const bool Same = Ref.Kind == EReferenceKind::SameTreeBone || Ref.Kind == EReferenceKind::Component;
	const FString& Alias = Same ? Owner : Ref.Binding;
	const auto* Pose = At.Poses.Find(Alias);
	const auto* B = Bindings.Find(Alias);
	if (!Pose || !B)
		return false;
	FTransform Frame = Pose->ComponentWorld;
	if (Ref.Kind == EReferenceKind::ExternalBinding)
		Frame = Pose->BindingWorld;
	else if (Ref.Kind == EReferenceKind::ExternalBone || Ref.Kind == EReferenceKind::SameTreeBone)
	{
		const int32* I = B->Skeleton.IndexByName.Find(Ref.Bone);
		const TConstArrayView<FTransform> Locals = Same ? Candidate : TConstArrayView<FTransform>(Pose->NativeComponent);
		if (!I || !Locals.IsValidIndex(*I))
			return false;
		Frame = Locals[*I] * Pose->ComponentWorld;
	}
	World = Ref.Anchor * Frame;
	return !World.ContainsNaN();
}
bool FInputSnapshot::Retains(FName Bone, FName Component, const FRational& At, bool bLeftLimit) const
{
	return Retained.ContainsByPredicate([&](const auto& K) {
		return K.Bone == Bone && K.Component == Component &&
		       (bLeftLimit ? K.Window.ContainsLeftLimit(At) : K.Window.Contains(At));
	});
}
} // namespace UE::UAI::BoneAuthoring::Input
