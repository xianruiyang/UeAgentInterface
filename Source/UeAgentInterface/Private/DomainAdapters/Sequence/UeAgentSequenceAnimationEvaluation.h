#pragma once

#include "CoreMinimal.h"
#include "Misc/FrameTime.h"

class ULevelSequence;
class ULevelSequencePlayer;
class ALevelSequenceActor;
class UWorld;

namespace UE::UAI::DomainAdapters::Sequence::Animation
{
/** Scoped editor-world evaluation. A single native seek observes all requested bindings at a time. */
class FSequenceEvaluation
{
  public:
	explicit FSequenceEvaluation(ULevelSequence& InSequence) : Sequence(InSequence) {}
	FSequenceEvaluation(const FSequenceEvaluation&) = delete;
	FSequenceEvaluation& operator=(const FSequenceEvaluation&) = delete;
	~FSequenceEvaluation();
	void ResetPlayer();
	bool Seek(FFrameTime Tick);
	bool Open(UWorld* InWorld);
	bool OverrideObject(const FGuid& Binding, UObject& Object);
	void InvalidatePose() { bHasCurrentPose = false; }
	UObject* BoundObject(const FGuid& Binding) const;

  protected:
	ULevelSequence& Sequence;
	UWorld* WorldContext = nullptr;
	ULevelSequencePlayer* Player = nullptr;
	FFrameTime Current;

  private:
	ALevelSequenceActor* Actor = nullptr;
	bool bHasCurrentPose = false;
	bool bWasDirty = false;
};
} // namespace UE::UAI::DomainAdapters::Sequence::Animation
