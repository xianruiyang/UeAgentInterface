#pragma once
#include "CoreMinimal.h"

class FJsonObject;
class UAnimSequence;

namespace UE::UAI::BoneAuthoring::Readback
{
/** Inspect native playback without exporting a document or retaining the sampled clip. */
TSharedRef<FJsonObject> Scan(UAnimSequence& Sequence, const FJsonObject* Options);
}
