#pragma once

#include "Core/Contract/UeAgentDiagnostic.h"

#include "CoreMinimal.h"
#include "Core/Contract/UeAgentMechanicsRequestContext.h"

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
	class IViewportFrameCapture;
	/** Level-sequence evaluation and camera capture with full transient-state
	 * cleanup. */
	class UEAGENTINTERFACE_API FSequenceCapture final
	{
	public:
		static bool TryCreate(
			const FUeAgentRequestContext& Context,
			TSharedPtr<IViewportFrameCapture>& OutCapture,
			UE::UAI::Contract::FDiagnostic& OutError);
	};
}
