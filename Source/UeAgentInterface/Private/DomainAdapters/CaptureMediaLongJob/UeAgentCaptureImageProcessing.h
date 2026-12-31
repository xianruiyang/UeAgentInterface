#pragma once

#include "Core/Contract/UeAgentDiagnostic.h"

#include "CoreMinimal.h"

class FJsonObject;

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
	// Only passed between the native producer and the publisher of this capture.
	// Never trust a digest from request JSON or from a previous operation.
	struct FEncodedPng
	{
		FIntPoint Size;
		FString PixelHash;
		bool bUnmodifiedAlpha;
	};
	using FEncodedPngs = TMap<FString, FEncodedPng>;

	/** Pack each tile on arrival. Retain one canvas and the labels, never a second copy of the sequence. */
	class FFrameSheetBuilder final
	{
	public:
		bool Initialize(int32 Count, FIntPoint Size, const TSharedPtr<FJsonObject>& Params, Contract::FDiagnostic& OutError);
		bool Append(const TArray<FColor>& Pixels, FString Label, Contract::FDiagnostic& OutError);
		bool Write(const TSharedPtr<FJsonObject>& Params, const FString& Format, int32 Quality,
			FString& OutFilePath, TSharedPtr<FJsonObject>& OutSheetData, Contract::FDiagnostic& OutError, FEncodedPngs* Pngs = nullptr);

	private:
		int32 FrameCount = 0, Columns = 0, Rows = 0;
		int32 Padding = 8, LabelScale = 3, SheetMaxSize = 0;
		FIntPoint FrameSize = FIntPoint::ZeroValue, RawSize = FIntPoint::ZeroValue;
		TArray<FColor> SheetPixels;
		TArray<FString> FrameLabels;
	};

	class UEAGENTINTERFACE_API FCaptureImageProcessing final
	{
	public:
		static bool ResizePixelsMaxSize(const TArray<FColor>& InPixels, const FIntPoint& InSize, int32 MaxSize, TArray<FColor>& OutPixels, FIntPoint& OutSize, UE::UAI::Contract::FDiagnostic& OutError);
		static bool ResizePixelsMaxSize(TArray<FColor>&& InPixels, const FIntPoint& InSize, int32 MaxSize, TArray<FColor>& OutPixels, FIntPoint& OutSize, UE::UAI::Contract::FDiagnostic& OutError);
		static bool ResizePixelsToSize(const TArray<FColor>& InPixels, const FIntPoint& InSize, const FIntPoint& RequestedSize, TArray<FColor>& OutPixels, FIntPoint& OutSize, UE::UAI::Contract::FDiagnostic& OutError);
		static FString PixelDigest(const void* Data, int64 NumBytes);
		static bool CompressPixels(const TArray<FColor>& Pixels, const FIntPoint& Size, const FString& Format,
			int32 Quality, TArray64<uint8>& Compressed, Contract::FDiagnostic& OutError);
		static bool WriteCompressedImage(const TArray<FColor>& Pixels, const FIntPoint& Size, const FString& Format, int32 Quality, const FString& OutFilePath, UE::UAI::Contract::FDiagnostic& OutError, bool bForceOpaqueAlpha = true, FEncodedPngs* Pngs = nullptr);
		static bool WriteFrameSequenceSheetImage(const TArray<TArray<FColor>>& FramePixels, const TArray<FString>& FrameLabels, const FIntPoint& FrameSize, const TSharedPtr<FJsonObject>& Params, const FString& Format, int32 Quality, FString& OutFilePath, TSharedPtr<FJsonObject>& OutSheetData, UE::UAI::Contract::FDiagnostic& OutError);
	};
}
