#pragma once

#include "CoreMinimal.h"
#include "RenderCommandFence.h"

class UMaterialEditorMeshComponent;
class FViewport;

namespace UE::UAI::AssetPreview
{
	struct FContext;

	// A readiness probe for the material actually bound in the editor. No pixel tests,
	// global shader drains or synthetic samples. The owning capture remains cancellable.
	class FMaterialPreviewWarmup
	{
	public:
		void Bind(const FContext& Context);
		bool Advance(FViewport& Viewport);
		int32 GetDrawCount() const { return Draws; }
	private:
		TWeakObjectPtr<UMaterialEditorMeshComponent> Subject;
		FRenderCommandFence DrawFence;
		TArray<const void*, TInlineAllocator<5>> DrawState;
		uint64 LastDrawFrame = MAX_uint64;
		int32 Draws = 0;
		int32 QuietDraws = 0;
	};
}
