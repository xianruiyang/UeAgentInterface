#pragma once

#include "Core/Contract/UeAgentDiagnostic.h"

#include "CoreMinimal.h"
#include "Core/Contract/UeAgentMechanicsRequestContext.h"

class FJsonObject;
class FEditorViewportClient;
class FViewport;

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
	class FViewportTemporalObservation;
	/** The original one-image preparation/publication, reusable across frame ticks. */
	class FPreparedViewportImage final
	{
	public:
		static bool TryCreate(const FUeAgentRequestContext& Context,
			TUniquePtr<FPreparedViewportImage>& OutPrepared, UE::UAI::Contract::FDiagnostic& OutError);
		~FPreparedViewportImage();
		int32 GetWarmupDraws() const;
		bool ReadFrame(int32 WarmupDraws, TArray<FColor>& OutPixels, FIntPoint& OutSize,
			TSharedPtr<FJsonObject>& OutCaptureInfo, UE::UAI::Contract::FDiagnostic& OutError,
			FViewportTemporalObservation* Observation = nullptr);
		bool PublishFrame(const TArray<FColor>& Pixels, FIntPoint Size,
			const TSharedPtr<FJsonObject>& CaptureInfo, TSharedPtr<FJsonObject>& OutData,
			UE::UAI::Contract::FDiagnostic& OutError);
		void Restore();
	private:
		class FImpl;
		explicit FPreparedViewportImage(TUniquePtr<FImpl> InImpl);
		TUniquePtr<FImpl> Impl;
	};

	/** Owns active Level Viewport image and debug-buffer capture mechanics. */
	class UEAGENTINTERFACE_API FViewportCapture final
	{
	public:
		static bool Capture(
			const FUeAgentRequestContext& Context,
			TSharedPtr<FJsonObject>& OutData,
			UE::UAI::Contract::FDiagnostic& OutError);

		static bool CaptureBuffer(
			const FUeAgentRequestContext& Context,
			TSharedPtr<FJsonObject>& OutData,
			UE::UAI::Contract::FDiagnostic& OutError);

		static bool TakeActiveViewportScreenshot(
			TArray<FColor>& OutPixels,
			FIntPoint& OutSize,
			UE::UAI::Contract::FDiagnostic& OutError);

		static bool TakeActiveViewportScreenshotWithWarmup(
			int32 WarmupFrames,
			TArray<FColor>& OutPixels,
			FIntPoint& OutSize,
			TSharedPtr<FJsonObject>& OutCaptureInfo,
			UE::UAI::Contract::FDiagnostic& OutError, FViewportTemporalObservation* Observation = nullptr);

		static FString MakeShotPath(const FString& Extension);
		static bool TakeViewportScreenshot(FEditorViewportClient& Client, int32 WarmupFrames,
			TArray<FColor>& OutPixels, FIntPoint& OutSize,
			TSharedPtr<FJsonObject>& OutCaptureInfo, UE::UAI::Contract::FDiagnostic& OutError,
			FViewportTemporalObservation* Observation = nullptr);
		static bool TakeViewportScreenshot(FViewport& Viewport, int32 WarmupFrames,
			TArray<FColor>& OutPixels, FIntPoint& OutSize,
			TSharedPtr<FJsonObject>& OutCaptureInfo, UE::UAI::Contract::FDiagnostic& OutError,
			FViewportTemporalObservation* Observation = nullptr);
	};

	UEAGENTINTERFACE_API bool TryCaptureViewportImage(
		const TSharedPtr<FJsonObject>& Parameters,
		const FString& AssetNotFoundError,
		TSharedPtr<FJsonObject>& OutData,
		UE::UAI::Contract::FDiagnostic& OutError);

	UEAGENTINTERFACE_API bool TryCaptureViewportBufferImage(
		const TSharedPtr<FJsonObject>& Parameters,
		const FString& AssetNotFoundError,
		TSharedPtr<FJsonObject>& OutData,
		UE::UAI::Contract::FDiagnostic& OutError);
}
