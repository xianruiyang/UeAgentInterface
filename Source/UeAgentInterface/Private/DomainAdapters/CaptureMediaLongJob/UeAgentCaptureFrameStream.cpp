#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureFrameStream.h"

#include "Async/Async.h"
#include "Core/ArtifactPublisher/UeAgentArtifactGenerationFiles.h"
#include "Core/ArtifactPublisher/UeAgentFileArtifactPublisher.h"
#include "Core/StateSemantic/UeAgentCanonicalValueJson.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureImageProcessing.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureImageRetention.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "HAL/FileManager.h"
#include "IImageWrapperModule.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
	using namespace ArtifactPublisher;
	using namespace ContextResource;
	using namespace StateSemantic;

	bool PublishCaptureBytes(const FString& Operation, const FString& Owner, const FString& Kind,
		const FString& Format, const FString& Mime, const TArray<uint8>& Bytes,
		FUeAgentResourceTracker& Resources, TSharedPtr<FJsonValue>& Out,
		Contract::FDiagnostic& Error, const TCHAR* WriteError, const TCHAR* ReadError)
	{
		auto& Retention = FCaptureImageRetention::Production();
		const FString Stem = FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT(".") + Format;
		const FString Staged = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UeAgentInterface/LongRunningSession/Staging") / Stem);
		const FString Path = FPaths::ConvertRelativePathToFull(Retention.GetArtifactDirectory() / Stem);
		ON_SCOPE_EXIT
		{
			if (IFileManager::Get().FileExists(*Staged) && !IFileManager::Get().Delete(*Staged))
				UE_LOG(LogTemp, Warning, TEXT("UAI could not remove staged capture %s"), *Staged);
		};
		if (!FFileHelper::SaveArrayToFile(Bytes, *Staged, &IFileManager::Get(), FILEWRITE_NoReplaceExisting))
		{
			Error = Contract::FDiagnostic::Failure(WriteError, TEXT("Could not stage capture data."), TEXT("capture_write"), Staged);
			return false;
		}
		FFileArtifactReference Published;
		FFileArtifactPublishError PublishError;
		if (!TryPublishFileArtifact(FFileArtifactPublishRequest(Staged, Path, Owner, Kind, Format, Mime), Resources, Published, PublishError))
		{
			Error = PublishError;
			return false;
		}
		FGenerationDirectoryScope DirectoryScope;
		FGenerationFileGuard File, Marker;
		FArtifactPublishError GuardError;
		TArray<uint8> Verified;
		if (!Marker.Open(GetFileArtifactOwnerMarkerPath(Path), false, false, GuardError)
			|| !File.Open(Path, false, false, GuardError) || !FFileHelper::LoadFileToArray(Verified, *Path) || Verified != Bytes)
		{
			Error = Contract::FDiagnostic::Failure(ReadError, TEXT("Published capture bytes failed readback."), TEXT("capture_readback"), Path);
			return false;
		}
		if (!Retention.RecordPublication(Operation, Published, File, Marker))
			UE_LOG(LogTemp, Warning, TEXT("UAI capture retention could not register %s"), *Path);
		FUeAgentCanonicalValuePtr Value;
		if (!TryProjectFileArtifactReference(Published, Resources, Value, PublishError))
		{
			Error = PublishError;
			return false;
		}
		return CanonicalJson::TryToJsonValue(*Value, Out, Error);
	}

	FCaptureFrameStream::FCaptureFrameStream(bool bInObservation) : bObservation(bInObservation)
	{
		FModuleManager::LoadModuleChecked<IImageWrapperModule>(TEXT("ImageWrapper"));
	}

	TFuture<FEncodedExposure> FCaptureFrameStream::Encode(TArray<FColor>&& Pixels, FIntPoint Size, bool bTerminal) const
	{
		const double Start = FPlatformTime::Seconds();
		return Async(EAsyncExecution::ThreadPool, [Pixels = MoveTemp(Pixels), Size, bObserve = bObservation, bTerminal, Start]() mutable
		{
			FEncodedExposure Frame;
			for (FColor& Pixel : Pixels) Pixel.A = 255;
			if (FCaptureImageProcessing::CompressPixels(Pixels, Size, bObserve ? TEXT("jpg") : TEXT("png"),
				bObserve ? 91 : -1, Frame.Image, Frame.Error) && bObserve)
			{
				// Only visible pixels contribute. This grid measures change, never game state.
				constexpr int32 Columns = 32, Rows = 18;
				Frame.Luma.Reserve(Columns * Rows);
				for (int32 Y = 0; Y < Rows; ++Y)
					for (int32 X = 0; X < Columns; ++X)
					{
						const auto& P = Pixels[((2*Y+1)*Size.Y/(2*Rows))*Size.X + (2*X+1)*Size.X/(2*Columns)];
						Frame.Luma.Add(uint8((77*P.R + 150*P.G + 29*P.B) >> 8));
					}
				// The decision view preserves more UI detail than a motion thumbnail.
				const int32 Edge = bTerminal ? 832 : 448;
				if (FMath::Max(Size.X, Size.Y) > Edge)
				{
					TArray<FColor> Small;
					FIntPoint SmallSize;
					if (FCaptureImageProcessing::ResizePixelsMaxSize(MoveTemp(Pixels), Size, Edge, Small, SmallSize, Frame.Error))
					{
						Frame.PreviewEdge = Edge;
						FCaptureImageProcessing::CompressPixels(Small, SmallSize, TEXT("jpg"), bTerminal ? 90 : 82, Frame.Small, Frame.Error);
					}
				}
			}
			Frame.Seconds = FPlatformTime::Seconds() - Start;
			return Frame;
		});
	}

	void FCaptureFrameStream::Append(const FString& Operation, FJsonObject& Frame, FEncodedExposure&& Exposure)
	{
		// Bound working storage independently of clip duration. A large image may own a chunk.
		constexpr int32 TargetBytes = 8 * 1024 * 1024;
		const int64 Added = Exposure.Image.Num() + Exposure.Small.Num();
		if (Added > MAX_int32)
		{
			Diagnostic.Append(Contract::FDiagnostic::Failure(TEXT("capture_image_too_large"), TEXT("One encoded frame exceeds the artifact byte array range."), TEXT("capture_chunk"), Operation));
			return;
		}
		if (Bytes.Num() + Added > TargetBytes && !Bytes.IsEmpty()) Flush(Operation);
		Frame.SetNumberField(TEXT("chunk"), Chunks.Num());
		Frame.SetNumberField(TEXT("offset"), Bytes.Num());
		Frame.SetNumberField(TEXT("length"), Exposure.Image.Num());
		Bytes.Append(Exposure.Image.GetData(), int32(Exposure.Image.Num()));
		if (Exposure.Small.Num())
		{
			Frame.SetNumberField(TEXT("preview_length"), Exposure.Small.Num());
			if (Exposure.PreviewEdge > 448) Frame.SetNumberField(TEXT("preview_edge"), Exposure.PreviewEdge);
			Bytes.Append(Exposure.Small.GetData(), int32(Exposure.Small.Num()));
		}
		if (Exposure.Luma.Num()) LumaByFrame.Add(&Frame, MoveTemp(Exposure.Luma));
	}

	void FCaptureFrameStream::Flush(const FString& Operation)
	{
		if (Bytes.IsEmpty()) return;
		const int32 Index = Chunks.Add(MakeShared<FJsonValueObject>(MakeShared<FJsonObject>()));
		auto Work = Async(EAsyncExecution::ThreadPool, [Operation, Data = MoveTemp(Bytes)]()
		{
			const double Start = FPlatformTime::Seconds();
			FPublishedCaptureImage Published;
			FUeAgentResourceTracker Tracker;
			PublishCaptureBytes(Operation, TEXT("pie-runtime-scenario:") + Operation, TEXT("frame_stream"),
				TEXT("uaiframes"), TEXT("application/octet-stream"), Data, Tracker, Published.Artifact,
				Published.Error, TEXT("capture_chunk_write_failed"), TEXT("capture_chunk_readback_failed"));
			const auto Usage = Tracker.Snapshot();
			for (uint8 I = 0; I <= static_cast<uint8>(EUeAgentResourceDimension::EstimatedMemoryBytes); ++I)
			{
				const auto Dimension = static_cast<EUeAgentResourceDimension>(I);
				Published.Charges.Add(Dimension, Usage.Consumed(Dimension));
			}
			Published.ProcessingSeconds = FPlatformTime::Seconds() - Start;
			return Published;
		});
		Jobs.Add(FChunkJob{Index, MoveTemp(Work)});
	}

	bool FCaptureFrameStream::Poll(const FString& Operation, bool bFinish, FUeAgentResourceTracker& Resources)
	{
		for (int32 I = Jobs.Num()-1; I >= 0; --I)
		{
			auto& Job = Jobs[I];
			if (!Job.Future.IsReady()) continue;
			auto Published = Job.Future.Get();
			auto Chunk = Chunks[Job.Index]->AsObject();
			Chunk->SetNumberField(TEXT("publish_seconds"), Published.ProcessingSeconds);
			if (!Published.Error.IsEmpty()) Diagnostic.Append(Published.Error);
			else Chunk->SetField(TEXT("artifact_ref"), Published.Artifact);
			Contract::FDiagnostic ChargeError;
			if (!Resources.TryChargeMany(Published.Charges, TEXT("capture_chunk"), ChargeError)) Diagnostic.Append(ChargeError);
			Jobs.RemoveAtSwap(I);
		}
		if (bFinish && CanAppend()) Flush(Operation);
		return Jobs.IsEmpty() && Bytes.IsEmpty();
	}

	bool FCaptureFrameStream::Change(const FJsonObject& Previous, const FJsonObject& Current, double& Value) const
	{
		const auto* A = LumaByFrame.Find(&Previous);
		const auto* B = LumaByFrame.Find(&Current);
		if (!A || !B || A->IsEmpty() || A->Num() != B->Num()) return false;
		int32 Sum = 0;
		for (int32 K = 0; K < A->Num(); ++K) Sum += FMath::Abs(int32((*A)[K]) - (*B)[K]);
		Value = double(Sum) / (255.0 * A->Num());
		return true;
	}

	void FCaptureFrameStream::Describe(FJsonObject& Out, const TArray<TSharedPtr<FJsonValue>>& Frames)
	{
		Out.SetStringField(TEXT("frame_codec"), bObservation ? TEXT("jpeg") : TEXT("png"));
		Out.SetArrayField(TEXT("chunks"), Chunks);
		const FJsonObject* Last = nullptr;
		for (const auto& Frame : Frames)
		{
			const auto* Item = Frame->AsObject().Get();
			double Delta = 0.0;
			if (Last && Change(*Last, *Item, Delta))
				Frame->AsObject()->SetNumberField(TEXT("change"), Delta);
			Last = Item;
		}
		LumaByFrame.Reset();
	}
}
