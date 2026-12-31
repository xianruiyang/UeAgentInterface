#pragma once

#include "CoreMinimal.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureImageArtifactService.h"

class FJsonObject;

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
	// Publication is per bounded chunk, not per exposure. Each frame is independently
	// decodable and has a byte range, even when two compression jobs finish out of order.
	struct FEncodedExposure
	{
		TArray64<uint8> Image;
		TArray64<uint8> Small;
		TArray<uint8> Luma;
		Contract::FDiagnostic Error;
		int32 PreviewEdge = 0;
		double Seconds = 0;
	};

	class FCaptureFrameStream final
	{
	public:
		explicit FCaptureFrameStream(bool bInObservation);
		TFuture<FEncodedExposure> Encode(TArray<FColor>&& Pixels, FIntPoint Size, bool bTerminal = false) const;
		// Returns false until both asynchronous encoders have completed.
		bool Change(const FJsonObject& Previous, const FJsonObject& Current, double& Value) const;
		void Append(const FString& Operation, FJsonObject& Frame, FEncodedExposure&& Exposure);
		bool Poll(const FString& Operation, bool bFinish, ContextResource::FUeAgentResourceTracker& Resources);
		bool CanAppend() const { return Jobs.Num() < 2; }
		void Describe(FJsonObject& Out, const TArray<TSharedPtr<FJsonValue>>& Frames);
		Contract::FDiagnostic Diagnostic;
	private:
		void Flush(const FString& Operation);
		struct FChunkJob
		{
			int32 Index;
			TFuture<FPublishedCaptureImage> Future;
		};
		bool bObservation;
		TArray<uint8> Bytes;
		TArray<TSharedPtr<FJsonValue>> Chunks;
		TArray<FChunkJob> Jobs;
		TMap<const FJsonObject*, TArray<uint8>> LumaByFrame;
	};

	// PCM and frame chunks share the verified artifact lifetime and ownership rule.
	bool PublishCaptureBytes(const FString& Operation, const FString& Owner, const FString& Kind,
		const FString& Format, const FString& Mime, const TArray<uint8>& Bytes,
		ContextResource::FUeAgentResourceTracker& Resources, TSharedPtr<FJsonValue>& Out,
		Contract::FDiagnostic& Error, const TCHAR* WriteError, const TCHAR* ReadError);
}
