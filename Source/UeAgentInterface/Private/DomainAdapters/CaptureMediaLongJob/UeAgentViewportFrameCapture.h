#pragma once

#include "Core/Contract/UeAgentDiagnostic.h"
#include "CoreMinimal.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureImageProcessing.h"

class FJsonObject;
namespace UE::UAI::EditorRuntime { class FScopedCPUThrottleExemption; }

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
	/** GT-driven viewport work; the native session owns scheduling and cleanup. */
	class IViewportFrameCapture
	{
	public:
		virtual ~IViewportFrameCapture() = default;
		virtual bool CanExecuteImmediately() const { return false; }
		/** A successful capture may pass its temporary tick scope to the artifact publisher. */
		virtual TSharedPtr<EditorRuntime::FScopedCPUThrottleExemption> TakePublicationTicks() { return {}; }
		virtual bool Tick(TSharedPtr<FJsonObject>& OutData, bool& bOutComplete,
			UE::UAI::Contract::FDiagnostic& OutError) = 0;
		virtual void Cancel() = 0;
		// Called on the game thread after native work and capture resources are released.
		virtual void CancelAndNotify(TFunction<void()> Done) { Cancel(); Done(); }
		const FEncodedPng* FindEncodedPng(const FString& Path) const
		{
			return EncodedPngs.IsEmpty() ? nullptr : EncodedPngs.Find(FPaths::ConvertRelativePathToFull(Path));
		}
	protected:
		FEncodedPngs EncodedPngs;
	};
}
