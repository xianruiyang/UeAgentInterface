#include "DomainAdapters/Sequence/UeAgentSequenceAnimationEvaluation.h"
#include "Editor.h"
#include "Engine/World.h"
#include "LevelSequence.h"
#include "LevelSequenceActor.h"
#include "LevelSequencePlayer.h"
#include "MovieScene.h"
#include "Evaluation/MovieSceneEvaluationState.h"
#include "UObject/Package.h"

namespace UE::UAI::DomainAdapters::Sequence::Animation
{
FSequenceEvaluation::~FSequenceEvaluation()
{
	ResetPlayer();
}
void FSequenceEvaluation::ResetPlayer()
{
	if (Player)
	{
		Player->RestoreState();
		Player->Stop();
	}
	if (Actor)
		Actor->Destroy();
	if (WorldContext && !bWasDirty)
		WorldContext->GetPackage()->SetDirtyFlag(false);
	Player = nullptr;
	Actor = nullptr;
	WorldContext = nullptr;
	bHasCurrentPose = false;
}
bool FSequenceEvaluation::Open(UWorld* InWorld)
{
	if (Player)
		return WorldContext == InWorld;
	WorldContext = InWorld;
	if (!WorldContext)
		return false;
	bWasDirty = WorldContext->GetPackage()->IsDirty();
	FMovieSceneSequencePlaybackSettings S;
	S.bAutoPlay = false;
	S.bDisableCameraCuts = true;
	S.FinishCompletionStateOverride = EMovieSceneCompletionModeOverride::ForceRestoreState;
	Player = ULevelSequencePlayer::CreateLevelSequencePlayer(WorldContext, &Sequence, S, Actor);
	return Player != nullptr;
}
bool FSequenceEvaluation::OverrideObject(const FGuid& Binding, UObject& Object)
{
	if (!Actor || !Player || !Binding.IsValid())
		return false;
	const FMovieSceneObjectBindingID Id(Binding);
	Actor->BindingOverrides->SetBinding(Id, {&Object}, false);
	Player->GetEvaluationState()->Invalidate(Binding, MovieSceneSequenceID::Root);
	return true;
}
bool FSequenceEvaluation::Seek(FFrameTime Tick)
{
	if (bHasCurrentPose && Current == Tick)
		return true;
	if (!Player && !Open(GEditor ? GEditor->GetEditorWorldContext().World() : nullptr))
		return false;
	Current = Tick;
	auto* Movie = Sequence.GetMovieScene();
	const auto Frame = FFrameRate::TransformTime(FFrameTime(Tick), Movie->GetTickResolution(), Player->GetFrameRate());
	Player->SetPlaybackPosition(FMovieSceneSequencePlaybackParams(Frame, EUpdatePositionMethod::Jump));
	bHasCurrentPose = true;
	return true;
}
UObject* FSequenceEvaluation::BoundObject(const FGuid& Binding) const
{
	if (!Player || !Binding.IsValid())
		return nullptr;
	const auto Objects = Player->GetBoundObjects(FMovieSceneObjectBindingID(Binding));
	return Objects.Num() == 1 ? Objects[0] : nullptr;
}
} // namespace UE::UAI::DomainAdapters::Sequence::Animation
