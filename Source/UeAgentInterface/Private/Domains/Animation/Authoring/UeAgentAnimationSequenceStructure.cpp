// Copyright Epic Games, Inc. All Rights Reserved.

#include "Domains/Animation/Authoring/UeAgentAnimationSequenceStructure.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/Authoring/UeAgentAnimationEvents.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentBoneSelectedOutput.h"
#include "Misc/PackageName.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringDiagnostics.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringEncodedTypes.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringJsonFields.h"
#include "Utilities/AuthoringCore/UeAgentNativeNormalizationIntent.h"
#include "JsonUtils/JsonPointer.h"

#include "Animation/AnimCompressionTypes.h"
#include <numeric>
#include "Animation/AnimData/IAnimationDataController.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Math/QuatRotationTranslationMatrix.h"
#include "MovieScene.h"
#include "MovieSceneSequence.h"
#include "Rigs/FKControlRig.h"
#include "Sequencer/MovieSceneControlRigParameterSection.h"
#include "Sequencer/MovieSceneControlRigParameterTrack.h"
#include "Animation/AnimData/CurveIdentifier.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimTypes.h"
#include "Animation/Skeleton.h"
#include "Curves/RealCurve.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Misc/CoreMisc.h"
#include "Misc/FrameRate.h"
#include "Misc/ScopeExit.h"
#include "UObject/Class.h"
#include "UObject/NoExportTypes.h"
#include "Utilities/UeAgentCurveJson.h"
#include "Utilities/UeAgentPropertyValueCodec.h"
#include "Utilities/AuthoringObjectApply/UeAgentAuthoringObjectApply.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringObjectMetadata.h"

namespace UeAgentAnimationAuthoring {
namespace {
using FCodecOptions = UeAgentPropertyValueCodec::FOptions;
const TCHAR* TransformChannels[] = {TEXT("position"), TEXT("rotation"), TEXT("scale")};
const TCHAR* VectorAxes[] = {TEXT("x"), TEXT("y"), TEXT("z")};

UE::UAI::Contract::FDiagnostic NativeFailure(const FString& Code,
    const FString& Reason, const FString& Subject = FString()) {
  auto Diagnostic = UE::UAI::Contract::FDiagnostic::Failure(Code, Reason, TEXT("animation_apply"));
  Diagnostic.SourceKind = TEXT("native_result");
  Diagnostic.SubjectId = Subject;
  return Diagnostic;
}

UE::UAI::Contract::FDiagnostic ControllerFailure(const FString& Code,
    const FString& Reason, const FName Name, const FString& Operation) {
  auto Diagnostic = NativeFailure(Code, Reason, Name.ToString());
  Diagnostic.PropertyPath = Operation;
  const auto Actual = MakeShared<FJsonObject>();
  Actual->SetStringField(TEXT("record"), Name.ToString());
  Actual->SetBoolField(TEXT("controller_accepted"), false);
  Diagnostic.ActualValue = MakeShared<FJsonValueObject>(Actual);
  const auto Expected = MakeShared<FJsonObject>();
  Expected->SetBoolField(TEXT("controller_accepted"), true);
  Diagnostic.ExpectedValue = MakeShared<FJsonValueObject>(Expected);
  Diagnostic.MutationMayHaveStarted = true;
  return Diagnostic;
}

TSharedPtr<FJsonValue> FrameRateValue(const FFrameRate& Rate) {
  const auto Value = MakeShared<FJsonObject>();
  Value->SetNumberField(TEXT("numerator"), Rate.Numerator);
  Value->SetNumberField(TEXT("denominator"), Rate.Denominator);
  return MakeShared<FJsonValueObject>(Value);
}

} // namespace

bool ValidateSamplingEndpoint(const UAnimSequence& Sequence,FFrameRate DraftRate,int32 Frames,
    bool bFrameCountSource,bool bRateSource,UE::UAI::Contract::FDiagnostic& OutError, FSamplingGrid* OutGrid, bool bPopulateAuthoredGrid) {
  const FFrameRate AssetRate = bPopulateAuthoredGrid ? DraftRate : Sequence.GetSamplingFrameRate();
  const ITargetPlatform* Platform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
  const bool bCompress = Platform && Sequence.GetSkeleton() && Sequence.CanBeCompressed();
  // Populated installs a fresh FPerPlatformFrameRate from the model rate in UE.
  const FFrameRate CompressionRate = bPopulateAuthoredGrid ? DraftRate :
      UE::Anim::Compression::GetCompressionFrameRate(Sequence, bCompress ? Platform : nullptr);

  if (OutGrid) *OutGrid = {AssetRate, CompressionRate, bCompress};
  auto Step = [&](FFrameRate R) {
    const int64 A = int64(DraftRate.Numerator) * R.Denominator, B = int64(DraftRate.Denominator) * R.Numerator;
    return A / std::gcd(A, B);
  };
  auto CheckEndpoint = [&](FFrameRate Rate, FFrameTime Endpoint, const TCHAR* Grid) {
    if ((!OutGrid || Frames % Step(Rate) == 0) && FMath::IsNearlyZero(Endpoint.GetSubFrame())) return true;
    FString Reason = FString::Printf(TEXT("The draft has %d frame intervals at %d/%d fps. Its endpoint falls at %.12g intervals on the %s grid (%d/%d fps), with a subframe of %.9g. Unreal requires a whole interval."),
        Frames, DraftRate.Numerator, DraftRate.Denominator, Endpoint.AsDecimal(), Grid,
        Rate.Numerator, Rate.Denominator, Endpoint.GetSubFrame());
    const int64 AssetStep = Step(AssetRate), CompressionStep = bCompress ? Step(CompressionRate) : 1;
    const int64 Factor = CompressionStep / std::gcd(AssetStep, CompressionStep);
    if (AssetStep <= MAX_int32 / Factor) {
      const int64 Stride = AssetStep * Factor;
      const int64 Lower = Frames / Stride * Stride;
      Reason += FString::Printf(TEXT(" Nearest compatible model interval counts: %lld and %lld (positive counts only)."), Lower, Lower + Stride);
    }
    if (bCompress && Rate != CompressionRate) {
      Reason += FString::Printf(TEXT(" The running platform compresses at %d/%d fps."), CompressionRate.Numerator, CompressionRate.Denominator);
    }

    OutError = UeAgentAuthoringDiagnostics::MakeValueFailure(TEXT("animation_sequence_sampling_endpoint_incompatible"),
        bRateSource ? TEXT("/frame_rate") : TEXT("/number_of_frames"),
        MakeShared<FJsonValueString>(TEXT("endpoint on a whole sampling interval")),
        bRateSource ? FrameRateValue(DraftRate) : MakeShared<FJsonValueNumber>(Frames), TEXT("animation_apply"), Reason);
    OutError.SourceKind = bFrameCountSource || bRateSource ? TEXT("related_input") : TEXT("native_result");
    return false;
  };

  // BracketClosed transforms the model interval count onto the asset grid.
  if (DraftRate != AssetRate && !CheckEndpoint(AssetRate, FFrameRate::TransformTime(Frames, DraftRate, AssetRate),
      bCompress && CompressionRate == AssetRate ? TEXT("asset and compression") : TEXT("asset sampling"))) return false;
  // FetchData samples the model's double play length, even when both rates match.
  return !bCompress || CheckEndpoint(CompressionRate, CompressionRate.AsFrameTime(DraftRate.AsSeconds(Frames)), TEXT("running-platform compression"));
}

namespace {
// Both Sequencer controller write paths store Euler channels. Quat::Rotator
// snaps near-vertical pitches to a pole, discarding a real part of the
// requested rotation. Recover only that reproducible conversion loss.
bool RestoreSequencerPole(UAnimSequence& Sequence, FName Bone, FFrameNumber Frame,
                          const FQuat4f& Requested, const FQuat4f& Stored) {
  if (!Requested.IsNormalized() || !Stored.IsNormalized()) return false;
  const FQuat Q = FQuat(Requested).GetNormalized();
  const auto MatchesPole = [&Stored](const FVector& Angles) {
    return FMath::Abs(Angles.Y) == 90.0 &&
           Stored.Equals(FQuat4f(FQuat::MakeFromEuler(Angles)), UE_KINDA_SMALL_NUMBER);
  };
  if (!MatchesPole(Q.Euler()) && !MatchesPole(FVector(Requested.Euler()))) return false;
  UMovieSceneSequence* SequenceModel = Cast<UMovieSceneSequence>(Sequence.GetDataModelInterface().GetObject());
  UMovieScene* Scene = SequenceModel ? SequenceModel->GetMovieScene() : nullptr;
  if (!Scene) return false;
  auto& Model = *Sequence.GetDataModel();
  IAnimationDataModel::FEvaluationAndModificationLock Lock(Model);
  for (UMovieSceneTrack* Track : Scene->GetTracks()) {
    if (!IsValid(Track) || !Track->IsA<UMovieSceneControlRigParameterTrack>()) continue;
    for (UMovieSceneSection* Item : Track->GetAllSections()) {
      auto* Section = Cast<UMovieSceneControlRigParameterSection>(Item);
      const auto* Rig = Section ? Cast<UFKControlRig>(Section->GetControlRig()) : nullptr;
      if (!Rig || Rig->GetApplyMode() != EControlRigFKRigExecuteMode::Direct) continue;
      const FName Control = UFKControlRig::GetControlName(Bone, ERigElementType::Bone);
      auto* Curve = Section->GetTransformParameterNamesAndCurves().FindByPredicate(
          [Control](const FTransformParameterNameAndCurves& Row) { return Row.ParameterName == Control; });
      if (!Curve) return false;
      FVector OldAngles;
      for (int32 Axis = 0; Axis < 3; ++Axis) {
        float Value;
        if (!Curve->Rotation[Axis].Evaluate(Frame, Value)) return false;
        OldAngles[Axis] = Value;
      }
      if (!Stored.Equals(FQuat4f(FQuat::MakeFromEuler(OldAngles)), UE_KINDA_SMALL_NUMBER)) return false;
      FRotator Precise = FQuatRotationMatrix(Q).Rotator();
      FRotator::MakeFromEuler(OldAngles).SetClosestToMe(Precise);
      const FVector Angles = OldAngles + (Precise - FRotator::MakeFromEuler(OldAngles)).GetNormalized().Euler();
      if (!Requested.Equals(FQuat4f(FQuat::MakeFromEuler(Angles)), UE_KINDA_SMALL_NUMBER)) return false;

      // A constant native channel can contain just one key. Pin the
      // neighbouring samples before changing it, including across edits.
      for (int32 Axis = 0; Axis < 3; ++Axis) {
        auto& Channel = Curve->Rotation[Axis];
        auto Data = Channel.GetData();
        for (int32 Offset : {-1, 1}) {
          const FFrameNumber At(Frame.Value + Offset);
          if (At.Value < 0 || At.Value >= Model.GetNumberOfKeys() || Data.FindKey(At) != INDEX_NONE) continue;
          float Neighbour;
          if (!Channel.Evaluate(At, Neighbour)) return false;
          Channel.AddLinearKey(At, Neighbour);
        }
        FMovieSceneFloatValue Key(static_cast<float>(Angles[Axis]));
        Key.InterpMode = RCIM_Linear;
        Data.UpdateOrAddKey(Frame, Key);
      }
      // All callers are inside the controller bracket that dispatched
      // TrackChanged. The model refreshes its proxy and GUID at bracket close.
      Section->MarkAsChanged();
      return true;
    }
  }
  return false;
}
} // namespace

bool WriteBoneTrack(UAnimSequence& Sequence, FName Name, const TArray<FVector3f>& Positions,
    const TArray<FQuat4f>& Rotations, const TArray<FVector3f>& Scales, int32 First, bool bFull,
    UE::UAI::Contract::FDiagnostic& OutError, const FString& SourcePath, FIntVector SourceCounts) {
  auto& Controller = Sequence.GetController();
  const auto* Model = Sequence.GetDataModel();
  if (!Model || Positions.IsEmpty() || Positions.Num() != Rotations.Num() || Positions.Num() != Scales.Num() ||
      First < 0 || int64(First) + Positions.Num() > Model->GetNumberOfKeys() || (bFull && First != 0)) {
    OutError = NativeFailure(TEXT("animation_sequence_invalid_track_span"), TEXT("Invalid native track key span."), Name.ToString());
    return false;
  }
  const bool bTrackReady = Model->IsValidBoneTrackName(Name) || Controller.AddBoneCurve(Name, false);
  const bool bKeysWritten = bTrackReady && (bFull ? Controller.SetBoneTrackKeys(Name, Positions, Rotations, Scales, false) : Controller.UpdateBoneTrackKeys(Name, FInt32Range(First, First + Positions.Num()), Positions, Rotations, Scales, false));
  if (!bKeysWritten) {
    OutError = ControllerFailure(TEXT("animation_sequence_set_bone_track_failed"),
        bTrackReady ? TEXT("The native animation controller did not write the bone track keys.")
            : TEXT("The native animation controller did not add the requested bone track."),
        Name, bTrackReady ? TEXT("set_bone_track_keys") : TEXT("add_bone_track"));
    return false;
  }
  // The Sequencer controller can report an inner write error yet return true.
  // Read authored sample frames, allowing native constant compression and
  // quaternion/Euler representation changes instead of comparing raw arrays.
  TArray<FFrameNumber> SampleFrames;
  TArray<FTransform> Samples;
  SampleFrames.Reserve(Positions.Num());
  Samples.Reserve(Positions.Num());
  for (int32 Index = 0; Index < Positions.Num(); ++Index) SampleFrames.Emplace(First + Index);
  Model->GetBoneTrackTransforms(Name, SampleFrames, Samples);
  bool bRepaired = false;
  if (Samples.Num() == Positions.Num()) {
    for (int32 Index = 0; Index < Samples.Num(); ++Index) {
      const FQuat4f Stored(Samples[Index].GetRotation());
      if (!Rotations[Index].Equals(Stored, UE_KINDA_SMALL_NUMBER) &&
          RestoreSequencerPole(Sequence, Name, SampleFrames[Index], Rotations[Index], Stored)) {
        bRepaired = true;
      }
    }
  }
  if (bRepaired) {
    Samples.Reset();
    Model->GetBoneTrackTransforms(Name, SampleFrames, Samples);
  }
  for (int32 Index = 0; Index < Positions.Num(); ++Index) {
    const FTransform3f Expected(Rotations[Index], Positions[Index], Scales[Index]);
    const FTransform3f Actual(Samples.Num() == Positions.Num() ? Samples[Index]
        : Model->GetBoneTrackTransform(Name, SampleFrames[Index]));
    // Keep the native sample oracle, including quaternion sign equivalence.
    // Each failed channel supplies its own facts; no transform is re-compared as JSON.
    const bool bTranslation = Actual.TranslationEquals(Expected, UE_KINDA_SMALL_NUMBER);
    const bool bRotation = Actual.RotationEquals(Expected, UE_KINDA_SMALL_NUMBER);
    const bool bScale = Actual.Scale3DEquals(Expected, UE_KINDA_SMALL_NUMBER);
    if (!bTranslation || !bRotation || !bScale) {
      const TCHAR* Channel = !bTranslation ? TEXT("PosKeys") : !bRotation ? TEXT("RotKeys") : TEXT("ScaleKeys");
      const int32 Count = !bTranslation ? SourceCounts.X : !bRotation ? SourceCounts.Y : SourceCounts.Z;
      const int32 AuthoredIndex = Count == 1 ? 0 : First + Index;
      FString Reason = FString::Printf(TEXT("Bone %s sample %d did not retain %s."), *Name.ToString(), First + Index, Channel);
      if (bTranslation && !bRotation) {
        const FQuat Q = FQuat(Expected.GetRotation()).GetNormalized();
        const FQuat Stored = FQuat(Actual.GetRotation()).GetNormalized();
        Reason += FString::Printf(TEXT(" Rotation error %.7g deg. Expected xyzw [%.9g,%.9g,%.9g,%.9g], read [%.9g,%.9g,%.9g,%.9g]."),
            FMath::RadiansToDegrees(Q.AngularDistance(Stored)), Q.X, Q.Y, Q.Z, Q.W, Stored.X, Stored.Y, Stored.Z, Stored.W);
      }
      OutError = UE::UAI::Contract::FDiagnostic::Failure(TEXT("animation_sequence_bone_key_not_retained"),
          Reason, TEXT("animation_apply"));
      OutError.SubjectId = Name.ToString();
      OutError.SourceKind = TEXT("related_input");
      OutError.Source.JsonPath = SourcePath + FString::Printf(TEXT("/fields/%s/items/%d"), Channel, AuthoredIndex);
      OutError.ExpectedValuePresent = true;
      OutError.ActualValuePresent = true;
      if (bTranslation && !bRotation) {
        const FQuat4f ExpectedRotation = Expected.GetRotation(), ActualRotation = Actual.GetRotation();
        OutError.ExpectedValue = UeAgentPropertyValueCodec::EncodeStructValue(
            TVariantStructure<FQuat4f>::Get(), &ExpectedRotation, &Sequence, FCodecOptions());
        OutError.ActualValue = UeAgentPropertyValueCodec::EncodeStructValue(
            TVariantStructure<FQuat4f>::Get(), &ActualRotation, &Sequence, FCodecOptions());
      } else {
        const FVector3f ExpectedVector = !bTranslation ? Expected.GetTranslation() : Expected.GetScale3D();
        const FVector3f ActualVector = !bTranslation ? Actual.GetTranslation() : Actual.GetScale3D();
        for (int32 Component = 0; Component < 3; ++Component) {
          if (FMath::Abs(ExpectedVector[Component] - ActualVector[Component]) <= UE_KINDA_SMALL_NUMBER) continue;
          OutError.Source.JsonPath += FString::Printf(TEXT("/components/%d"), Component);
          OutError.ExpectedValue = MakeShared<FJsonValueNumber>(ExpectedVector[Component]);
          OutError.ActualValue = MakeShared<FJsonValueNumber>(ActualVector[Component]);
          break;
        }
      }
      return false;
    }
  }
  return true;
}

namespace {
FAnimationCurveIdentifier TransformChannel(FName Name, int32 Channel, int32 Axis) {
  FAnimationCurveIdentifier Id(Name, ERawCurveTrackTypes::RCT_Transform);
  Id.Channel = static_cast<ETransformCurveChannel>(Channel);
  Id.Axis = static_cast<EVectorCurveChannel>(Axis);
  return Id;
}

TSharedPtr<FJsonObject> ReadCurve(const FRichCurve& Curve, bool bAttributes = true) {
  auto Result = UeAgentCurveJson::BuildFloatCurveJson(Curve, TEXT(""), TEXT(""), true);
  // Animation's controller exposes keys and extrapolation, not curve defaults.
  Result->GetObjectField(TEXT("channels"))->GetObjectField(TEXT("value"))->RemoveField(TEXT("default_value"));
  // The native Sequencer controller exposes extrapolation edits only for scalar curves.
  if (!bAttributes) {
    Result->RemoveField(TEXT("pre_infinity_extrap"));
    Result->RemoveField(TEXT("post_infinity_extrap"));
  }
  return Result;
}

bool DecodeCurve(const TSharedPtr<FJsonValue>& Value, FRichCurve& Curve,
                 const FString& Path, bool bAttributes, UE::UAI::Contract::FDiagnostic& OutError) {
  const TSharedPtr<FJsonObject>* Object = nullptr;
  if (!Value || !Value->TryGetObject(Object) || !Object || !Object->IsValid()) {
    OutError = UeAgentAuthoringDiagnostics::MakeValueFailure(TEXT("animation_curve_expected_object"), Path,
        MakeShared<FJsonValueString>(TEXT("curve object")), Value, TEXT("curve_decode"), TEXT("An animation curve must be an object containing channels.value."));
    return false;
  }
  auto RejectUnsupported = [&](const TSharedPtr<FJsonObject>& Container, const FString& Field,
                               const FString& FieldPath, const FString& Code, const FString& Reason) {
    if (!Container || !Container->HasField(Field)) return false;
    OutError = UeAgentAuthoringDiagnostics::MakeValueFailure(Code, FieldPath,
        MakeShared<FJsonValueString>(TEXT("field omitted")), Container->TryGetField(Field), TEXT("curve_decode"), Reason);
    return true;
  };
  const TSharedPtr<FJsonObject>* Channels = nullptr;
  const TSharedPtr<FJsonObject>* Channel = nullptr;
  if ((*Object)->TryGetObjectField(TEXT("channels"), Channels) && Channels && *Channels)
    (*Channels)->TryGetObjectField(TEXT("value"), Channel);
  const auto ChannelObject = Channel ? *Channel : nullptr;
  if (RejectUnsupported(ChannelObject, TEXT("default_value"), Path + TEXT("/channels/value/default_value"),
      TEXT("animation_curve_default_not_supported_by_controller"),
      TEXT("Animation curves do not expose a writable default_value. Omit it and author keys instead."))) return false;
  if (!bAttributes) {
    for (const FString Field : {FString(TEXT("pre_infinity_extrap")), FString(TEXT("post_infinity_extrap"))}) {
      const FString Reason = TEXT("The animation controller cannot edit extrapolation on transform-curve channels. Omit this field.");
      if (RejectUnsupported(*Object, Field, Path + TEXT("/") + Field,
            TEXT("animation_transform_curve_extrapolation_not_supported"), Reason)
          || RejectUnsupported(ChannelObject, Field, Path + TEXT("/channels/value/") + Field,
            TEXT("animation_transform_curve_extrapolation_not_supported"), Reason)) return false;
    }
  }
  TArray<UE::UAI::Contract::FDiagnostic> Issues;
  if (!UeAgentCurveJson::ApplyChannelJsonToRichCurve(*Object, TEXT("value"), Curve, Path, Issues)) {
    OutError = UeAgentAuthoringDiagnostics::MakeIssuesFailure(
        TEXT("animation_curve_invalid"), Issues, TEXT("curve_decode"));
    return false;
  }
  return true;
}

bool WriteCurve(IAnimationDataController& Controller, const FAnimationCurveIdentifier& Id,
                const FRichCurve& Curve, const FString& IntentPath, UE::UAI::Contract::FDiagnostic& OutError) {
  const bool bRecord = UeAgentNativeNormalizationIntent::IsValueRecording();
  const bool bAttributes = Id.CurveType == ERawCurveTrackTypes::RCT_Float;
  TSharedPtr<FJsonValue> Source;
  if (bRecord) Source = MakeShared<FJsonValueObject>(ReadCurve(Curve, bAttributes));
  FCurveAttributes Attributes;
  Attributes.SetPreExtrapolation(Curve.PreInfinityExtrap);
  Attributes.SetPostExtrapolation(Curve.PostInfinityExtrap);
  if (!Controller.SetCurveKeys(Id, Curve.GetConstRefOfKeys(), false)) {
    OutError = UE::UAI::Contract::FDiagnostic::Failure(TEXT("animation_curve_controller_keys_failed"), TEXT("The native controller could not write the curve keys."), TEXT("animation_apply"), FString::Printf(TEXT("%s:type=%d:channel=%d:axis=%d:transforms=%d:readable=%d:model=%s"),
        *Id.CurveName.ToString(), int32(Id.CurveType), int32(Id.Channel), int32(Id.Axis),
        Controller.GetModel()->GetTransformCurves().Num(), Controller.GetModel()->FindRichCurve(Id) != nullptr,
        *Controller.GetModelInterface().GetObject()->GetClass()->GetPathName()));
    OutError.SemanticPointer = IntentPath;
    OutError.Source.JsonPath = IntentPath;
    OutError.SourceKind = TEXT("native_result");
    OutError.SubjectId = Id.CurveName.ToString();
    OutError.PropertyPath = TEXT("curve_keys");
    const auto Actual = MakeShared<FJsonObject>();
    Actual->SetBoolField(TEXT("controller_accepted"), false);
    Actual->SetNumberField(TEXT("requested_key_count"), Curve.GetConstRefOfKeys().Num());
    OutError.ActualValue = MakeShared<FJsonValueObject>(Actual);
    const auto Expected = MakeShared<FJsonObject>();
    Expected->SetBoolField(TEXT("controller_accepted"), true);
    OutError.ExpectedValue = MakeShared<FJsonValueObject>(Expected);
    OutError.MutationMayHaveStarted = true;
    return false;
  }
  const FRichCurve* Written = Controller.GetModel()->FindRichCurve(Id);
  if (!Written || Written->PreInfinityExtrap != Curve.PreInfinityExtrap ||
      Written->PostInfinityExtrap != Curve.PostInfinityExtrap) {
    if (!Controller.SetCurveAttributes(Id, Attributes, false)) {
      OutError = UE::UAI::Contract::FDiagnostic::Failure(TEXT("animation_curve_controller_attributes_failed"), TEXT("The native controller could not write the curve attributes."), TEXT("animation_apply"), FString::Printf(TEXT("%s:channel=%d:axis=%d:readable=%d"),
          *Id.CurveName.ToString(), int32(Id.Channel), int32(Id.Axis), Written != nullptr));
      OutError.SemanticPointer = IntentPath;
      OutError.Source.JsonPath = IntentPath;
      OutError.SourceKind = TEXT("native_result");
      OutError.SubjectId = Id.CurveName.ToString();
      OutError.PropertyPath = TEXT("curve_attributes");
      OutError.ActualValue = MakeShared<FJsonValueBoolean>(false);
      OutError.ExpectedValue = MakeShared<FJsonValueBoolean>(true);
      OutError.MutationMayHaveStarted = true;
      return false;
    }
  }
  if (bRecord) {
    const FRichCurve* Normalized = Controller.GetModel()->FindRichCurve(Id);
    if (!Normalized) {
      auto Warning = UE::UAI::Contract::FDiagnostic::Failure(TEXT("animation_curve_native_readback_missing"), TEXT("The native curve was not available for readback."), TEXT("native_normalization_observation"));
      Warning.SemanticPointer = IntentPath;
      Warning.Source.JsonPath = IntentPath;
      Warning.SourceKind = TEXT("native_result");
      Warning.SubjectId = Id.CurveName.ToString();
      Warning.ActualValue = MakeShared<FJsonValueNull>();
      Warning.ExpectedValue = MakeShared<FJsonValueString>(TEXT("readable native curve"));
      UeAgentAuthoringDiagnostics::ReportConsistencyWarning(Warning);
    }
    else if (!UeAgentNativeNormalizationIntent::RecordValue(IntentPath, Source,
          MakeShared<FJsonValueObject>(ReadCurve(*Normalized, bAttributes)), OutError)) {
      OutError.SemanticPointer = IntentPath;
      OutError.Source.JsonPath = IntentPath;
      UeAgentAuthoringDiagnostics::ReportConsistencyWarning(FString(), OutError, TEXT("native_normalization_observation"));
      OutError.Reset();
    }
  }
  return true;
}

TSharedPtr<FJsonValue> EncodeTrack(const FRawAnimSequenceTrack& Track, UAnimSequence& Sequence,
                                   TSharedPtr<FJsonObject>* RecordedDefinition = nullptr) {
  auto* Struct = FRawAnimSequenceTrack::StaticStruct();
  if (!UeAgentAuthoringEncodedTypes::FScope::IsActive())
    return UeAgentPropertyValueCodec::EncodeStructValue(Struct, &Track, &Sequence, FCodecOptions());

  // Each raw channel has a fixed native element type (Vector3f or Quat4f).
  // Retain its full reflected field/element declaration once per track. There
  // are no dynamic per-sample schemas, owned objects or omitted members here.
  FCodecOptions Options;
  Options.bCaptureStructFieldDescriptors = true;
  Options.bCaptureTypeProvenance = false;
  TSharedPtr<FJsonObject> Definition;
  auto Value = UeAgentPropertyValueCodec::EncodeStructValue(Struct, &Track, &Sequence, Options, 0, &Definition);
  if (RecordedDefinition) *RecordedDefinition = Definition;
  UeAgentAuthoringEncodedTypes::FScope::RecordClosedValue(Value, UeAgentAuthoringTypeDescriptors::DescribeStruct(Struct), Definition);
  return Value;
}

FRawAnimSequenceTrack ReadTrack(const IAnimationDataModel& Model, FName Name) {
  TArray<FTransform> Transforms;
  Model.GetBoneTrackTransforms(Name, Transforms);
  FRawAnimSequenceTrack Track;
  Track.PosKeys.Reserve(Transforms.Num());
  Track.RotKeys.Reserve(Transforms.Num());
  Track.ScaleKeys.Reserve(Transforms.Num());
  for (const FTransform& Transform : Transforms) {
    Track.PosKeys.Add(FVector3f(Transform.GetTranslation()));
    Track.RotKeys.Add(FQuat4f(Transform.GetRotation()));
    Track.ScaleKeys.Add(FVector3f(Transform.GetScale3D()));
  }
  // The document codec already accepts a constant vector per channel.
  // Keep every rotation as the track's sample clock, even when stationary.
  // Collapse only bit-identical values; never infer constancy by tolerance.
  const auto Collapse = [](TArray<FVector3f>& Keys) {
    for (int32 I = 1; I < Keys.Num(); ++I) {
      if (FMemory::Memcmp(&Keys[0], &Keys[I], sizeof(FVector3f)) != 0) return;
    }
    if (Keys.Num() > 1) Keys.SetNum(1);
  };
  Collapse(Track.PosKeys);
  Collapse(Track.ScaleKeys);
  return Track;
}

bool DecodeTrack(const TSharedPtr<FJsonValue>& Value, FRawAnimSequenceTrack& Track,
                 UAnimSequence& Sequence, UE::UAI::Contract::FDiagnostic& OutError,
                 const FString& CanonicalAssetPath) {
  const TSharedPtr<FJsonObject>* Object = nullptr;
  const TSharedPtr<FJsonObject>* Fields = nullptr;
  if (!Value || !Value->TryGetObject(Object) || !Object ||
      !(*Object)->TryGetObjectField(TEXT("fields"), Fields) || !Fields) {
    const bool bTrackObject = Object && Object->IsValid();
    OutError = UeAgentAuthoringDiagnostics::MakeValueFailure(TEXT("animation_bone_track_fields_expected"),
        bTrackObject ? TEXT("/fields") : TEXT("/"), MakeShared<FJsonValueString>(TEXT("object")),
        bTrackObject ? (*Object)->TryGetField(TEXT("fields")) : Value, TEXT("animation_apply"),
        bTrackObject ? TEXT("The encoded bone track requires a fields object.")
            : TEXT("Each bone track must be an encoded track object."));
    return false;
  }
  TArray<TSharedPtr<FJsonValue>> Descriptors;
  for (const auto& Field : (*Fields)->Values) {
    const auto Descriptor = MakeShared<FJsonObject>();
    Descriptor->SetStringField(TEXT("property_path"), UaiJson::Name(Field.Key));
    Descriptor->SetField(TEXT("value"), Field.Value);
    Descriptors.Add(MakeShared<FJsonValueObject>(Descriptor));
  }
  UeAgentAuthoringObjectApply::FOptions Options;
  Options.DiagnosticTargetPath = CanonicalAssetPath;
  Options.bCompactValues = true;
  Options.bEmitEditorNotifications = false;
  Options.bMarkPackageDirty = false;
  Options.AuthorizeProperty = [](const FProperty* Property) {
    return Property && Property->GetOwnerStruct() == FRawAnimSequenceTrack::StaticStruct();
  };
  UeAgentAuthoringObjectApply::FPreparedApply Prepared;
  UeAgentAuthoringObjectApply::FFailure Failure;
  UeAgentAuthoringObjectApply::FApplyResult Applied;
  if (!UeAgentAuthoringObjectApply::PrepareStruct(FRawAnimSequenceTrack::StaticStruct(),
          &Track, &Sequence, Descriptors, Options, Prepared, Failure)) {
    OutError = Failure.Diagnostic;
    UeAgentAuthoringDiagnostics::PrefixDocumentFailure(OutError, TEXT("/fields"), true);
    return false;
  }
  if (!UeAgentAuthoringObjectApply::ApplyPrepared(Prepared, Applied)) {
    OutError = Applied.Diagnostic;
    UeAgentAuthoringDiagnostics::PrefixDocumentFailure(OutError, TEXT("/fields"), true);
    return false;
  }
  return true;
}

// A constant component is stored once by UE. The controller consumes equally
// sized components; expand only edited tracks, preserving all other model data.
template<typename T>
bool ExpandConstant(TArray<T>& Keys, int32 Count) {
  if (Keys.Num() == 1 && Count > 1) {
    const T Value = Keys[0];
    Keys.Init(Value, Count);
  }
  return Keys.Num() == Count;
}
}

TSharedPtr<FJsonObject> BuildSequenceCurveAuthoringExample(bool bTransformChannel, float Value) {
  FRichCurve Curve;
  Curve.AddKey(0.f, Value);
  return ReadCurve(Curve, !bTransformChannel);
}

TSharedPtr<FJsonObject> BuildSequenceTransformCurveExample() {
  auto Result = MakeShared<FJsonObject>();
  for (int32 Channel = 0; Channel < UE_ARRAY_COUNT(TransformChannels); ++Channel) {
    auto Axes = MakeShared<FJsonObject>();
    for (const TCHAR* Axis : VectorAxes)
      Axes->SetObjectField(Axis, BuildSequenceCurveAuthoringExample(true, Channel == 2 ? 1.f : 0.f));
    Result->SetObjectField(TransformChannels[Channel], Axes);
  }
  return Result;
}

// Only live for a selected output transaction. Each observation is read
// independently from the current model, including after the disk reopen.
struct FTrackObservations {
  struct FEntry {
    FRawAnimSequenceTrack Raw;
    TSharedPtr<FJsonValue> Value;
    TSharedPtr<FJsonObject> Definition;
  };
  TMap<FName, FEntry> Tracks;
  TSharedPtr<FJsonValue> Observe(UAnimSequence& Sequence, FName Name, FRawAnimSequenceTrack&& Raw) {
    auto& Entry = Tracks.FindOrAdd(Name);
    const auto Same = [](const auto& L, const auto& R) {
      return L.Num() == R.Num() && (L.IsEmpty() ||
          FMemory::Memcmp(L.GetData(), R.GetData(), L.Num() * sizeof(L[0])) == 0);
    };
    if (Entry.Value && Entry.Definition && Same(Entry.Raw.PosKeys, Raw.PosKeys) &&
        Same(Entry.Raw.RotKeys, Raw.RotKeys) && Same(Entry.Raw.ScaleKeys, Raw.ScaleKeys)) {
      UeAgentAuthoringEncodedTypes::FScope::RecordClosedValue(Entry.Value,
          UeAgentAuthoringTypeDescriptors::DescribeStruct(FRawAnimSequenceTrack::StaticStruct()), Entry.Definition);
    } else {
      Entry.Raw = MoveTemp(Raw);
      Entry.Value = EncodeTrack(Entry.Raw, Sequence, &Entry.Definition);
    }
    return Entry.Value;
  }
};

TSharedPtr<FJsonObject> ReadSequenceStructure(UAnimSequence& Sequence, UE::UAI::Contract::FDiagnostic& OutError,
                                             const FString& VerificationPackage) {
  const IAnimationDataModel* Model = Sequence.GetDataModel();
  if (!Model) {
    OutError = NativeFailure(TEXT("animation_sequence_data_model_missing"), TEXT("The animation sequence has no data model to read."));
    OutError.InternalContext = Sequence.GetPathName();
    OutError.ActualValue = MakeShared<FJsonValueNull>();
    OutError.ExpectedValue = MakeShared<FJsonValueString>(TEXT("IAnimationDataModel"));
    return nullptr;
  }
  const auto Document = MakeShared<FJsonObject>();
  Document->SetStringField(TEXT("skeleton"), Sequence.GetSkeleton() ? Sequence.GetSkeleton()->GetPathName() : FString());
  const FFrameRate FrameRate = Model->GetFrameRate();
  Document->SetField(TEXT("frame_rate"), UeAgentPropertyValueCodec::EncodeStructValue(
      TBaseStructure<FFrameRate>::Get(), &FrameRate, &Sequence, FCodecOptions()));
  Document->SetNumberField(TEXT("number_of_frames"), Model->GetNumberOfFrames());
  const auto Tracks = MakeShared<FJsonObject>();
  TArray<FName> Names;
  Model->GetBoneTrackNames(Names);
  FTrackObservations* Observations = nullptr;
  TSharedPtr<FTrackObservations> PublishedTracks;
  if (!VerificationPackage.IsEmpty() && UeAgentAuthoringEncodedTypes::FScope::IsActive()) {
    if (auto* Batch = UE::UAI::BoneAuthoring::Output::FSelectedBatch::Get()) {
      if (auto* Product = Batch->Products.Find(FPackageName::ObjectPathToPackageName(VerificationPackage))) {
        if (!Product->TrackObservations) Product->TrackObservations = MakeShared<FTrackObservations>();
        Observations = Product->TrackObservations.Get();
      }
    }
  } else if (VerificationPackage.IsEmpty()) {
    // Hand the immutable verification tree to the final workspace refresh
    // only for the actual reopened product. Observe still reads and checks
    // every raw key. Later edits cannot mutate the transaction cache.
    if (auto* Batch = UE::UAI::BoneAuthoring::Output::FSelectedBatch::Get()) {
      if (auto* Product = Batch->Products.Find(Sequence.GetOutermost()->GetName());
          Product && Product->Published.Get() == &Sequence) {
        PublishedTracks = MoveTemp(Product->TrackObservations);
        Observations = PublishedTracks.Get();
      }
    }
  }
  for (FName Name : Names) {
    auto Raw = ReadTrack(*Model, Name);
    Tracks->SetField(Name.ToString(), Observations ? Observations->Observe(Sequence, Name, MoveTemp(Raw))
                                                  : EncodeTrack(Raw, Sequence));
  }
  UeAgentAuthoringEncodedTypes::FScope::RecordNameKeyedObject(Tracks);
  Document->SetObjectField(TEXT("bone_tracks"), Tracks);
  const auto FloatCurves = MakeShared<FJsonObject>();
  for (const FFloatCurve& Curve : Model->GetFloatCurves())
    FloatCurves->SetObjectField(Curve.GetName().ToString(), ReadCurve(Curve.FloatCurve));
  UeAgentAuthoringEncodedTypes::FScope::RecordNameKeyedObject(FloatCurves);
  Document->SetObjectField(TEXT("float_curves"), FloatCurves);
  const auto TransformCurves = MakeShared<FJsonObject>();
  for (const FTransformCurve& Curve : Model->GetTransformCurves()) {
    const auto Value = MakeShared<FJsonObject>();
    for (int32 Channel = 0; Channel < 3; ++Channel) {
      const auto Axes = MakeShared<FJsonObject>();
      for (int32 Axis = 0; Axis < 3; ++Axis)
        Axes->SetObjectField(VectorAxes[Axis], ReadCurve(Curve.GetVectorCurveByIndex(Channel)->FloatCurves[Axis], false));
      Value->SetObjectField(TransformChannels[Channel], Axes);
    }
    TransformCurves->SetObjectField(Curve.GetName().ToString(), Value);
  }
  UeAgentAuthoringEncodedTypes::FScope::RecordNameKeyedObject(TransformCurves);
  Document->SetObjectField(TEXT("transform_curves"), TransformCurves);
  Document->SetObjectField(TEXT("metadata"), UeAgentAuthoringObjectMetadata::Read(Sequence));
  if (!ReadAnimationEvents(Sequence, *Document, OutError)) return nullptr;
  return Document;
}

bool ApplySequenceStructure(UAnimSequence& Sequence,
                            const TSharedPtr<const FJsonObject>& Document,
                            int32& OutChanges, UE::UAI::Contract::FDiagnostic& OutError,
                            const FString& CanonicalAssetPath) {
  OutChanges = 0;
  IAnimationDataModel* Model = Sequence.GetDataModel();
  if (!Model) {
    OutError = NativeFailure(TEXT("animation_sequence_data_model_missing"), TEXT("The animation sequence has no data model to edit."));
    OutError.InternalContext = Sequence.GetPathName();
    OutError.ActualValue = MakeShared<FJsonValueNull>();
    OutError.ExpectedValue = MakeShared<FJsonValueString>(TEXT("IAnimationDataModel"));
    return false;
  }
  const FJsonValueString CurrentSkeleton(Sequence.GetSkeleton() ? Sequence.GetSkeleton()->GetPathName() : FString());
  if (Document->HasField(TEXT("skeleton")) &&
      !FJsonValue::CompareEqual(*Document->TryGetField(TEXT("skeleton")), CurrentSkeleton)) {
    OutError = UeAgentAuthoringDiagnostics::MakeValueFailure(TEXT("animation_sequence_skeleton_context_changed"),
        TEXT("/skeleton"), MakeShared<FJsonValueString>(CurrentSkeleton.AsString()), Document->TryGetField(TEXT("skeleton")),
        TEXT("animation_apply"), TEXT("The supplied skeleton reference differs from the sequence's bound skeleton."));
    return false;
  }
  FFrameRate FrameRate = Model->GetFrameRate();
  FCodecOptions Options;
  Options.bAllowPartialStructFields = true;
  if (Document->HasField(TEXT("frame_rate")) &&
      !UeAgentPropertyValueCodec::DecodeStructValue(TBaseStructure<FFrameRate>::Get(),
          Document->TryGetField(TEXT("frame_rate")), &FrameRate, &Sequence, Options, OutError)) {
    UeAgentAuthoringDiagnostics::PrefixDocumentFailure(OutError, TEXT("/frame_rate"));
    return false;
  }
  int32 Frames = Model->GetNumberOfFrames();
  if (!UeAgentAuthoringJsonFields::ReadInt32Field(*Document, TEXT("number_of_frames"), Frames, OutError)) return false;
  if (FrameRate.Numerator <= 0 || FrameRate.Denominator <= 0 || Frames < 1) {
    const bool bRateInvalid = FrameRate.Numerator <= 0 || FrameRate.Denominator <= 0;
    const FString Field = bRateInvalid ? TEXT("frame_rate") : TEXT("number_of_frames");
    FString Pointer = TEXT("/") + Field;
    TSharedPtr<FJsonValue> Actual = bRateInvalid ? FrameRateValue(FrameRate) : MakeShared<FJsonValueNumber>(Frames);
    FString Expected = bRateInvalid ? TEXT("positive numerator and denominator") : TEXT("integer >= 1");
    if (bRateInvalid) {
      const auto InputRate = Document->TryGetField(TEXT("frame_rate"));
      for (const TCHAR* Member : {TEXT("Numerator"), TEXT("Denominator")}) {
        const int32 Value = FCString::Strcmp(Member, TEXT("Numerator")) == 0 ? FrameRate.Numerator : FrameRate.Denominator;
        if (Value > 0) continue;
        for (const FString& Relative : {TEXT("/fields/") + FString(Member), TEXT("/") + FString(Member)}) {
          TSharedPtr<FJsonValue> InputValue;
          if (InputRate && UE::Json::FJsonPointer(Relative).TryGet(InputRate, InputValue)) {
            Pointer += Relative;
            Actual = MakeShared<FJsonValueNumber>(Value);
            Expected = TEXT("integer > 0");
            break;
          }
        }
        if (Pointer != TEXT("/frame_rate")) break;
      }
    }
    OutError = UeAgentAuthoringDiagnostics::MakeValueFailure(TEXT("animation_sequence_time_domain_invalid"),
        Pointer, MakeShared<FJsonValueString>(Expected), Actual, TEXT("animation_apply"),
        bRateInvalid ? TEXT("The animation frame rate requires a positive numerator and denominator.")
            : TEXT("The animation sequence requires at least one frame."));
    if (!Document->HasField(Field)) OutError.SourceKind = TEXT("native_result");
    return false;
  }

  const TSharedPtr<FJsonObject>* RequestedTracks = nullptr;
  TMap<FName, FRawAnimSequenceTrack> Desired;
  TSet<FName> Changed;
  struct FTrackSource {
    FString Path;
    FIntVector KeyCounts;
    TSharedPtr<FJsonValue> Value;
    TSharedPtr<FJsonValue> Definition;
  };
  TMap<FName, FTrackSource> TrackSources;
  const bool bRecordTrackIntent = UeAgentNativeNormalizationIntent::IsValueRecording();
  if (Document->HasField(TEXT("bone_tracks"))) {
    if (!Document->TryGetObjectField(TEXT("bone_tracks"), RequestedTracks) || !RequestedTracks) {
      OutError = UeAgentAuthoringDiagnostics::MakeValueFailure(TEXT("animation_sequence_bone_tracks_expected_object"),
          TEXT("/bone_tracks"), MakeShared<FJsonValueString>(TEXT("object keyed by bone name")), Document->TryGetField(TEXT("bone_tracks")),
          TEXT("animation_apply"), TEXT("bone_tracks must be an object keyed by bone name."));
      return false;
    }
    for (const auto& Pair : (*RequestedTracks)->Values) {
      const FString& PairName = UaiJson::Name(Pair.Key);
      const FName Name(*Pair.Key);
      if (Name.IsNone() || Desired.Contains(Name)) {
        OutError = UeAgentAuthoringDiagnostics::MakeValueFailure(TEXT("animation_sequence_bone_name_invalid"),
            TEXT("/bone_tracks/") + UE::Json::FJsonPointer::EscapePart(PairName),
            MakeShared<FJsonValueString>(Name.IsNone() ? TEXT("non-empty bone name other than None") : TEXT("unique bone name ignoring case")),
            MakeShared<FJsonValueString>(PairName), TEXT("animation_apply"),
            Name.IsNone() ? TEXT("The bone track name must not resolve to None.")
                : TEXT("The bone track name duplicates another name under Unreal's case-insensitive name comparison."));
        return false;
      }
      const bool bExisting = Model->IsValidBoneTrackName(Name);
      const FRawAnimSequenceTrack Existing = bExisting ? ReadTrack(*Model, Name) : FRawAnimSequenceTrack();
      FRawAnimSequenceTrack Track = Existing;
      if (!DecodeTrack(Pair.Value, Track, Sequence, OutError, CanonicalAssetPath)) {
        UeAgentAuthoringDiagnostics::PrefixDocumentFailure(OutError, TEXT("/bone_tracks/")
            + PairName.Replace(TEXT("~"), TEXT("~0")).Replace(TEXT("/"), TEXT("~1"))); return false;
      }
      // Preserve the codec comparison for any difference, including quaternion
      // representation changes. Unchanged native arrays need no JSON copies.
      const bool bIdentical = bExisting && Track.PosKeys == Existing.PosKeys
          && Track.RotKeys == Existing.RotKeys && Track.ScaleKeys == Existing.ScaleKeys;
      TSharedPtr<FJsonValue> Encoded;
      FTrackSource Source;
      Source.Path = TEXT("/bone_tracks/") + UE::Json::FJsonPointer::EscapePart(PairName);
      Source.KeyCounts = FIntVector(Track.PosKeys.Num(), Track.RotKeys.Num(), Track.ScaleKeys.Num());
      if (!bIdentical && bRecordTrackIntent) {
        // Freeze the decoded input before constant-key expansion. The sample
        // check below independently verifies the expanded native arguments.
        UeAgentAuthoringEncodedTypes::FScope Types;
        Encoded = EncodeTrack(Track, Sequence);
        Source.Value = Encoded;
        if (const auto Definition = Types.BuildDefinition(Encoded))
          Source.Definition = MakeShared<FJsonValueObject>(Definition);
      } else if (!bIdentical && bExisting) {
        Encoded = EncodeTrack(Track, Sequence);
      }
      TrackSources.Add(Name, MoveTemp(Source));
      if (!bIdentical && (!bExisting || !FJsonValue::CompareEqual(*EncodeTrack(Existing, Sequence), *Encoded))) {
        const int32 Declared = FMath::Max3(Track.PosKeys.Num(), Track.RotKeys.Num(), Track.ScaleKeys.Num());
        // Editing the last varying channel into a single constant must
        // not shorten an existing track whose two vectors were collapsed.
        const int32 Count = Declared == 1 && bExisting && Existing.RotKeys.Num() > 1 &&
            Frames == Model->GetNumberOfFrames() ? Existing.RotKeys.Num() : Declared;
        if (Count == 0 || !ExpandConstant(Track.PosKeys, Count) ||
            !ExpandConstant(Track.RotKeys, Count) || !ExpandConstant(Track.ScaleKeys, Count) || Track.ContainsNaN()) {
          const auto& Counts = TrackSources.FindChecked(Name).KeyCounts;
          const auto Actual = MakeShared<FJsonObject>();
          Actual->SetNumberField(TEXT("position_keys"), Counts.X);
          Actual->SetNumberField(TEXT("rotation_keys"), Counts.Y);
          Actual->SetNumberField(TEXT("scale_keys"), Counts.Z);
          Actual->SetBoolField(TEXT("finite"), !Track.ContainsNaN());
          const auto Expected = MakeShared<FJsonObject>();
          Expected->SetStringField(TEXT("keys_per_channel"), Count > 0
              ? FString::Printf(TEXT("1 or %d"), Count) : TEXT("at least 1"));
          Expected->SetBoolField(TEXT("finite"), true);
          OutError = UeAgentAuthoringDiagnostics::MakeValueFailure(TEXT("animation_sequence_bone_keys_invalid"),
              TEXT("/bone_tracks/") + UE::Json::FJsonPointer::EscapePart(PairName),
              MakeShared<FJsonValueObject>(Expected), MakeShared<FJsonValueObject>(Actual), TEXT("animation_apply"),
              TEXT("Decoded bone channels require finite values and either one key or the common sample count."));
          OutError.SourceKind = TEXT("related_input");
          OutError.SubjectId = PairName;
          return false;
        }
        Changed.Add(Name);
      }
      Desired.Add(Name, MoveTemp(Track));
    }
  }

  const TSharedPtr<FJsonObject>* RequestedCurves = nullptr;
  TMap<FName, FRichCurve> DesiredCurves;
  TSet<FName> ChangedCurves;
  if (Document->HasField(TEXT("float_curves"))) {
    if (!Document->TryGetObjectField(TEXT("float_curves"), RequestedCurves) || !RequestedCurves) {
      OutError = UeAgentAuthoringDiagnostics::MakeValueFailure(TEXT("animation_float_curves_expected_object"), TEXT("/float_curves"),
          MakeShared<FJsonValueString>(TEXT("named curve map")), Document->TryGetField(TEXT("float_curves")), TEXT("curve_decode"), TEXT("float_curves must map each curve name to its curve object."));
      return false;
    }
    for (const auto& Pair : (*RequestedCurves)->Values) {
      const FString& PairName = UaiJson::Name(Pair.Key);
      const FName Name(*Pair.Key);
      if (Name.IsNone() || DesiredCurves.Contains(Name)) {
        OutError = UeAgentAuthoringDiagnostics::MakeValueFailure(TEXT("animation_curve_name_invalid"), TEXT("/float_curves/") + UE::Json::FJsonPointer::EscapePart(PairName),
            MakeShared<FJsonValueString>(TEXT("unique non-None curve name")), MakeShared<FJsonValueString>(PairName), TEXT("curve_decode"), TEXT("Curve names must be non-None and unique under native name comparison."));
        return false;
      }
      const FAnimationCurveIdentifier Id(Name, ERawCurveTrackTypes::RCT_Float);
      const FRichCurve* Existing = Model->FindRichCurve(Id);
      FRichCurve Curve = Existing ? *Existing : FRichCurve();
      if (!DecodeCurve(Pair.Value, Curve, TEXT("/float_curves/") + UE::Json::FJsonPointer::EscapePart(PairName), true, OutError)) return false;
      if (!Existing || !(Curve == *Existing)) ChangedCurves.Add(Name);
      DesiredCurves.Add(Name, MoveTemp(Curve));
    }
  }

  const TSharedPtr<FJsonObject>* RequestedTransforms = nullptr;
  TSet<FName> DesiredTransforms;
  TMap<FAnimationCurveIdentifier, FRichCurve> ChangedTransformChannels;
  if (Document->HasField(TEXT("transform_curves"))) {
    if (!Document->TryGetObjectField(TEXT("transform_curves"), RequestedTransforms) || !RequestedTransforms) {
      OutError = UeAgentAuthoringDiagnostics::MakeValueFailure(TEXT("animation_transform_curves_expected_object"), TEXT("/transform_curves"),
          MakeShared<FJsonValueString>(TEXT("named transform-curve map")), Document->TryGetField(TEXT("transform_curves")), TEXT("curve_decode"), TEXT("transform_curves must map each curve name to its component curves."));
      return false;
    }
    for (const auto& Pair : (*RequestedTransforms)->Values) {
      const FString& PairName = UaiJson::Name(Pair.Key);
      const FName Name(*Pair.Key);
      const TSharedPtr<FJsonObject>* Channels = nullptr;
      if (Name.IsNone() || DesiredTransforms.Contains(Name) ||
          !Pair.Value || !Pair.Value->TryGetObject(Channels) || !Channels) {
        OutError = UeAgentAuthoringDiagnostics::MakeValueFailure(TEXT("animation_transform_curve_invalid"), TEXT("/transform_curves/") + UE::Json::FJsonPointer::EscapePart(PairName),
            MakeShared<FJsonValueString>(TEXT("component object with a unique non-None curve name")), Pair.Value, TEXT("curve_decode"),
            FString::Printf(TEXT("Transform curve '%s' must have a unique non-None name and an object value."), *Pair.Key));
        return false;
      }
      DesiredTransforms.Add(Name);
      for (const auto& ChannelPair : (*Channels)->Values) {
        const FString& ChannelPairName = UaiJson::Name(ChannelPair.Key);
        int32 Channel = INDEX_NONE;
        for (int32 Index = 0; Index < 3; ++Index)
          if (ChannelPairName == TransformChannels[Index]) Channel = Index;
        const TSharedPtr<FJsonObject>* Axes = nullptr;
        if (Channel == INDEX_NONE || !ChannelPair.Value || !ChannelPair.Value->TryGetObject(Axes) || !Axes) {
          OutError = UeAgentAuthoringDiagnostics::MakeValueFailure(TEXT("animation_transform_curve_channel_invalid"), TEXT("/transform_curves/")
              + UE::Json::FJsonPointer::EscapePart(PairName) + TEXT("/") + UE::Json::FJsonPointer::EscapePart(ChannelPairName),
              MakeShared<FJsonValueString>(TEXT("position, rotation or scale with an axis object")), ChannelPair.Value, TEXT("curve_decode"),
              FString::Printf(TEXT("Transform component '%s' must be position, rotation or scale, containing named axis curves."), *ChannelPair.Key));
          return false;
        }
        for (const auto& AxisPair : (*Axes)->Values) {
          const FString& AxisPairName = UaiJson::Name(AxisPair.Key);
          int32 Axis = INDEX_NONE;
          for (int32 Index = 0; Index < 3; ++Index)
            if (AxisPairName == VectorAxes[Index]) Axis = Index;
          if (Axis == INDEX_NONE) {
            OutError = UeAgentAuthoringDiagnostics::MakeValueFailure(TEXT("animation_transform_curve_axis_invalid"), TEXT("/transform_curves/")
                + UE::Json::FJsonPointer::EscapePart(PairName) + TEXT("/") + UE::Json::FJsonPointer::EscapePart(ChannelPairName) + TEXT("/") + UE::Json::FJsonPointer::EscapePart(AxisPairName),
                MakeShared<FJsonValueString>(TEXT("x, y or z")), MakeShared<FJsonValueString>(AxisPairName), TEXT("curve_decode"), TEXT("Transform-curve axis must be x, y or z."));
            return false;
          }
          const FAnimationCurveIdentifier Id = TransformChannel(Name, Channel, Axis);
          const FRichCurve* Existing = Model->FindRichCurve(Id);
          FRichCurve Curve = Existing ? *Existing : FRichCurve();
          if (!DecodeCurve(AxisPair.Value, Curve, TEXT("/transform_curves/") + UE::Json::FJsonPointer::EscapePart(PairName)
              + TEXT("/") + UE::Json::FJsonPointer::EscapePart(ChannelPairName) + TEXT("/") + UE::Json::FJsonPointer::EscapePart(AxisPairName), false, OutError)) return false;
          if (!Existing || !(Curve == *Existing)) ChangedTransformChannels.Add(Id, MoveTemp(Curve));
        }
      }
    }
  }

  // Only model writes that can notify resampling or recompression need this check.
  const bool bChangesTracks = RequestedTracks && (!Changed.IsEmpty() || Desired.Num() != Model->GetNumBoneTracks());
  const bool bChangesFloatCurves = RequestedCurves && (!ChangedCurves.IsEmpty() || DesiredCurves.Num() != Model->GetNumberOfFloatCurves());
  const bool bChangesTransformCurves = RequestedTransforms && (!ChangedTransformChannels.IsEmpty() ||
      DesiredTransforms.Num() != Model->GetNumberOfTransformCurves() ||
      Model->GetTransformCurves().ContainsByPredicate([&](const FTransformCurve& Curve) { return !DesiredTransforms.Contains(Curve.GetName()); }));
  const TArray<TSharedPtr<FJsonValue>>* CurveChanges = nullptr;
  const bool bWritesCurveChanges = Document->TryGetArrayField(TEXT("curve_changes"), CurveChanges) && !CurveChanges->IsEmpty();
  if ((FrameRate != Model->GetFrameRate() || Frames != Model->GetNumberOfFrames() ||
       bChangesTracks || bChangesFloatCurves || bChangesTransformCurves || bWritesCurveChanges) &&
      !ValidateSamplingEndpoint(Sequence,FrameRate,Frames,Document->HasField(TEXT("number_of_frames")),
                                !Document->HasField(TEXT("number_of_frames")) && Document->HasField(TEXT("frame_rate")),OutError)) return false;

  // Declared before the bracket so all exits settle after BracketClosed, including
  // a controller rejection following an earlier successful change.
  ON_SCOPE_EXIT { Sequence.WaitOnExistingCompression(); };
  IAnimationDataController& Controller = Sequence.GetController();
  IAnimationDataController::FScopedBracket Bracket(Controller,
      FText::FromString(TEXT("Edit animation sequence HJSON")), false);
  if (FrameRate != Model->GetFrameRate()) {
    Controller.SetFrameRate(FrameRate, false);
    if (Model->GetFrameRate() != FrameRate) {
      OutError = UE::UAI::Contract::FDiagnostic::Failure(TEXT("animation_sequence_frame_rate_not_retained"), TEXT("The native model did not retain the requested frame rate."), TEXT("animation_apply"), FString::Printf(TEXT("expected=%d/%d:actual=%d/%d"),
          FrameRate.Numerator, FrameRate.Denominator,
          Model->GetFrameRate().Numerator, Model->GetFrameRate().Denominator));
      OutError.ActualValue = FrameRateValue(Model->GetFrameRate());
      OutError.ExpectedValue = FrameRateValue(FrameRate);
      OutError.SourceKind = Document->HasField(TEXT("frame_rate")) ? TEXT("related_input") : TEXT("native_result");
      UeAgentAuthoringDiagnostics::PrefixDocumentFailure(OutError, TEXT("/frame_rate"));
      return false;
    }
    ++OutChanges;
  }
  if (Frames != Model->GetNumberOfFrames()) {
    Controller.SetNumberOfFrames(FFrameNumber(Frames), false);
    if (Model->GetNumberOfFrames() != Frames) {
      OutError = UE::UAI::Contract::FDiagnostic::Failure(TEXT("animation_sequence_frame_count_not_retained"), TEXT("The native model did not retain the requested frame count."), TEXT("animation_apply"), FString::Printf(TEXT("expected=%d:actual=%d"),
          Frames, Model->GetNumberOfFrames()));
      OutError.ActualValue = MakeShared<FJsonValueNumber>(Model->GetNumberOfFrames());
      OutError.ExpectedValue = MakeShared<FJsonValueNumber>(Frames);
      OutError.SourceKind = Document->HasField(TEXT("number_of_frames")) ? TEXT("related_input") : TEXT("native_result");
      UeAgentAuthoringDiagnostics::PrefixDocumentFailure(OutError, TEXT("/number_of_frames"));
      return false;
    }
    ++OutChanges;
  }
  if (RequestedTracks) {
    TArray<FName> ExistingNames;
    Model->GetBoneTrackNames(ExistingNames);
    for (FName Name : ExistingNames) {
      if (!Desired.Contains(Name)) {
        if (!Controller.RemoveBoneTrack(Name, false)) {
          OutError = ControllerFailure(TEXT("animation_sequence_remove_bone_track_failed"),
              TEXT("The native animation controller did not remove the bone track."), Name, TEXT("remove_bone_track"));
          return false;
        }
        ++OutChanges;
      }
    }
    for (FName Name : Changed) {
      const FRawAnimSequenceTrack& Track = Desired.FindChecked(Name);
      const auto& InputSource = TrackSources.FindChecked(Name);
      if (!WriteBoneTrack(Sequence, Name, Track.PosKeys, Track.RotKeys, Track.ScaleKeys, 0, true,
            OutError, InputSource.Path, InputSource.KeyCounts)) return false;
      if (const auto* Source = TrackSources.Find(Name); bRecordTrackIntent && Source) {
        // Only the isolated proposal records this proof. It captures the actual
        // controller's constant-channel reduction and Euler/quaternion storage;
        // final readback must match that frozen result, not a widened tolerance.
        const auto Type = UeAgentAuthoringTypeDescriptors::DescribeStruct(FRawAnimSequenceTrack::StaticStruct());
        if (!UeAgentNativeNormalizationIntent::RecordValue(Source->Path, Source->Value,
              EncodeTrack(ReadTrack(*Model, Name), Sequence), OutError, &Type, Source->Definition)) {
          OutError.SemanticPointer = Source->Path;
          OutError.Source.JsonPath = Source->Path;
          UeAgentAuthoringDiagnostics::ReportConsistencyWarning(FString(), OutError, TEXT("native_normalization_observation"));
          OutError.Reset();
        }
      }
      ++OutChanges;
    }
  }
  if (RequestedCurves) {
    TArray<FName> Removed;
    for (const FFloatCurve& Curve : Model->GetFloatCurves())
      if (!DesiredCurves.Contains(Curve.GetName())) Removed.Add(Curve.GetName());
    for (FName Name : Removed) {
      if (!Controller.RemoveCurve(FAnimationCurveIdentifier(Name, ERawCurveTrackTypes::RCT_Float), false)) {
        OutError = ControllerFailure(TEXT("animation_curve_remove_failed"),
            TEXT("The native animation controller did not remove the float curve."), Name, TEXT("remove_float_curve"));
        return false;
      }
      ++OutChanges;
    }
    for (FName Name : ChangedCurves) {
      const FAnimationCurveIdentifier Id(Name, ERawCurveTrackTypes::RCT_Float);
      if (!Model->FindRichCurve(Id) && !Controller.AddCurve(Id, AACF_Editable, false)) {
        OutError = ControllerFailure(TEXT("animation_curve_add_failed"),
            TEXT("The native animation controller did not add the float curve."), Name, TEXT("add_float_curve"));
        return false;
      }
      if (!WriteCurve(Controller, Id, DesiredCurves.FindChecked(Name),
          TEXT("/float_curves/") + UE::Json::FJsonPointer::EscapePart(Name.ToString()), OutError)) return false;
      ++OutChanges;
    }
  }
  if (RequestedTransforms) {
    TArray<FName> Removed;
    for (const FTransformCurve& Curve : Model->GetTransformCurves())
      if (!DesiredTransforms.Contains(Curve.GetName())) Removed.Add(Curve.GetName());
    for (FName Name : Removed) {
      if (!Controller.RemoveCurve(FAnimationCurveIdentifier(Name, ERawCurveTrackTypes::RCT_Transform), false)) {
        OutError = ControllerFailure(TEXT("animation_transform_curve_remove_failed"),
            TEXT("The native animation controller did not remove the transform curve."), Name, TEXT("remove_transform_curve"));
        return false;
      }
      ++OutChanges;
    }
    for (FName Name : DesiredTransforms) {
      const FAnimationCurveIdentifier Id(Name, ERawCurveTrackTypes::RCT_Transform);
      if (!Model->FindTransformCurve(Id)) {
        if (!Controller.AddCurve(Id, AACF_DriveTrack | AACF_Editable, false)) {
          OutError = ControllerFailure(TEXT("animation_transform_curve_add_failed"),
              TEXT("The native animation controller did not add the transform curve."), Name, TEXT("add_transform_curve"));
          return false;
        }
        ++OutChanges;
      }
    }
    for (const auto& Pair : ChangedTransformChannels) {
      const FString Path = TEXT("/transform_curves/") + UE::Json::FJsonPointer::EscapePart(Pair.Key.CurveName.ToString())
          + TEXT("/") + TransformChannels[int32(Pair.Key.Channel)] + TEXT("/") + VectorAxes[int32(Pair.Key.Axis)];
      if (!WriteCurve(Controller, Pair.Key, Pair.Value, Path, OutError)) return false;
      ++OutChanges;
    }
  }
  if (!ApplyAnimationEvents(Sequence, *Document, OutChanges, OutError, false, nullptr, CanonicalAssetPath)) return false;
  if (Document->HasField(TEXT("metadata"))) {
    const TSharedPtr<FJsonObject>* Metadata = nullptr;
    if (!Document->TryGetObjectField(TEXT("metadata"), Metadata) || !Metadata) {
      OutError = UeAgentAuthoringDiagnostics::MakeValueFailure(TEXT("animation_metadata_expected_object"),
          TEXT("/metadata"), MakeShared<FJsonValueString>(TEXT("object")), Document->TryGetField(TEXT("metadata")),
          TEXT("animation_apply"), TEXT("Animation metadata must be an object.")); return false;
    }
    if (!UeAgentAuthoringObjectMetadata::ApplyDesired(Sequence, **Metadata, OutError)) {
      UeAgentAuthoringDiagnostics::PrefixDocumentFailure(OutError, TEXT("/metadata"));
      return false;
    }
  }
  return true;
}
}
