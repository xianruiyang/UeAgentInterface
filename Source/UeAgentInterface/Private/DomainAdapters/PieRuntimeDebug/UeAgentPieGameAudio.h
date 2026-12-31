// Copyright Epic Games, Inc. All Rights Reserved.
#pragma once

#include "CoreMinimal.h"
#include "Core/Contract/UeAgentDiagnostic.h"

class UWorld;
class FJsonObject;
namespace UE::UAI::ContextResource { class FUeAgentResourceTracker; }

namespace UE::UAI::DomainAdapters::PieRuntimeDebug
{
	// Only a PIE-owned non-realtime device may be used. It is advanced once per
	// game delta regardless of how many cameras request the same audio interval.
	bool PreparePieAudio(UWorld& World, Contract::FDiagnostic& Error);
	bool AdvancePieAudio(UWorld& World, double GameDelta, Contract::FDiagnostic& Error);
	void ReleasePieAudioClock(UWorld& World);

	class FPieAudioTrack
	{
	public:
		FPieAudioTrack();
		~FPieAudioTrack();
		bool Start(UWorld& World, Contract::FDiagnostic& Error);
		void Stop();
		// Offset in the isolated game mix. Negative until a distinct onset is heard.
		double LatestOnset() const;
		bool Publish(const FString& OperationId, double StartSeconds, double EndSeconds,
			ContextResource::FUeAgentResourceTracker& Resources, FJsonObject& Out, Contract::FDiagnostic& Error);
	private:
		struct FImpl;
		TUniquePtr<FImpl> Impl;
	};
}
