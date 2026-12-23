#pragma once

#include "CoreMinimal.h"

class FJsonObject;
class ULevelSequencePlayer;
class USceneCaptureComponent2D;
namespace UE::UAI::BoneAuthoring::Preview { struct FActiveControls; }
namespace UE::UAI::Contract { struct FDiagnostic; }

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
// Project while the player still owns this sample. Each asynchronous readback
// carries only normalized screen positions until its final output size is known.
struct FActiveControlOverlay
{
	struct FDot { FVector2D UV; bool bLocal; };
	TArray<FDot> Dots;
	int32 Clipped = 0;

	bool Project(ULevelSequencePlayer& Player, const USceneCaptureComponent2D& Camera, FIntPoint Size,
	             TConstArrayView<BoneAuthoring::Preview::FActiveControls> Bindings, int32 Sample,
	             Contract::FDiagnostic& Error);
	void Draw(TArray<FColor>& Pixels, FIntPoint Size, FJsonObject& Frame) const;
};
}
