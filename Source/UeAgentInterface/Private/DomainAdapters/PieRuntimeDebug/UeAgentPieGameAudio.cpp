// Copyright Epic Games, Inc. All Rights Reserved.
#include "DomainAdapters/PieRuntimeDebug/UeAgentPieGameAudio.h"

#include "Audio.h"
#include "AudioDeviceManager.h"
#include "AudioMixerDevice.h"
#include "AudioMixerPlatformNonRealtime.h"
#include "AudioMixerSubmix.h"
#include "AudioThread.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureFrameStream.h"
#include "Core/ContextResource/UeAgentContextResource.h"
#include "DomainAdapters/PieRuntimeDebug/UeAgentPieRuntimeDiagnostics.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "HAL/FileManager.h"
#include "ISubmixBufferListener.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeLock.h"

namespace UE::UAI::DomainAdapters::PieRuntimeDebug
{
	using namespace PieDiagnostics;

	namespace
	{
		bool AudioFailure(Contract::FDiagnostic& Error, const TCHAR* Code, const TCHAR* Detail)
		{
			Error = Native(Code, Detail, TEXT("pie_audio"), TEXT("game_audio_available"),
				MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true));
			return false;
		}

		Audio::FMixerDevice* GetIsolatedMixer(UWorld& World)
		{
			check(IsInGameThread());
			if (World.WorldType != EWorldType::PIE) return nullptr;
			auto* Mixer = FAudioDeviceManager::GetAudioMixerDeviceFromWorldContext(&World);
			if (!Mixer || !GEngine || Mixer == GEngine->GetMainAudioDeviceRaw() || !Mixer->IsNonRealtime()
				|| Mixer->GetRenderMode() != Audio::EDeviceRenderMode::Deterministic) return nullptr;
			auto* Platform = Mixer->GetAudioMixerPlatform();
			if (!Platform || Platform->GetPlatformApi() != TEXT("NonRealtime")) return nullptr;
			return Mixer;
		}

		bool OwnerControlsClock()
		{
			const auto* Allow = IConsoleManager::Get().FindConsoleVariable(TEXT("au.nrt.AllowRenderOnRequestOnly"));
			const auto* EveryTick = IConsoleManager::Get().FindConsoleVariable(TEXT("au.nrt.RenderEveryTick"));
			return (Allow && Allow->GetBool()) || (EveryTick && !EveryTick->GetBool());
		}

		// A private tap. Do not start/stop the submix's global recording or use
		// a hardware/desktop loopback, even when a device is missing.
		struct FGamePcm final : ISubmixBufferListener
		{
			FCriticalSection Mutex;
			TArray<int16> Samples;
			int32 Channels = 0;
			int32 Rate = 0;
			int32 MaxFrames = 0;
			float Peak = 0;
			double Envelope = 0.0;
			double OnsetSeconds = -1.0;
			bool bInvalid = false;
			bool bClosed = false;

			bool IsRenderingAudio() const override { return true; }
			void OnNewSubmixBuffer(const USoundSubmix*, float* Data, int32 Count,
				int32 NumChannels, int32 SampleRate, double) override
			{
				FScopeLock Lock(&Mutex);
				if (bClosed || bInvalid || Count == 0) return;
				if (!Data || Count < 0 || NumChannels <= 0 || SampleRate <= 0 || Count % NumChannels
					|| (Channels && (Channels != NumChannels || Rate != SampleRate))
					|| Count > (MAX_int32 - 64) / 2 - Samples.Num())
				{
					bInvalid = true;
					return;
				}
				Rate = SampleRate;
				Channels = NumChannels;
				MaxFrames = FMath::Max(MaxFrames, Count / Channels);
				const int32 First = Samples.AddUninitialized(Count);
				float BlockPeak = 0.f;
				for (int32 I = 0; I < Count; ++I)
				{
					const float Value = Data[I];
					if (!FMath::IsFinite(Value)) { bInvalid = true; return; }
					BlockPeak = FMath::Max(BlockPeak, FMath::Abs(Value));
					Samples[First + I] = static_cast<int16>(FMath::RoundToInt32(FMath::Clamp(Value, -1.f, 1.f) * 32767.f));
				}
				Peak = FMath::Max(Peak, BlockPeak);
				// A decaying peak suppresses repeated sounds of similar loudness.
				// Work per mixer block, with no audio thread allocation or game-state query.
				const double RateAll = double(Rate) * Channels;
				const double At = First / RateAll;
				const double Floor = At < 0.25 ? 0.20 : (Envelope < 0.01 ? 0.048 : 0.085);
				if (BlockPeak > FMath::Max(Floor, 2.55 * Envelope) && At - OnsetSeconds >= 0.2)
					OnsetSeconds = At;
				Envelope = FMath::Max(double(BlockPeak), Envelope * FMath::Exp(-double(Count) / (RateAll * 0.65)));
			}
		};
	}

	bool PreparePieAudio(UWorld& World, Contract::FDiagnostic& Error)
	{
		auto* Mixer = GetIsolatedMixer(World);
		if (!Mixer || !OwnerControlsClock())
			return AudioFailure(Error, TEXT("pie_audio_isolation_unavailable"),
				TEXT("PIE requires its own deterministic NonRealtime mixer with owner-controlled rendering. No other device will be recorded."));
		auto* Platform = static_cast<Audio::FMixerPlatformNonRealtime*>(Mixer->GetAudioMixerPlatform());
		Platform->SetRenderOnRequestOnly(true);
		// Enable only the offscreen mixer. Never change FApp volume, focus,
		// the active/solo device, desktop state or any global console variable.
		Mixer->SetDeviceMuted(false);
		Mixer->SetTransientPrimaryVolume(1.f);
		return true;
	}

	bool AdvancePieAudio(UWorld& World, double GameDelta, Contract::FDiagnostic& Error)
	{
		auto* Mixer = GetIsolatedMixer(World);
		if (!Mixer || !OwnerControlsClock() || !FMath::IsFinite(GameDelta) || GameDelta < 0)
			return AudioFailure(Error, TEXT("pie_audio_clock_lost"), TEXT("PIE lost its isolated device or monotonic game clock."));
		auto* Platform = static_cast<Audio::FMixerPlatformNonRealtime*>(Mixer->GetAudioMixerPlatform());
		if (!Platform->IsRenderOnRequestOnly())
			return AudioFailure(Error, TEXT("pie_audio_clock_lost"), TEXT("The PIE mixer no longer uses the capture clock."));
		if (GameDelta == 0) return true;
		// Offline rendering uses elapsed PIE time, never tick count or wall time.
		// A paused decision, encoder work and image readback add no samples.
		Mixer->Update(true);
		if (FAudioThread::IsUsingThreadedAudio())
		{
			FAudioCommandFence Fence;
			Fence.BeginFence();
			Fence.Wait();
		}
		Platform->RenderAudio(GameDelta);
		return true;
	}

	void ReleasePieAudioClock(UWorld& World)
	{
		// UnrealEd flushes sources several times while tearing down the world.
		// Let those hardware updates pump their own queues again. Leaving an
		// offline device waiting for the (now finished) scenario stalls each flush.
		if (auto* Mixer = GetIsolatedMixer(World))
		{
			auto* Platform = static_cast<Audio::FMixerPlatformNonRealtime*>(Mixer->GetAudioMixerPlatform());
			if (!Platform->IsRenderOnRequestOnly()) return;
			// The last paused game tick may have submitted a source buffer after
			// capture detached. There is no audio render thread to consume it.
			// Pump one callback before UnrealEd's first synchronous source flush.
			if (FAudioThread::IsUsingThreadedAudio())
			{
				FAudioCommandFence Fence;
				Fence.BeginFence();
				Fence.Wait();
			}
			const auto SampleRate = Mixer->GetPlatformDeviceInfo().SampleRate;
			if (SampleRate > 0)
				Platform->RenderAudio(static_cast<double>(Mixer->GetNumOutputFrames()) / SampleRate);
			Platform->SetRenderOnRequestOnly(false);
		}
	}

	struct FPieAudioTrack::FImpl
	{
		Audio::FMixerSubmixWeakPtr Submix;
		TSharedRef<FGamePcm, ESPMode::ThreadSafe> Buffer = MakeShared<FGamePcm, ESPMode::ThreadSafe>();
	};

	FPieAudioTrack::FPieAudioTrack() : Impl(MakeUnique<FImpl>()) {}
	FPieAudioTrack::~FPieAudioTrack() { Stop(); }

	bool FPieAudioTrack::Start(UWorld& World, Contract::FDiagnostic& Error)
	{
		auto* Mixer = GetIsolatedMixer(World);
		if (!Mixer)
			return AudioFailure(Error, TEXT("pie_audio_isolation_unavailable"), TEXT("An isolated PIE device is required for game sound."));
		FAudioThread::RunCommandOnAudioThread([this, Mixer]()
		{
			Impl->Submix = Mixer->GetMasterSubmix();
			if (auto Submix = Impl->Submix.Pin()) Submix->RegisterBufferListener(Impl->Buffer);
		});
		FAudioCommandFence Fence;
		Fence.BeginFence();
		Fence.Wait();
		if (!Impl->Submix.IsValid())
			return AudioFailure(Error, TEXT("pie_audio_submix_unavailable"), TEXT("The PIE device has no live master submix."));
		return true;
	}

	double FPieAudioTrack::LatestOnset() const
	{
		FScopeLock Lock(&Impl->Buffer->Mutex);
		return Impl->Buffer->OnsetSeconds;
	}

	void FPieAudioTrack::Stop()
	{
		if (auto Submix = Impl->Submix.Pin()) Submix->UnregisterBufferListener(Impl->Buffer);
		Impl->Submix.Reset();
		FScopeLock Lock(&Impl->Buffer->Mutex);
		Impl->Buffer->bClosed = true;
	}

	bool FPieAudioTrack::Publish(const FString& OperationId, double StartSeconds, double EndSeconds,
		ContextResource::FUeAgentResourceTracker& Resources, FJsonObject& Out, Contract::FDiagnostic& Error)
	{
		const auto& Pcm = *Impl->Buffer;
		if (!Pcm.bClosed || Pcm.bInvalid || Pcm.Samples.IsEmpty() || Pcm.Channels <= 0 || Pcm.Rate <= 0)
			return AudioFailure(Error, TEXT("pie_audio_no_samples"), TEXT("No stable PIE PCM stream was captured. Inspect the capture interval and mixer."));
		const int32 Frames = Pcm.Samples.Num() / Pcm.Channels;
		const double DurationError = double(Frames) / Pcm.Rate - (EndSeconds - StartSeconds);
		if (FMath::Abs(DurationError) * Pcm.Rate > Pcm.MaxFrames + 1)
			return AudioFailure(Error, TEXT("pie_audio_clock_mismatch"), TEXT("Captured game audio differs from the collection duration by more than one mixer buffer."));

		TArray<uint8> Wave;
		SerializeWaveFile(Wave, reinterpret_cast<const uint8*>(Pcm.Samples.GetData()),
			Pcm.Samples.Num() * sizeof(int16), Pcm.Channels, Pcm.Rate);
		TSharedPtr<FJsonValue> Json;
		if (!CaptureMediaLongJob::PublishCaptureBytes(OperationId, TEXT("pie-runtime-scenario:") + OperationId,
			TEXT("audio_recording"), TEXT("wav"), TEXT("audio/wav"), Wave, Resources, Json, Error,
			TEXT("pie_audio_write_failed"), TEXT("pie_audio_readback_failed"))) return false;
		Out.SetField(TEXT("artifact_ref"), Json);
		Out.SetStringField(TEXT("source"), TEXT("pie_master_submix"));
		Out.SetStringField(TEXT("clock"), TEXT("game_seconds"));
		Out.SetNumberField(TEXT("started_seconds"), StartSeconds);
		Out.SetNumberField(TEXT("ended_seconds"), EndSeconds);
		Out.SetNumberField(TEXT("sample_rate_hz"), Pcm.Rate);
		Out.SetNumberField(TEXT("channels"), Pcm.Channels);
		Out.SetNumberField(TEXT("sample_frames"), Frames);
		Out.SetNumberField(TEXT("max_buffer_frames"), Pcm.MaxFrames);
		Out.SetNumberField(TEXT("duration_error_seconds"), DurationError);
		Out.SetNumberField(TEXT("peak"), Pcm.Peak);
		return true;
	}
}
