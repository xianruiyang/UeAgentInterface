#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationSource.h"
#include "UeAgentAssetEdit.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentPhysicalObjectTracks.h"
#include "Domains/Animation/Authoring/UeAgentAnimationSequenceStructure.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimData/IAnimationDataController.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Engine/SkeletalMesh.h"
#include "LevelSequence.h"
#include "UObject/Package.h"
#include "MovieScene.h"
#include "MovieSceneBinding.h"
#include "Tracks/MovieSceneSkeletalAnimationTrack.h"
#include "Sections/MovieSceneSkeletalAnimationSection.h"
#include "Sequencer/MovieSceneControlRigParameterTrack.h"
#include "Misc/ScopeExit.h"

namespace UE::UAI::BoneAuthoring::Preview
{
namespace
{
bool Error(const FNativeClip &Clip, AssetEdit::FIssue &I, FString Why)
{
	I = {TEXT("animation_preview_track_failed"), MoveTemp(Why), {TEXT("bone_animation"), Clip.Alias, TEXT("output")}};
	I.File = TEXT("animation.hjson");
	return false;
}
bool ClearWindow(UMovieSceneTrack &Track, const FNativeClip &Clip, FFrameRate TickRate, AssetEdit::FIssue &Issue)
{
	const auto Sections = Track.GetAllSections();
	for (auto *Section : Sections)
	{
		if (!Section || !Section->IsActive() || !Section->GetRange().Overlaps(Clip.Ticks))
			continue;
		// Native split preserves the looping offset and root-motion match at the start of the surviving right section.
		const auto Begin = Clip.Ticks.GetLowerBoundValue(), End = Clip.Ticks.GetUpperBoundValue();
		if (!Section->HasEndFrame() || Section->GetExclusiveEndFrame() > End)
			if (!Section->SplitSection(FQualifiedFrameTime(End, TickRate), false))
				return Error(Clip, Issue, TEXT("Could not preserve the original section after the window."));
		if (!Section->HasStartFrame() || Section->GetInclusiveStartFrame() < Begin)
		{
			Section = Section->SplitSection(FQualifiedFrameTime(Begin, TickRate), false);
			if (!Section)
				return Error(Clip, Issue, TEXT("Could not preserve the original section before the window."));
		}
		Track.RemoveSection(*Section);
	}
	return true;
}
bool InstallTrack(UMovieScene* Scene, const FNativeClip& Clip, UAnimSequence* Anim, AssetEdit::FIssue& Issue,
                  UMovieSceneSkeletalAnimationSection** OutSection = nullptr)
{
	UMovieSceneSkeletalAnimationTrack *Output = nullptr;
	for (const auto &Id : Clip.TrackBindings)
	{
		const auto *Binding = Scene->FindBinding(Id);
		if (!Binding)
			continue;
		for (auto *Track : Binding->GetTracks())
		{
			if (!Track || Track->IsEvalDisabled())
				continue;
			auto *Skeletal = Cast<UMovieSceneSkeletalAnimationTrack>(Track);
			if (!Skeletal && !Track->IsA<UMovieSceneControlRigParameterTrack>())
				continue;
			if (!ClearWindow(*Track, Clip, Scene->GetTickResolution(), Issue))
				return false;
			if (Skeletal && Id == Clip.Binding && !Output)
				Output = Skeletal;
		}
	}
	if (!Output)
		Output = Scene->AddTrack<UMovieSceneSkeletalAnimationTrack>(Clip.Binding);
	if (!Output)
		return Error(Clip, Issue, TEXT("Cannot attach the native animation to the selected binding."));
	auto *Section = CastChecked<UMovieSceneSkeletalAnimationSection>(Output->CreateNewSection());
	Section->Params.Animation = Anim;
	Section->SetRange(Clip.Ticks);
	Output->AddSection(*Section);
	if (OutSection) *OutSection = Section;
	return true;
}
} // namespace

ULevelSequence* PreviewSaved(ULevelSequence& Sequence, const FString& Alias, const FString& Path, AssetEdit::FIssue& Issue,
                              FGuid* OutBinding, UMovieSceneSkeletalAnimationSection** OutSection)
{
	FNativeClip Clip;
	Clip.Alias = Alias;
	Source::FBindings Bindings(Sequence);
	auto* Bound = Bindings.Find(Alias);
	auto* Anim = LoadObject<UAnimSequence>(nullptr, *Path);
	if (!Bound || !Bound->Mesh || !Anim || !Anim->GetSkeleton() || Anim->GetSkeleton() != Bound->Mesh->GetSkeleton())
	{
		Error(Clip, Issue, TEXT("Choose a resolved mesh binding and a saved AnimSequence with the same Skeleton."));
		return nullptr;
	}
	auto* Copy = DuplicateObject<ULevelSequence>(&Sequence, GetTransientPackage(),
	    MakeUniqueObjectName(GetTransientPackage(), ULevelSequence::StaticClass(), TEXT("UAISavedAnimationPreview")));
	if (!Copy || !Copy->GetMovieScene())
	{
		Error(Clip, Issue, TEXT("Could not create a transient playback sequence."));
		return nullptr;
	}
	Copy->ClearFlags(RF_Public | RF_Standalone);
	Copy->SetFlags(RF_Transient);
	Clip.Binding = Bound->Id;
	Bindings.CollectTrackBindings(*Bound, Clip.TrackBindings);
	auto* PreviewScene = Copy->GetMovieScene();
	Clip.Ticks = PreviewScene->GetPlaybackRange();
	// Bone animation stores N+1 keys for N intervals. A matching Sequence ends at
	// key N, exclusive. Include that instant on the transient copy only. A whole
	// extra display frame would switch the native section to looping playback.
	const int32 Start = Clip.Ticks.GetLowerBoundValue().Value;
	const int32 End = Clip.Ticks.GetUpperBoundValue().Value;
	const int64 Span = int64(End) - Start;
	const FFrameTime Length = Anim->GetPlayLength() * PreviewScene->GetTickResolution();
	if (Span > 0 && End < MAX_int32 && Span == Length.RoundToFrame().Value)
	{
		Clip.Ticks.SetUpperBound(TRangeBound<FFrameNumber>::Exclusive(FFrameNumber(End + 1)));
		PreviewScene->SetPlaybackRange(Clip.Ticks, false);
	}
	if (!InstallTrack(Copy->GetMovieScene(), Clip, Anim, Issue, OutSection)) return nullptr;
	if (OutBinding) *OutBinding = Clip.Binding;
	return Copy;
}
bool WriteTracks(UAnimSequence &Animation, const FNativeClip &Clip, AssetEdit::FIssue &Issue)
{
	if (!Clip.Mesh.IsValid() || Clip.Tracks.IsEmpty() || Clip.SolvedSamples < 2)
		return Error(Clip, Issue, TEXT("Expected a native mesh and at least one complete native interval."));
	if (Animation.GetSkeleton() != Clip.Mesh->GetSkeleton())
		Animation.SetSkeleton(Clip.Mesh->GetSkeleton());
	Contract::FDiagnostic D;
	if (!UeAgentAnimationAuthoring::ValidateSamplingEndpoint(Animation, Clip.Rate, Clip.SolvedSamples - 1, true, false,
	                                                         D,nullptr,Clip.PreviewCoverage.IsSet()))
	{
		Issue = {D.Code, D.PublicMessage, {TEXT("bone_animation"), Clip.Alias, TEXT("range")}};
		Issue.File = TEXT("animation.hjson");
		return false;
	}
	// The bracket can enqueue compression even when a later track is rejected.
	ON_SCOPE_EXIT { Animation.WaitOnExistingCompression(); };
	auto &C = Animation.GetController();
	C.InitializeModel();
	{
		C.OpenBracket(NSLOCTEXT("UAI", "PreviewBoneSamples", "Write native preview tracks"), false);
		ON_SCOPE_EXIT
		{
			C.CloseBracket(false);
		};
		C.SetFrameRate(Clip.Rate, false);
		C.SetNumberOfFrames(FFrameNumber(Clip.SolvedSamples - 1), false);
		for (const auto &Track : Clip.Tracks)
		{
			if (Track.Positions.Num() != Clip.SolvedSamples ||
			    !UeAgentAnimationAuthoring::WriteBoneTrack(Animation, Track.Name, Track.Positions, Track.Rotations,
			                                               Track.Scales, 0, true, D))
				return Error(Clip, Issue, D.PublicMessage.IsEmpty() ? TEXT("Native sample count mismatch.") : D.PublicMessage);
		}
		C.NotifyPopulated();
	}
	const auto *Model = Animation.GetDataModel();
	if (!Model || Model->GetNumberOfKeys() != Clip.SolvedSamples || Model->GetFrameRate() != Clip.Rate ||
	    Model->GetNumBoneTracks() != Clip.Tracks.Num())
		return Error(Clip, Issue, TEXT("Native animation track count, key count or rate changed after population."));
	return true;
}
bool Install(ULevelSequence &Isolated, FCapture &Data, AssetEdit::FIssue &Issue)
{
	auto *Scene = Isolated.GetMovieScene();
	if (!Isolated.HasAnyFlags(RF_Transient) || !Scene)
	{
		Issue = {TEXT("animation_preview_sequence_required"), TEXT("Expected an isolated native Sequence."), {}};
		return false;
	}
	for (const auto &Binding : Scene->GetBindings())
		for (const auto *Track : Binding.GetTracks())
			if (Track && !Track->IsEvalDisabled() &&
			    (Track->IsA<UMovieSceneSkeletalAnimationTrack>() || Track->IsA<UMovieSceneControlRigParameterTrack>()))
				Data.AnimatedBindings.Add(Binding.GetObjectGuid());
	TMap<FString, UAnimSequence *> Written;
	for (auto &Clip : Data.Clips)
	{
		if (Clip.Objects && !Clip.Objects->Install(Isolated,Issue)) return false;
		const double Start = FPlatformTime::Seconds();
		auto *Prepared = Data.Playback.Find(Clip.Alias);
		auto *Anim = Prepared ? Prepared->Get() : nullptr;
		if (!Anim)
			return Error(Clip, Issue, TEXT("Missing the preflighted native preview animation."));
		// Install the very object used for the selected hard measurements.
		// Rewriting the same keys can invalidate or restart compression.
		if ((!Clip.PreviewCoverage || !Clip.PreviewCoverage->Compressed) && !WriteTracks(*Anim, Clip, Issue))
			return false;
		if (!InstallTrack(Scene, Clip, Anim, Issue)) return false;
		Data.AnimatedBindings.Add(Clip.Binding);
		Clip.TrackCount = Clip.Tracks.Num();
		Clip.Tracks.Empty();
		Written.Add(Clip.Alias, Anim);
		Data.Playback.Remove(Clip.Alias);
		Clip.WriteMs = (FPlatformTime::Seconds() - Start) * 1000.;
	}
	MeasureNativeWindows(Data, Written);
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Preview
