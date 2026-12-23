#pragma once

#include "CoreMinimal.h"

namespace UE::UAI::ArtifactPublisher
{
	class FFileArtifactReference;
	class FGenerationFileGuard;
}
class FJsonObject;

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
	/** Owns only automatic image publications made through this capture service. */
	class UEAGENTINTERFACE_API FCaptureImageRetention final
	{
	public:
		explicit FCaptureImageRetention(FString InRoot);
		~FCaptureImageRetention();
		static FCaptureImageRetention& Production();
		FString GetArtifactDirectory() const;
		bool RecordPublication(const FString& OperationId, const ArtifactPublisher::FFileArtifactReference& Artifact,
			ArtifactPublisher::FGenerationFileGuard& VerifiedFile, ArtifactPublisher::FGenerationFileGuard& VerifiedMarker);
		void OnTerminal(const FString& OperationId, FDateTime TerminalUtc);
		void CollectDue(FDateTime NowUtc);
		bool MaintainLegacyBatch(const FString& Caller, const FJsonObject& Request,
			FJsonObject& Result, FString& Error);
		void Close();

	private:
		struct FState;
		TUniquePtr<FState> State;
	};
}
