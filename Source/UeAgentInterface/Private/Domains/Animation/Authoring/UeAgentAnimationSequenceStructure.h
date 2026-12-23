// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "Core/Contract/UeAgentDiagnostic.h"

#include "CoreMinimal.h"

class FJsonObject;
class UAnimSequence;

namespace UeAgentAnimationAuthoring {
struct FSamplingGrid
{
  FFrameRate Asset, Compression;
  bool Compress = false;
};
bool ValidateSamplingEndpoint(const UAnimSequence& Sequence,FFrameRate DraftRate,int32 Frames,
    bool bFrameCountSource,bool bRateSource,UE::UAI::Contract::FDiagnostic& OutError, FSamplingGrid* OutGrid = nullptr,
    bool bPopulateAuthoredGrid = false);
bool WriteBoneTrack(UAnimSequence& Sequence, FName Name, const TArray<FVector3f>& Positions,
    const TArray<FQuat4f>& Rotations, const TArray<FVector3f>& Scales, int32 First, bool bFull,
    UE::UAI::Contract::FDiagnostic& OutError, const FString& SourcePath = FString(), FIntVector SourceCounts = FIntVector::ZeroValue);
TSharedPtr<FJsonObject> BuildSequenceCurveAuthoringExample(bool bTransformChannel, float Value);
TSharedPtr<FJsonObject> BuildSequenceTransformCurveExample();
TSharedPtr<FJsonObject> ReadSequenceStructure(UAnimSequence& Sequence, UE::UAI::Contract::FDiagnostic& OutError,
    const FString& VerificationPackage = FString());
bool ApplySequenceStructure(UAnimSequence& Sequence,
                            const TSharedPtr<const FJsonObject>& Document,
                            int32& OutChanges, UE::UAI::Contract::FDiagnostic& OutError,
                            const FString& CanonicalAssetPath = FString());
}
