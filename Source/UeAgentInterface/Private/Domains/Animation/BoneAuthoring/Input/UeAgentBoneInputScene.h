#pragma once
#include "CoreMinimal.h"

class ULevelSequence;
class UWorld;
class AActor;
namespace UE::UAI::DomainAdapters::Sequence::Animation
{
class FSequenceEvaluation;
}
namespace UE::UAI::BoneAuthoring::Source
{
struct FBindings;
}
namespace UE::UAI::BoneAuthoring::Input
{
/** A request-local editor preview world. Only the selected possessables and their attachment parents are mirrored. */
class FInputScene
{
  public:
	~FInputScene();
	bool Bind(ULevelSequence& Sequence, Source::FBindings& Bound, const TSet<FGuid>& Required,
	          DomainAdapters::Sequence::Animation::FSequenceEvaluation& Player, FString& Error);

  private:
	UWorld* World = nullptr;
	TMap<const AActor*, AActor*> Actors;
	TSet<const AActor*> AttachmentParents;
	TMap<const UObject*, UObject*> Objects;
	AActor* MirrorActor(AActor& Original);
	UObject* Mirror(UObject& Original);
};
} // namespace UE::UAI::BoneAuthoring::Input
