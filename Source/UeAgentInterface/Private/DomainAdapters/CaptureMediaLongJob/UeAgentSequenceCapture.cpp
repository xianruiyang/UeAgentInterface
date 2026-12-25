#include "DomainAdapters/CaptureMediaLongJob/UeAgentSequenceCapture.h"
#include "UeAgentJsonFields.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentActiveControlOverlay.h"

#include "Core/Contract/UeAgentDiagnostic.h"
#include "Core/EditorCapture/UeAgentAsyncCapture.h"
#include "Utilities/UeAgentEditorCPUThrottleScope.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureMediaDiagnostics.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentSequenceCaptureOps.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentViewportFrameCapture.h"

#include "Camera/CameraComponent.h"
#include "Camera/CameraTypes.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureSequenceFrameOptions.h"
#include "Components/SceneCaptureComponent2D.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Dom/JsonObject.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureImageProcessing.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentCaptureImageArtifactService.h"
#include "DomainAdapters/CaptureMediaLongJob/UeAgentViewportCapture.h"
#include "Editor.h"
#include "Engine/SceneCapture2D.h"
#include "Engine/StaticMesh.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "Engine/Level.h"
#include "UObject/UObjectIterator.h"
#include "GameFramework/Actor.h"
#include "HAL/FileManager.h"
#include "LevelEditorViewport.h"
#include "LevelSequence.h"
#include "DomainAdapters/Sequence/UeAgentSequenceAnimation.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationSource.h"
#include "UObject/StrongObjectPtr.h"
#include "LevelSequenceActor.h"
#include "LevelSequencePlayer.h"
#include "MovieScene.h"
#include "MovieSceneObjectBindingID.h"
#include "Misc/ScopeExit.h"
#include "RenderingThread.h"
#include "RHITypes.h"
#include "UObject/Package.h"

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
	namespace
	{
		bool TryGetString(const TSharedPtr<FJsonObject>& Object, const FString& Key, FString& OutValue)
		{
			return Object.IsValid() && Object->TryGetStringField(Key, OutValue);
		}

		bool TryGetNumber(const TSharedPtr<FJsonObject>& Object, const FString& Key, double& OutValue)
		{
			return Object.IsValid() && Object->TryGetNumberField(Key, OutValue);
		}

		bool TryGetBool(const TSharedPtr<FJsonObject>& Object, const FString& Key, bool& OutValue)
		{
			return Object.IsValid() && Object->TryGetBoolField(Key, OutValue);
		}
	}

namespace
{
using namespace CaptureDiagnostics;
using UE::UAI::Contract::FDiagnostic;

// Preview geometry has no actor, collision, attachment link or saved channels in the user's scene.
struct FPreviewPart
{
	FName Socket;
	FTransform Local;
	TStrongObjectPtr<UStaticMeshComponent> Component;
};

bool ReadPreviewParts(const FJsonObject& Saved, TArray<FPreviewPart>& Parts, FDiagnostic& Error)
{
	if (!Saved.HasField(TEXT("attachments"))) return true;
	auto Fail = [&Error](int32 Index, const TCHAR* Message)
	{
		Error = FDiagnostic::Failure(TEXT("invalid_preview_attachment"), Message, TEXT("sequence_capture"));
		Error.PropertyPath = TEXT("/saved_animation/attachments");
		if (Index >= 0) Error.PropertyPath += FString::Printf(TEXT("/%d"), Index);
		return false;
	};
	const TArray<TSharedPtr<FJsonValue>>* Rows = nullptr;
	if (!Saved.TryGetArrayField(TEXT("attachments"), Rows)) return Fail(-1, TEXT("Expected an array of local attachments."));
	for (const auto& Row : *Rows)
	{
		const TSharedPtr<FJsonObject>* Spec = nullptr;
		FString Name, Path;
		if (!Row || !Row->TryGetObject(Spec) || !(*Spec)->TryGetStringField(TEXT("bone"), Name) ||
		    Name.IsEmpty() || !(*Spec)->TryGetStringField(TEXT("mesh"), Path) || Path.IsEmpty())
			return Fail(Parts.Num(), TEXT("Supply a bone or socket name and a static mesh object path."));
		auto Read = [Spec](const TCHAR* Field, double* Dest, int32 Count)
		{
			if (!(*Spec)->HasField(Field)) return true;
			const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
			if (!(*Spec)->TryGetArrayField(Field, Values) || Values->Num() != Count) return false;
			for (int32 I = 0; I < Count; ++I)
				if (!(*Values)[I]->TryGetNumber(Dest[I]) || !FMath::IsFinite(Dest[I])) return false;
			return true;
		};
		double P[3] = {}, Q[4] = {0, 0, 0, 1}, S[3] = {1, 1, 1};
		if (!Read(TEXT("translation_cm"), P, 3) || !Read(TEXT("rotation_xyzw"), Q, 4) || !Read(TEXT("scale"), S, 3))
			return Fail(Parts.Num(), TEXT("Use finite translation_cm[3], rotation_xyzw[4] and scale[3]."));
		const FQuat Rotation(Q[0], Q[1], Q[2], Q[3]);
		if (FMath::Abs(Rotation.Size() - 1.) > 1.e-4)
			return Fail(Parts.Num(), TEXT("Supply a unit rotation_xyzw."));
		UStaticMesh* Asset = LoadObject<UStaticMesh>(nullptr, *Path);
		if (!Asset) return Fail(Parts.Num(), TEXT("Could not load the static mesh. Use its full object path."));
		auto& Part = Parts.AddDefaulted_GetRef();
		Part.Socket = FName(*Name);
		Part.Local = FTransform(Rotation.GetNormalized(), FVector(P[0], P[1], P[2]), FVector(S[0], S[1], S[2]));
		Part.Component.Reset(NewObject<UStaticMeshComponent>(GetTransientPackage(), NAME_None, RF_Transient));
		Part.Component->SetMobility(EComponentMobility::Movable);
		Part.Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Part.Component->SetGenerateOverlapEvents(false);
		Part.Component->SetCanEverAffectNavigation(false);
		Part.Component->SetCastShadow(false);
		Part.Component->SetVisibleInSceneCaptureOnly(true);
		Part.Component->SetStaticMesh(Asset);
	}
	return true;
}

// One player and render surface per operation. The owning session advances
// this object on real Editor ticks so animation and render caches see a new frame.
class FSequenceFrameCapture final : public IViewportFrameCapture
{
public:
	explicit FSequenceFrameCapture(const FUeAgentRequestContext& InContext) : Ctx(InContext) {}
	~FSequenceFrameCapture() override { Cancel(); }
	bool Prepare(FDiagnostic& OutError);
	bool CanExecuteImmediately() const override { return !PendingPreview && FrameRequests.Num() == 1; }
	TSharedPtr<EditorRuntime::FScopedCPUThrottleExemption> TakePublicationTicks() override { return MoveTemp(CaptureTicks); }
	bool Tick(TSharedPtr<FJsonObject>& OutData, bool& bOutComplete, FDiagnostic& OutError) override;
	void Cancel() override;
	void CancelAndNotify(TFunction<void()> Done) override;
private:
	bool CaptureFrame(const FLevelSequenceFrameRequest& Request, int32 SequenceIndex, FDiagnostic& OutError);
	bool CompleteFrame(const TSharedPtr<FJsonObject>& OutFrameObject, TArray<FColor>&& Pixels,
		FIntPoint ShotSize, const FActiveControlOverlay& Overlay, FDiagnostic& OutError);
	bool Finish(TSharedPtr<FJsonObject>& OutData, FDiagnostic& OutError);

	FUeAgentRequestContext Ctx;
	FString AssetPath;
	TWeakObjectPtr<ULevelSequence> Sequence;
	TStrongObjectPtr<ULevelSequence> DraftSequence;
	BoneAuthoring::Preview::FCapture BonePreview;
	TSharedPtr<DomainAdapters::Sequence::Animation::IPendingBonePreview> PendingPreview;
	TSharedPtr<EditorRuntime::FScopedCPUThrottleExemption> CaptureTicks;
	bool PrepareRender(FDiagnostic& OutError);
	TWeakObjectPtr<UMovieScene> MovieScene;
	TWeakObjectPtr<UWorld> World;
	TWeakObjectPtr<ULevelSequencePlayer> Player;
	TWeakObjectPtr<ALevelSequenceActor> SequenceActor;
	TWeakObjectPtr<ASceneCapture2D> CaptureActor;
	TStrongObjectPtr<UTextureRenderTarget2D> RenderTarget;
	FString Format = TEXT("png");
	int32 Quality = 95;
	int32 MaxSize = 0;
	int32 CaptureWidth = 0;
	int32 CaptureHeight = 0;
	bool bFallbackToViewportCamera = true;
	TOptional<FMinimalViewInfo> CaptureCamera;
	bool bSequencePostProcess = false;
	FVector CameraVelocity = FVector::ZeroVector;
	FString SavedAlias, SavedAnimation;
	FGuid SavedBinding;
	TArray<FPreviewPart> Parts;
	bool bDebugControls = false;
	TArray<BoneAuthoring::Preview::FActiveControls> DebugControls;
	bool bWorldPackageWasDirty = false;
	bool bCreateFrameSheet = false;
	bool bWriteIndividualFrames = false;
	TOptional<uint64> LastEngineFrame;
	TArray<FLevelSequenceFrameRequest> FrameRequests;
	UeAgentCaptureSequenceFrameOptions::FUnifiedSequenceFrameOptionsReport UnifiedOptionsReport;
	TArray<TSharedPtr<FJsonValue>> CapturedFrames;
	struct FPendingFrame
	{
		TSharedPtr<FJsonObject> Metadata;
		FActiveControlOverlay Overlay;
		TSharedPtr<EditorCapture::FAsyncCaptureFrame, ESPMode::ThreadSafe> Readback;
		double SubmitTime = 0.;
	};
	static constexpr int32 MaxInFlight = 3;
	TArray<FPendingFrame, TInlineAllocator<MaxInFlight>> PendingFrames;
	double LoadSeconds = 0, PrepareSeconds = 0;
	double ReadbackAge = 0, CopySeconds = 0;
	double JumpSeconds = 0, ObserveSeconds = 0, CameraSeconds = 0, DispatchSeconds = 0, EncodeSeconds = 0;
	FFrameSheetBuilder FrameSheet;
	FIntPoint FrameSheetTileSize = FIntPoint::ZeroValue;
	FString RequestedTarget = TEXT("viewport");
	FString FirstCameraSource;
	int32 SequenceCameraFrameCount = 0;
	int32 ViewportFallbackFrameCount = 0;
	TArray<FString> UnpublishedFiles;
};

// Restore only changes made during the current synchronous step. An edit
// between capture ticks remains dirty.
struct FScopedWorldDirtyState
{
	UPackage* Package;
	bool bWasDirty;
	explicit FScopedWorldDirtyState(UWorld* InWorld)
		: Package(InWorld ? InWorld->GetOutermost() : nullptr), bWasDirty(Package && Package->IsDirty()) {}
	~FScopedWorldDirtyState() { if (Package && !bWasDirty && Package->IsDirty()) Package->SetDirtyFlag(false); }
};

bool FSequenceFrameCapture::Prepare(FDiagnostic& OutError)
{
	if (!TryGetString(Ctx.Params, TEXT("asset_path"), AssetPath) || AssetPath.IsEmpty())
	{
		const auto* Value = Ctx.Params.IsValid() ? UaiJson::Find(Ctx.Params->Values, TEXT("asset_path")) : nullptr;
		OutError = Input(TEXT("missing_asset_path"), TEXT("Sequence capture requires a non-empty asset_path."),
			TEXT("sequence_capture"), TEXT("/asset_path"), Value ? *Value : nullptr, MakeShared<FJsonValueString>(TEXT("non-empty level sequence asset path")));
		return false;
	}

	const double LoadStart = FPlatformTime::Seconds();
	Sequence = LoadLevelSequence(AssetPath);
	LoadSeconds = FPlatformTime::Seconds() - LoadStart;
	if (!Sequence.IsValid())
	{
		OutError = Input(TEXT("level_sequence_not_found"), TEXT("The requested level sequence asset could not be loaded."),
			TEXT("sequence_capture"), TEXT("/asset_path"), MakeShared<FJsonValueString>(AssetPath), MakeShared<FJsonValueString>(TEXT("loadable LevelSequence asset")));
		OutError.TargetPath = AssetPath;
		return false;
	}
	MovieScene = Sequence->GetMovieScene();

	if (!MovieScene.IsValid())
	{
		OutError = Native(TEXT("movie_scene_not_found"), TEXT("The level sequence has no movie scene."),
			TEXT("sequence_capture"), TEXT("movie_scene_available"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true));
		OutError.TargetPath = AssetPath;
		return false;
	}

	UeAgentCaptureSequenceFrameOptions::ApplyUnifiedSequenceFrameOptionsToParams(
		Ctx.Params, UeAgentCaptureSequenceFrameOptions::ESequenceFrameCommandKind::LevelSequence, UnifiedOptionsReport);
	ON_SCOPE_EXIT { UnifiedOptionsReport.LocateDiagnosticSource(OutError); };

	auto* AuthoredSequence = Sequence.Get();
	UMovieSceneSkeletalAnimationSection* SavedSection = nullptr;
	const auto Debug = Ctx.Params->TryGetField(TEXT("debug_active_controls"));
	bDebugControls = Debug && (Debug->Type == EJson::Array || Debug->AsBool());

	// Resolve the requested times on the actual saved-animation preview.
	if (Ctx.Params->HasField(TEXT("saved_animation")))
	{
		const TSharedPtr<FJsonObject>* Saved = nullptr;
		if (Ctx.Params->HasField(TEXT("draft")) || !Ctx.Params->TryGetObjectField(TEXT("saved_animation"), Saved) ||
		    !(*Saved)->TryGetStringField(TEXT("binding"), SavedAlias) || SavedAlias.IsEmpty() ||
		    !(*Saved)->TryGetStringField(TEXT("asset_path"), SavedAnimation) || SavedAnimation.IsEmpty())
		{
			OutError = FDiagnostic::Failure(TEXT("invalid_saved_animation"),
			    TEXT("Set saved_animation.binding and asset_path without draft."), TEXT("sequence_capture"));
			OutError.PropertyPath = TEXT("/saved_animation");
			return false;
		}
		AssetEdit::FIssue Issue;
		DraftSequence.Reset(BoneAuthoring::Preview::PreviewSaved(*Sequence.Get(), SavedAlias, SavedAnimation, Issue,
		                                                          &SavedBinding, &SavedSection));
		if (!DraftSequence)
		{
			OutError = FDiagnostic::Failure(Issue.Code, Issue.Message, TEXT("sequence_capture"));
			OutError.PropertyPath = TEXT("/saved_animation");
			return false;
		}
		if (!ReadPreviewParts(**Saved, Parts, OutError)) return false;
		Sequence = DraftSequence.Get();
		MovieScene = Sequence->GetMovieScene();
	}

	if (!ResolveLevelSequenceFrameSequence(Sequence.Get(), Ctx.Params, FrameRequests, OutError))
	{
		return false;
	}
	if (FrameRequests.Num() <= 0)
	{
		OutError = Native(TEXT("preview_frame_sequence_empty"), TEXT("The sequence frame resolver returned no frame requests."),
			TEXT("sequence_capture"), TEXT("frame_request_count"), Number(FrameRequests.Num()), MakeShared<FJsonValueString>(TEXT("at least one frame")));
		OutError.TargetPath = AssetPath;
		return false;
	}

	// All frame requests advance on engine ticks. Limit the exemption to the
	// active job and the existing bounded publication handoff.
	CaptureTicks = MakeShared<EditorRuntime::FScopedCPUThrottleExemption>();
	if (Ctx.Params->HasField(TEXT("view")))
	{
		const TSharedPtr<FJsonObject>* View = nullptr;
		auto Vector = [&](const TCHAR* Field, FVector& Result)
		{
			const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
			if (!(*View)->TryGetArrayField(Field, Values) || Values->Num() != 3) return false;
			for (int I = 0; I < 3; ++I)
				if (!(*Values)[I]->TryGetNumber(Result[I]) || !FMath::IsFinite(Result[I])) return false;
			return true;
		};
		FMinimalViewInfo Camera;
		FVector Aim;
		double Fov = 0.;
		if (!Ctx.Params->TryGetObjectField(TEXT("view"), View) || !Vector(TEXT("eye_cm"), Camera.Location) ||
		    !Vector(TEXT("target_cm"), Aim) || Aim.Equals(Camera.Location) ||
		    !(*View)->TryGetNumberField(TEXT("fov_degrees"), Fov) || !(Fov >= 5. && Fov <= 170.) ||
		    ((*View)->HasField(TEXT("velocity_cm_s")) && !Vector(TEXT("velocity_cm_s"), CameraVelocity)))
		{
			OutError = FDiagnostic::Failure(TEXT("invalid_capture_view"),
			    TEXT("Set different eye_cm and target_cm triples, fov_degrees in [5,170] and optional velocity_cm_s."), TEXT("sequence_capture"));
			OutError.PropertyPath = TEXT("/view");
			return false;
		}
		(*View)->TryGetBoolField(TEXT("sequence_post_process"), bSequencePostProcess);
		Camera.Rotation = (Aim - Camera.Location).Rotation();
		Camera.FOV = static_cast<float>(Fov);
		CaptureCamera.Emplace(Camera);
	}
	FString DraftDirectory;
	const bool bDraft = Ctx.Params->TryGetStringField(TEXT("draft"), DraftDirectory);
	TArray<FFrameTime> Ticks;
	if (bDraft || bDebugControls)
	{
		Ticks.Reserve(FrameRequests.Num());
		for (const auto& Request : FrameRequests) Ticks.Add(Request.EvaluationFrame);
	}
	if (bDebugControls && !bDraft)
	{
		AssetEdit::FIssue Issue;
		TSharedPtr<const FJsonObject> Source;
		if (!DomainAdapters::Sequence::Animation::ReadShared(*AuthoredSequence, Source, Issue) ||
		    !BoneAuthoring::Preview::CollectActiveControls(*AuthoredSequence, *Source, SavedAlias, SavedSection,
		                                                   Ticks, DebugControls, Issue))
		{
			OutError = FDiagnostic::Failure(Issue.Code, Issue.Message, TEXT("sequence_capture"));
			OutError.PropertyPath = FString::Join(Issue.Key, TEXT("."));
			return false;
		}
	}
	if (bDraft)
	{
		DraftSequence.Reset(UE::UAI::DomainAdapters::Sequence::Animation::PreviewDraft(*Sequence.Get(),DraftDirectory,OutError,Ticks,&BonePreview,&PendingPreview));
		if (!DraftSequence) return false;
		Sequence=DraftSequence.Get(); MovieScene=Sequence->GetMovieScene();
		if (PendingPreview) return true;
	}
	return PrepareRender(OutError);
}

bool FSequenceFrameCapture::PrepareRender(FDiagnostic& OutError)
{
	const double PrepareStart = FPlatformTime::Seconds();
	ON_SCOPE_EXIT { PrepareSeconds = FPlatformTime::Seconds() - PrepareStart; };

	if (bDebugControls)
	{
		if (Ctx.Params->HasField(TEXT("draft")))
		{
			TArray<FFrameTime> Ticks;
			for (const auto& Request : FrameRequests) Ticks.Add(Request.EvaluationFrame);
			BoneAuthoring::Preview::CollectDraftControls(BonePreview, Ticks, DebugControls);
			if (DebugControls.IsEmpty())
			{
				OutError = FDiagnostic::Failure(TEXT("active_controls_source_absent"),
				    TEXT("The draft has no bone_animation preview for this capture."), TEXT("sequence_capture"));
				OutError.PropertyPath = TEXT("/debug_active_controls");
				return false;
			}
		}
		const TArray<TSharedPtr<FJsonValue>>* Names = nullptr;
		if (Ctx.Params->TryGetArrayField(TEXT("debug_active_controls"), Names))
		{
			TSet<FName> Bones;
			for (const auto& Name : *Names) Bones.Add(FName(*Name->AsString()));
			for (auto& Binding : DebugControls)
				Binding.Anchors.RemoveAll([&](const auto& Point) { return !Bones.Contains(Point.Bone); });
		}
	}

	if (!GEditor)
	{
		OutError = Native(TEXT("no_geditor"), TEXT("Sequence capture requires an active Editor."),
			TEXT("sequence_capture"), TEXT("editor_available"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true));
		OutError.TargetPath = AssetPath;
		return false;
	}
	World = GEditor->GetEditorWorldContext().World();
	if (!World.IsValid())
	{
		OutError = Native(TEXT("no_editor_world"), TEXT("Sequence capture requires an Editor world."),
			TEXT("sequence_capture"), TEXT("editor_world_available"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true));
		OutError.TargetPath = AssetPath;
		return false;
	}

	FString Target = TEXT("viewport");
	TryGetString(Ctx.Params, TEXT("target"), Target);
	Target = Target.TrimStartAndEnd().ToLower();
	RequestedTarget = Target;
	if (Target != TEXT("viewport") && Target != TEXT("camera") && Target != TEXT("sequence_camera"))
	{
		const auto* Value = UaiJson::Find(Ctx.Params->Values, TEXT("target"));
		OutError = Input(TEXT("invalid_target"), TEXT("The sequence capture target is unsupported."),
			TEXT("sequence_capture"), TEXT("/target"), Value ? *Value : nullptr, MakeShared<FJsonValueString>(TEXT("viewport, camera or sequence_camera")));
		return false;
	}

	TryGetString(Ctx.Params, TEXT("format"), Format);
	Format = Format.ToLower();
	if (Format == TEXT("jpeg"))
	{
		Format = TEXT("jpg");
	}
	if (Format != TEXT("png") && Format != TEXT("jpg") && Format != TEXT("webp"))
	{
		const auto* Value = UaiJson::Find(Ctx.Params->Values, TEXT("format"));
		OutError = Input(TEXT("unsupported_format"), TEXT("The sequence capture image format is unsupported."),
			TEXT("sequence_capture"), TEXT("/format"), Value ? *Value : nullptr, MakeShared<FJsonValueString>(TEXT("png, jpg/jpeg or webp")));
		return false;
	}

	double QualityValue = Quality;
	if (TryGetNumber(Ctx.Params, TEXT("quality"), QualityValue))
	{
		Quality = FMath::Clamp(static_cast<int32>(QualityValue), 1, 100);
	}

	double MaxSizeValue = MaxSize;
	if (TryGetNumber(Ctx.Params, TEXT("max_size"), MaxSizeValue))
	{
		MaxSize = FMath::Max(static_cast<int32>(MaxSizeValue), 1);
	}

	FIntPoint BaseCaptureSize(1920, 1080);
	double WidthValue = 0.0;
	double HeightValue = 0.0;
	const bool bHasExplicitWidth = TryGetNumber(Ctx.Params, TEXT("width"), WidthValue);
	const bool bHasExplicitHeight = TryGetNumber(Ctx.Params, TEXT("height"), HeightValue);
	if (bHasExplicitWidth && bHasExplicitHeight && WidthValue > 0.0 && HeightValue > 0.0)
	{
		BaseCaptureSize = FIntPoint(FMath::Max(FMath::RoundToInt(WidthValue), 1), FMath::Max(FMath::RoundToInt(HeightValue), 1));
	}
	else if (FLevelEditorViewportClient* ViewportClient = GetPreferredLevelViewportClient())
	{
		if (ViewportClient->Viewport)
		{
			const FIntPoint ViewportSize = ViewportClient->Viewport->GetSizeXY();
			if (ViewportSize.X > 0 && ViewportSize.Y > 0)
			{
				BaseCaptureSize = ViewportSize;
			}
		}
	}
	const int32 MaxDim = FMath::Max(BaseCaptureSize.X, BaseCaptureSize.Y);
	const float CaptureScale = (MaxSize > 0 && MaxDim > MaxSize)
		? (static_cast<float>(MaxSize) / static_cast<float>(MaxDim))
		: 1.0f;
	CaptureWidth = FMath::Max(1, FMath::RoundToInt(static_cast<float>(BaseCaptureSize.X) * CaptureScale));
	CaptureHeight = FMath::Max(1, FMath::RoundToInt(static_cast<float>(BaseCaptureSize.Y) * CaptureScale));

	TryGetBool(Ctx.Params, TEXT("fallback_to_viewport_camera"), bFallbackToViewportCamera);

	FScopedWorldDirtyState Dirty(World.Get());
	bWorldPackageWasDirty = Dirty.bWasDirty;
	ALevelSequenceActor* NewActor = nullptr;
	FMovieSceneSequencePlaybackSettings PlaybackSettings;
	PlaybackSettings.bAutoPlay = false;
	PlaybackSettings.FinishCompletionStateOverride = EMovieSceneCompletionModeOverride::ForceRestoreState;
	Player = ULevelSequencePlayer::CreateLevelSequencePlayer(World.Get(), Sequence.Get(), PlaybackSettings, NewActor);
	SequenceActor = NewActor;
	if (!Player.IsValid())
	{
		OutError = Native(TEXT("level_sequence_player_create_failed"), TEXT("The Editor could not create a player for the level sequence."),
			TEXT("sequence_capture"), TEXT("sequence_player_available"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true));
		OutError.TargetPath = AssetPath;
		return false;
	}
	if (SequenceActor.IsValid())
	{
		SequenceActor->SetFlags(RF_Transient | RF_TextExportTransient | RF_DuplicateTransient);
		SequenceActor->SetActorEnableCollision(false);
		SequenceActor->SetActorHiddenInGame(true);
		SequenceActor->SetIsTemporarilyHiddenInEditor(true);
	}

	RenderTarget.Reset(NewObject<UTextureRenderTarget2D>(GetTransientPackage(), NAME_None, RF_Transient));
	if (!RenderTarget.IsValid())
	{
		OutError = Native(TEXT("render_target_alloc_failed"), TEXT("A render target could not be allocated for sequence capture."),
			TEXT("sequence_capture"), TEXT("render_target_available"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true));
		OutError.TargetPath = AssetPath;
		return false;
	}
	RenderTarget->ClearColor = FLinearColor::Black;
	RenderTarget->InitCustomFormat(CaptureWidth, CaptureHeight, PF_B8G8R8A8, false);
	RenderTarget->UpdateResourceImmediate(true);

	FActorSpawnParameters CaptureSpawnParams;
	CaptureSpawnParams.Name = MakeUniqueObjectName(World.Get(), ASceneCapture2D::StaticClass(), TEXT("UeAgentSequenceFrameCapture"));
	CaptureSpawnParams.ObjectFlags = RF_Transient | RF_TextExportTransient | RF_DuplicateTransient;
	CaptureSpawnParams.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	CaptureSpawnParams.bTemporaryEditorActor = true;
	CaptureSpawnParams.bHideFromSceneOutliner = true;

	CaptureActor = World->SpawnActor<ASceneCapture2D>(ASceneCapture2D::StaticClass(), FTransform::Identity, CaptureSpawnParams);
	if (!CaptureActor.IsValid())
	{
		OutError = Native(TEXT("spawn_scene_capture_failed"), TEXT("The Editor world could not spawn the sequence capture actor."),
			TEXT("sequence_capture"), TEXT("capture_actor_available"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true));
		OutError.TargetPath = AssetPath;
		return false;
	}
	CaptureActor->SetActorEnableCollision(false);
	CaptureActor->SetActorHiddenInGame(true);
	CaptureActor->SetIsTemporarilyHiddenInEditor(true);

	USceneCaptureComponent2D* CaptureComp = CaptureActor->GetCaptureComponent2D();
	if (!CaptureComp)
	{
		OutError = Native(TEXT("scene_capture_component_missing"), TEXT("The sequence capture actor has no capture component."),
			TEXT("sequence_capture"), TEXT("capture_component_available"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true));
		OutError.TargetPath = AssetPath;
		return false;
	}
	CaptureComp->TextureTarget = RenderTarget.Get();
	CaptureComp->ShowFlags.SetMotionBlur(false);
	bCreateFrameSheet = FrameRequests.Num() > 1;
	TryGetBool(Ctx.Params, TEXT("create_frame_sheet"), bCreateFrameSheet) || TryGetBool(Ctx.Params, TEXT("frame_sheet"), bCreateFrameSheet) ||
		TryGetBool(Ctx.Params, TEXT("sequence_frame_image"), bCreateFrameSheet);
	bWriteIndividualFrames = FrameRequests.Num() == 1;
	TryGetBool(Ctx.Params, TEXT("write_individual_frames"), bWriteIndividualFrames) ||
		TryGetBool(Ctx.Params, TEXT("keep_individual_frames"), bWriteIndividualFrames) ||
		TryGetBool(Ctx.Params, TEXT("output_individual_frames"), bWriteIndividualFrames);
	// A single sample is itself the primary image. There is no sheet to publish in its place.
	if (FrameRequests.Num() == 1) bWriteIndividualFrames = true;
	if (FrameRequests.Num() > 1 && !bCreateFrameSheet && !bWriteIndividualFrames)
	{
		OutError = Input(TEXT("multi_frame_output_disabled"), TEXT("Multi-frame capture requires a frame sheet or individual frame output."),
			TEXT("sequence_capture"), FString(),
			Facts({ { TEXT("frame_count"), Number(FrameRequests.Num()) }, { TEXT("create_frame_sheet"), MakeShared<FJsonValueBoolean>(bCreateFrameSheet) },
				{ TEXT("write_individual_frames"), MakeShared<FJsonValueBoolean>(bWriteIndividualFrames) } }),
			MakeShared<FJsonValueString>(TEXT("frame sheet or individual frame output enabled")));
		return false;
	}
	return true;
}

bool FSequenceFrameCapture::CaptureFrame(const FLevelSequenceFrameRequest& Request, int32 SequenceIndex, FDiagnostic& OutError)
{
	const bool BoneDraft=!BonePreview.Clips.IsEmpty();
	const double FrameStart=FPlatformTime::Seconds();
	USceneCaptureComponent2D* CaptureComp = CaptureActor->GetCaptureComponent2D();
	const FFrameTime DisplayFrame =
		ConvertFrameTime(FFrameTime(Request.EvaluationFrame), MovieScene->GetTickResolution(), MovieScene->GetDisplayRate());
	Player->SetPlaybackPosition(FMovieSceneSequencePlaybackParams(DisplayFrame, EUpdatePositionMethod::Jump));
	const double JumpComplete=FPlatformTime::Seconds();
	auto OutFrameObject = MakeShared<FJsonObject>();
	if (BoneDraft)
	{
		AssetEdit::FIssue Issue;
		if(!BonePreview.Observe(*Player.Get(),Request.EvaluationFrame,*OutFrameObject,Issue))
		{
			OutError=FDiagnostic::Failure(Issue.Code,Issue.Message,TEXT("animation_preview"));
			OutError.PropertyPath=FString::Join(Issue.Key,TEXT("."));return false;
		}
	}
	else
	{
		// The jump may have spawned or removed actors. Enumerate this component class
		// afresh without walking every static actor and allocating its component array.
		for (TObjectIterator<USkeletalMeshComponent> It; It; ++It)
		{
			USkeletalMeshComponent* Mesh = *It;
			if (!IsValid(Mesh) || !Mesh->IsRegistered() || Mesh->GetWorld() != World.Get()) continue;
			const AActor* Owner = Mesh->GetOwner();
			if (!IsValid(Owner)) continue;
			const ULevel* Level = Owner->GetLevel();
			if (!Level || (!Level->bIsVisible && !Level->bIsAssociatingLevel) || Level->bIsBeingRemoved) continue;
			const FLevelCollection* Collection = Level->GetCachedLevelCollection();
			const FLevelCollection* Active = World->GetActiveLevelCollection();
			if (Active && Collection && Active != Collection && Collection->GetType() != ELevelCollectionType::StaticLevels) continue;
			Mesh->RefreshBoneTransforms();
			Mesh->UpdateComponentToWorld();
			Mesh->MarkRenderDynamicDataDirty();
		}
	}
	if (!Parts.IsEmpty())
	{
		// Resolve after each jump: spawnables can change, and the original binding may be a template.
		const auto Objects = Player->GetBoundObjects(FMovieSceneObjectBindingID(SavedBinding));
		auto* Mesh = Objects.Num() == 1 ? BoneAuthoring::Source::BoundMeshComponent(Objects[0]) : nullptr;
		for (int32 I = 0; I < Parts.Num(); ++I)
		{
			auto& Part = Parts[I];
			if (!IsValid(Mesh) || !Mesh->IsRegistered() || Mesh->GetWorld() != World.Get() ||
			    !Mesh->DoesSocketExist(Part.Socket))
			{
				OutError = FDiagnostic::Failure(TEXT("preview_attachment_unresolved"),
				    FString::Printf(TEXT("Cannot resolve %s on the playing mesh for %s."), *Part.Socket.ToString(), *SavedAlias),
				    TEXT("sequence_capture"));
				OutError.PropertyPath = FString::Printf(TEXT("/saved_animation/attachments/%d/bone"), I);
				return false;
			}
			Part.Component->SetWorldTransform(Part.Local * Mesh->GetSocketTransform(Part.Socket, RTS_World));
			if (!Part.Component->IsRegistered()) Part.Component->RegisterComponentWithWorld(World.Get());
		}
	}
	const double ObserveComplete = FPlatformTime::Seconds();
	// Resolve an attached camera after deferred transforms. CaptureScene submits
	// the world updates before rendering, in order with the texture copy.
	if (Player->GetActiveCameraComponent()) World->SendAllEndOfFrameUpdates();

	FString CameraSource = TEXT("sequence_camera");
	FString CameraObjectPath;
	FMinimalViewInfo CaptureView;

	if (CaptureCamera)
	{
		CaptureView = CaptureCamera.GetValue();
		CaptureView.Location += CameraVelocity * Request.TimeSeconds;
		if (bSequencePostProcess)
		{
			// Keep the review camera's geometry. Copy the shot's evaluated
			// look so switching angle doesn't lose its exposure or bloom.
			UCameraComponent* Camera = Player->GetActiveCameraComponent();
			if (Camera)
			{
				FMinimalViewInfo Shot;
				Camera->GetCameraView(0.f, Shot);
				CaptureView.PostProcessSettings = MoveTemp(Shot.PostProcessSettings);
				CaptureView.PostProcessBlendWeight = Shot.PostProcessBlendWeight;
			}
			OutFrameObject->SetBoolField(TEXT("sequence_post_process_applied"), Camera != nullptr);
		}
		CameraSource = TEXT("capture_view");
	}
	else if (UCameraComponent* ActiveCamera = Player->GetActiveCameraComponent())
	{
		ActiveCamera->GetCameraView(0.0f, CaptureView);
		CameraObjectPath = ActiveCamera->GetPathName();
		++SequenceCameraFrameCount;
	}
	else if (bFallbackToViewportCamera)
	{
		FLevelEditorViewportClient* ViewportClient = GetPreferredLevelViewportClient();
		if (!ViewportClient)
		{
			OutError = Native(TEXT("sequence_camera_not_found_and_no_viewport_fallback"), FString::Printf(TEXT("No sequence camera or viewport fallback is available at sample %d (frame %.9g, %.9g seconds)."), SequenceIndex, Request.FrameIndex, Request.TimeSeconds),
				TEXT("sequence_capture"), TEXT("camera_or_viewport_available"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true));
			OutError.TargetPath = AssetPath;
			return false;
		}
		CameraSource = TEXT("viewport_fallback");
		// Fallback borrows the view geometry; it is an independent world render,
		// not a copy of the editor backbuffer or its exposure history.
		CaptureView.Location = ViewportClient->GetViewLocation();
		CaptureView.Rotation = ViewportClient->GetViewRotation();
		CaptureView.FOV = ViewportClient->ViewFOV;
		++ViewportFallbackFrameCount;
	}
	else
	{
		OutError = Native(TEXT("sequence_camera_not_found"), FString::Printf(TEXT("No sequence camera is active and viewport fallback is disabled at sample %d (frame %.9g, %.9g seconds)."), SequenceIndex, Request.FrameIndex, Request.TimeSeconds),
			TEXT("sequence_capture"), TEXT("sequence_camera_available"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true));
		OutError.TargetPath = AssetPath;
		return false;
	}

	CaptureView.FOV = FMath::Clamp(CaptureView.FOV, 5.0f, 170.0f);
	// Every requested sequence time is an explicit jump. Reset temporal history
	// at the cut instead of adapting from a different requested sample.
	UE::UAI::EditorCapture::ConfigureCameraCapture(*CaptureComp, CaptureView, true);
	const FIntPoint ShotSize(CaptureWidth, CaptureHeight);
	FActiveControlOverlay Overlay;
	if (bDebugControls && !Overlay.Project(*Player.Get(), *CaptureComp, ShotSize, DebugControls, SequenceIndex, OutError))
		return false;
	const double CameraComplete=FPlatformTime::Seconds();
	CaptureComp->CaptureScene();
	const double Dispatched = FPlatformTime::Seconds();
	JumpSeconds += JumpComplete - FrameStart;
	ObserveSeconds += ObserveComplete - JumpComplete;
	CameraSeconds += CameraComplete - ObserveComplete;
	DispatchSeconds += Dispatched - CameraComplete;

	// The player and camera can already be at a later time when the copy completes.
	OutFrameObject->SetNumberField(TEXT("frame_index"), Request.FrameIndex);
	OutFrameObject->SetStringField(TEXT("frame_label"), FString::Printf(TEXT("F%.9g"), Request.FrameIndex));
	OutFrameObject->SetNumberField(TEXT("time_seconds"), Request.TimeSeconds);
	OutFrameObject->SetNumberField(TEXT("evaluation_frame"), Request.EvaluationFrame.AsDecimal());
	const FQualifiedFrameTime PlayerTime = Player->GetCurrentTime();
	OutFrameObject->SetNumberField(TEXT("actual_display_frame"), ConvertFrameTime(PlayerTime.Time, PlayerTime.Rate, MovieScene->GetDisplayRate()).AsDecimal());
	OutFrameObject->SetNumberField(TEXT("actual_time_seconds"), PlayerTime.AsSeconds() - Player->GetStartTime().AsSeconds());
	OutFrameObject->SetStringField(TEXT("camera_source"), CameraSource);
	OutFrameObject->SetStringField(TEXT("camera_object_path"), CameraObjectPath);
	OutFrameObject->SetNumberField(TEXT("camera_fov"), CaptureView.FOV);
	if (!BonePreview.Clips.IsEmpty())
	{
		const FVector P=CaptureComp->GetComponentLocation();
		const FQuat Q=CaptureComp->GetComponentQuat();
		auto Frame=MakeShared<FJsonObject>();
		Frame->SetArrayField(TEXT("translation_cm"),{Number(P.X),Number(P.Y),Number(P.Z)});
		Frame->SetArrayField(TEXT("rotation_xyzw"),{Number(Q.X),Number(Q.Y),Number(Q.Z),Number(Q.W)});
		auto Reference=MakeShared<FJsonObject>();
		Reference->SetStringField(TEXT("space"),TEXT("sequence_world"));
		Reference->SetObjectField(TEXT("frame"),Frame);
		OutFrameObject->SetObjectField(TEXT("camera_reference"),Reference);
		const bool Centered=CaptureComp->ProjectionType==ECameraProjectionMode::Perspective &&
		                     !CaptureComp->bUseCustomProjectionMatrix && !CaptureComp->bMainViewCamera;
		OutFrameObject->SetBoolField(TEXT("camera_projection_supported"),Centered);
		OutFrameObject->SetNumberField(TEXT("camera_aspect"),double(ShotSize.X)/ShotSize.Y);
		if (Centered)
		{
			// SceneCaptureRendering builds its matrix from the horizontal half angle of the original render target.
			const double Half=FMath::DegreesToRadians(.5*CaptureComp->FOVAngle);
			const double HFov=2.*FMath::RadiansToDegrees(FMath::Atan((1.+CaptureComp->Overscan)*FMath::Tan(Half)));
			OutFrameObject->SetNumberField(TEXT("camera_hfov_deg"),HFov);
		}
	}
	OutFrameObject->SetStringField(TEXT("projection_mode"), CaptureView.ProjectionMode == ECameraProjectionMode::Orthographic ? TEXT("orthographic") : TEXT("perspective"));
	OutFrameObject->SetNumberField(TEXT("post_process_blend_weight"), CaptureView.PostProcessBlendWeight);
	OutFrameObject->SetStringField(TEXT("exposure_history"), TEXT("independent_camera_cut"));
	OutFrameObject->SetBoolField(TEXT("persistent_rendering_state"), CaptureComp->bAlwaysPersistRenderingState);
	if (SequenceIndex == 0) FirstCameraSource = CameraSource;
	if (FrameRequests.Num() > 1)
	{
		FPendingFrame Pending;
		if (!EditorCapture::FCaptureSurface::SubmitTarget(*RenderTarget.Get(), Pending.Readback, OutError)) return false;
		Pending.SubmitTime = FPlatformTime::Seconds();
		Pending.Metadata = MoveTemp(OutFrameObject);
		Pending.Overlay = MoveTemp(Overlay);
		PendingFrames.Add(MoveTemp(Pending));
		return true;
	}

	// The immediate single-image contract must finish on this tick.
	FRenderTarget* Surface = RenderTarget->GameThread_GetRenderTargetResource();
	if (!Surface)
	{
		FlushRenderingCommands();
		OutError = Native(TEXT("render_target_resource_missing"), FString::Printf(TEXT("The sequence capture render resource is unavailable at sample %d (frame %.9g, %.9g seconds)."), SequenceIndex, Request.FrameIndex, Request.TimeSeconds),
			TEXT("sequence_capture"), TEXT("render_resource_available"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true));
		OutError.TargetPath = AssetPath;
		return false;
	}

	TArray<FColor> Pixels;
	FReadSurfaceDataFlags ReadFlags(RCM_UNorm);
	ReadFlags.SetLinearToGamma(false);
	if (!Surface->ReadPixels(Pixels, ReadFlags))
	{
		OutError = Native(TEXT("read_render_target_failed"), FString::Printf(TEXT("The sequence capture render target could not be read at sample %d (frame %.9g, %.9g seconds)."), SequenceIndex, Request.FrameIndex, Request.TimeSeconds),
			TEXT("sequence_capture"), TEXT("read_pixels_succeeded"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true));
		OutError.TargetPath = AssetPath;
		return false;
	}
	return CompleteFrame(OutFrameObject, MoveTemp(Pixels), ShotSize, Overlay, OutError);
}

bool FSequenceFrameCapture::CompleteFrame(const TSharedPtr<FJsonObject>& OutFrameObject,
	TArray<FColor>&& Pixels, FIntPoint ShotSize, const FActiveControlOverlay& Overlay, FDiagnostic& OutError)
{
	const double Started = FPlatformTime::Seconds();
	const int32 SequenceIndex = CapturedFrames.Num();
	const auto& Request = FrameRequests[SequenceIndex];
	for (FColor& Pixel : Pixels)
	{
		Pixel.A = 255;
	}

	TArray<FColor> ResizedPixels;
	FIntPoint ResizedSize(0, 0);
	if (!UE::UAI::DomainAdapters::CaptureMediaLongJob::FCaptureImageProcessing::ResizePixelsMaxSize(MoveTemp(Pixels), ShotSize, MaxSize, ResizedPixels,
																									ResizedSize, OutError))
	{
		return false;
	}

	if (bDebugControls) Overlay.Draw(ResizedPixels, ResizedSize, *OutFrameObject);
	FString OutPath;
	int64 Bytes = 0;
	if (bWriteIndividualFrames)
	{
		OutPath = FViewportCapture::MakeShotPath(Format);
		if (!UE::UAI::DomainAdapters::CaptureMediaLongJob::FCaptureImageProcessing::WriteCompressedImage(ResizedPixels, ResizedSize, Format, Quality,
			OutPath, OutError, bDebugControls || ShotSize != ResizedSize, &EncodedPngs))
		{
			return false;
		}
		UnpublishedFiles.Add(OutPath);
		Bytes = IFileManager::Get().FileSize(*OutPath);
	}

	if (bCreateFrameSheet && FrameRequests.Num() > 1)
	{
		if (FrameSheetTileSize.X <= 0)
		{
			FrameSheetTileSize = ResizedSize;
			if (!FrameSheet.Initialize(FrameRequests.Num(), ResizedSize, Ctx.Params, OutError)) return false;
		}
		if (ResizedSize != FrameSheetTileSize)
		{
			OutError = Native(TEXT("frame_sheet_capture_size_mismatch"),
				FString::Printf(TEXT("Captured sample %d has a different size from the first frame-sheet tile."), SequenceIndex),
				TEXT("sequence_capture"), TEXT("frame_size"), Size(ResizedSize), Size(FrameSheetTileSize));
			OutError.TargetPath = AssetPath;
			return false;
		}
		if (!FrameSheet.Append(ResizedPixels, FString::Printf(TEXT("F%.9g"), Request.FrameIndex), OutError)) return false;
	}

	OutFrameObject->SetNumberField(TEXT("sequence_index"), SequenceIndex);
	if (!OutPath.IsEmpty())
	{
		OutFrameObject->SetStringField(TEXT("file_path"), OutPath);
		OutFrameObject->SetNumberField(TEXT("bytes"), static_cast<double>(Bytes));
	}
	OutFrameObject->SetNumberField(TEXT("width"), ResizedSize.X);
	OutFrameObject->SetNumberField(TEXT("height"), ResizedSize.Y);
	CapturedFrames.Add(MakeShared<FJsonValueObject>(OutFrameObject));
	EncodeSeconds += FPlatformTime::Seconds() - Started;
	return true;
}

bool FSequenceFrameCapture::Tick(TSharedPtr<FJsonObject>& OutData, bool& bOutComplete, FDiagnostic& OutError)
{
	bOutComplete = false;
	ON_SCOPE_EXIT { UnifiedOptionsReport.LocateDiagnosticSource(OutError); };
	if(PendingPreview)
	{
		bool Ready=false;
		if(!PendingPreview->Poll(Ready,BonePreview,OutError))return false;
		if(!Ready)return true;
		PendingPreview.Reset();
		const double PrepareStart=FPlatformTime::Seconds();
		if(!PrepareRender(OutError))return false;
		if (!BonePreview.Clips.IsEmpty())
			UE_LOG(LogTemp,Display,TEXT("Bone draft prepare_render_ms=%.3f"),1000.*(FPlatformTime::Seconds()-PrepareStart));
	}
	if (!World.IsValid() || !GEditor || GEditor->GetEditorWorldContext().World() != World.Get()
		|| !Sequence.IsValid() || !MovieScene.IsValid() || !Player.IsValid() || !CaptureActor.IsValid() || !RenderTarget.IsValid())
	{
		OutError = FDiagnostic::Failure(TEXT("sequence_capture_context_lost"), TEXT("The sequence player, world or capture surface changed during capture."), TEXT("sequence_capture"), AssetPath);
		return false;
	}
	if (LastEngineFrame.IsSet() && LastEngineFrame.GetValue() == GFrameCounter) return true;
	LastEngineFrame = GFrameCounter;
	// Submit at most one new time per engine frame. Drain in request order even
	// when a later GPU fence has already signalled. A full queue applies backpressure.
	while (!PendingFrames.IsEmpty())
	{
		auto& Head = PendingFrames[0];
		TArray<FColor> Pixels;
		FIntPoint Size;
		double Copy = 0.;
		if (!Head.Readback->Take(Pixels, Size, OutError, &Copy)) break;
		CopySeconds += Copy;
		ReadbackAge += FPlatformTime::Seconds() - Head.SubmitTime;
		if (!OutError.IsEmpty() || !CompleteFrame(Head.Metadata, MoveTemp(Pixels), Size, Head.Overlay, OutError)) return false;
		PendingFrames.RemoveAt(0, 1, EAllowShrinking::No);
	}
	for (auto& Pending : PendingFrames) Pending.Readback->Poll();
	const int32 Index = CapturedFrames.Num() + PendingFrames.Num();
	if (Index < FrameRequests.Num() && PendingFrames.Num() < MaxInFlight)
	{
		FScopedWorldDirtyState Dirty(World.Get());
		if (!CaptureFrame(FrameRequests[Index], Index, OutError)) return false;
	}
	if (CapturedFrames.Num() < FrameRequests.Num()) return true;
	UE_LOG(LogTemp, Display, TEXT("UAI sequence frames=%d load_ms=%.3f prepare_ms=%.3f jump_ms=%.3f observe_ms=%.3f camera_ms=%.3f dispatch_ms=%.3f encode_ms=%.3f copy_ms=%.3f mean_pending_ms=%.3f"),
		CapturedFrames.Num(), LoadSeconds*1000., PrepareSeconds*1000., JumpSeconds*1000., ObserveSeconds*1000., CameraSeconds*1000., DispatchSeconds*1000., EncodeSeconds*1000., CopySeconds*1000., ReadbackAge*1000./FMath::Max(1,CapturedFrames.Num()));
	OutData = MakeShared<FJsonObject>();
	bOutComplete = Finish(OutData, OutError);
	return bOutComplete;
}

bool FSequenceFrameCapture::Finish(TSharedPtr<FJsonObject>& OutData, FDiagnostic& OutError)
{
	const auto FirstFrameObject = CapturedFrames[0]->AsObject();
	const FFrameRate DisplayRate = MovieScene->GetDisplayRate();
	FString FrameSheetPath;
	TSharedPtr<FJsonObject> FrameSheetData;
	if (bCreateFrameSheet && FrameRequests.Num() > 1)
	{
		if (!FrameSheet.Write(Ctx.Params, Format, Quality, FrameSheetPath, FrameSheetData, OutError, &EncodedPngs))
		{
			if (OutError.TargetPath.IsEmpty()) OutError.TargetPath = AssetPath;
			return false;
		}
	}

	OutData->SetStringField(TEXT("asset_path"), Sequence->GetOutermost()->GetName());
	OutData->SetStringField(TEXT("object_path"), Sequence->GetPathName());
	if (FrameSheetData.IsValid())
	{
		OutData->SetStringField(TEXT("file_path"), FrameSheetPath);
		OutData->SetNumberField(TEXT("width"), FrameSheetData->GetNumberField(TEXT("width")));
		OutData->SetNumberField(TEXT("height"), FrameSheetData->GetNumberField(TEXT("height")));
		OutData->SetNumberField(TEXT("bytes"), FrameSheetData->GetNumberField(TEXT("bytes")));
	}
	else
	{
		FString FirstFramePath;
		FirstFrameObject->TryGetStringField(TEXT("file_path"), FirstFramePath);
		OutData->SetStringField(TEXT("file_path"), FirstFramePath);
		OutData->SetNumberField(TEXT("width"), FirstFrameObject->GetNumberField(TEXT("width")));
		OutData->SetNumberField(TEXT("height"), FirstFrameObject->GetNumberField(TEXT("height")));
		double FirstFrameBytes = 0.0;
		FirstFrameObject->TryGetNumberField(TEXT("bytes"), FirstFrameBytes);
		OutData->SetNumberField(TEXT("bytes"), FirstFrameBytes);
	}
	OutData->SetStringField(TEXT("target"), RequestedTarget);
	OutData->SetStringField(TEXT("capture_mode"), TEXT("level_sequence_player_scene_capture"));
	OutData->SetStringField(TEXT("render_path"), TEXT("scene_capture_final_color_ldr"));
	OutData->SetStringField(TEXT("format"), Format);
	OutData->SetNumberField(TEXT("frame_index"), FirstFrameObject->GetNumberField(TEXT("frame_index")));
	OutData->SetNumberField(TEXT("time_seconds"), FirstFrameObject->GetNumberField(TEXT("time_seconds")));
	OutData->SetNumberField(TEXT("frame_count"), FrameRequests.Num());
	OutData->SetArrayField(TEXT("frames"), MoveTemp(CapturedFrames));
	if (!BonePreview.Clips.IsEmpty())
	{
		auto Stats=MakeShared<FJsonObject>();Stats->SetNumberField(TEXT("native_seeks"),BonePreview.Seeks);
		Stats->SetNumberField(TEXT("freeze_ms"),BonePreview.FreezeMs);TArray<TSharedPtr<FJsonValue>> Clips;
		for (const auto& C:BonePreview.Clips)
		{
			auto Row=MakeShared<FJsonObject>();Row->SetStringField(TEXT("binding"),C.Alias);
			Row->SetNumberField(TEXT("tracks"),C.TrackCount);Row->SetNumberField(TEXT("samples"),C.SolvedSamples);
			Row->SetNumberField(TEXT("solve_ms"),C.SolveMs);Row->SetNumberField(TEXT("write_ms"),C.WriteMs);
			Row->SetNumberField(TEXT("confirmed_reference_reads"),C.ConfirmedReads);
			Row->SetNumberField(TEXT("max_group_variables"),C.MaxVariables);Row->SetNumberField(TEXT("ik_fk"),C.FK);Row->SetNumberField(TEXT("ik_iterations"),C.Iterations);
			auto Projection=MakeShared<FJsonObject>();
			for(const auto& P:C.Projection)
			{
				auto Peak=MakeShared<FJsonObject>();Peak->SetStringField(TEXT("bone"),P.Value.Bone.ToString());
				Peak->SetNumberField(TEXT("seconds"),P.Value.Seconds);Peak->SetNumberField(TEXT("max_difference"),P.Value.Value);
				Projection->SetObjectField(P.Key,Peak);
			}
			if(!C.Projection.IsEmpty())Row->SetObjectField(TEXT("base_projected_to_definition"),Projection);
			Row->SetNumberField(TEXT("first_tick"),C.Ticks.GetLowerBoundValue().Value);Row->SetNumberField(TEXT("end_tick"),C.Ticks.GetUpperBoundValue().Value);
			TArray<TSharedPtr<FJsonValue>> Sources;for(const auto& Source:C.ReplacedSources)Sources.Add(MakeShared<FJsonValueString>(Source));
			Row->SetArrayField(TEXT("replaced_sources"),Sources);Clips.Add(MakeShared<FJsonValueObject>(Row));
		}
		Stats->SetArrayField(TEXT("clips"),Clips);FirstFrameObject->SetObjectField(TEXT("bone_preview"),Stats);
	}
	OutData->SetBoolField(TEXT("frame_sheet_created"), FrameSheetData.IsValid());
	OutData->SetBoolField(TEXT("individual_frame_files_created"), bWriteIndividualFrames);
	if (FrameSheetData.IsValid())
	{
		OutData->SetStringField(TEXT("frame_sheet_file_path"), FrameSheetPath);
		OutData->SetStringField(TEXT("sequence_frame_image_path"), FrameSheetPath);
		OutData->SetObjectField(TEXT("frame_sheet"), FrameSheetData);
	}
	OutData->SetNumberField(TEXT("display_rate_numerator"), DisplayRate.Numerator);
	OutData->SetNumberField(TEXT("display_rate_denominator"), DisplayRate.Denominator);
	OutData->SetNumberField(TEXT("tick_resolution_numerator"), MovieScene->GetTickResolution().Numerator);
	OutData->SetNumberField(TEXT("tick_resolution_denominator"), MovieScene->GetTickResolution().Denominator);
	OutData->SetStringField(TEXT("camera_source"), FirstCameraSource);
	if (CaptureCamera) OutData->SetObjectField(TEXT("view"), Ctx.Params->GetObjectField(TEXT("view")));
	if (bDebugControls) OutData->SetField(TEXT("debug_active_controls"), Ctx.Params->TryGetField(TEXT("debug_active_controls")));
	if (!SavedAnimation.IsEmpty()) OutData->SetObjectField(TEXT("saved_animation"), Ctx.Params->GetObjectField(TEXT("saved_animation")));
	OutData->SetNumberField(TEXT("sequence_camera_frame_count"), SequenceCameraFrameCount);
	OutData->SetNumberField(TEXT("viewport_fallback_frame_count"), ViewportFallbackFrameCount);
	OutData->SetBoolField(TEXT("fallback_to_viewport_camera"), bFallbackToViewportCamera);
	OutData->SetBoolField(TEXT("world_package_was_dirty_before_capture"), bWorldPackageWasDirty);
	UnpublishedFiles.Reset();
	auto Publish=MoveTemp(CaptureTicks);
	Cancel();
	CaptureTicks=MoveTemp(Publish);
	OutData->SetBoolField(TEXT("restored_world_dirty_state"), World.IsValid() && World->GetOutermost()->IsDirty() == bWorldPackageWasDirty);
	UeAgentCaptureSequenceFrameOptions::AttachUnifiedSequenceFrameOptionsReport(OutData, UnifiedOptionsReport);
	return true;
	}

void FSequenceFrameCapture::CancelAndNotify(TFunction<void()> Done)
{
	Cancel();
	if (PendingPreview) PendingPreview->WhenFinished(MoveTemp(Done));
	else Done();
}
void FSequenceFrameCapture::Cancel()
{
	if(PendingPreview) PendingPreview->Cancel();
	CaptureTicks.Reset();
	PendingFrames.Reset();
	RenderTarget.Reset();
	for (auto& Part : Parts)
		if (IsValid(Part.Component.Get())) Part.Component->DestroyComponent();
	Parts.Reset();
	if (!Player.IsValid() && !CaptureActor.IsValid() && !SequenceActor.IsValid() && !DraftSequence && UnpublishedFiles.IsEmpty()) return;
	FScopedWorldDirtyState Dirty(World.Get());
	if (Player.IsValid()) {Player->RestoreState(); Player->Stop();}
	if (CaptureActor.IsValid()) CaptureActor->Destroy();
	if (SequenceActor.IsValid()) SequenceActor->Destroy(false, false);
	Player.Reset();
	CaptureActor.Reset();
	SequenceActor.Reset();
	DraftSequence.Reset();
	BonePreview = {};
	for (const FString& Path : UnpublishedFiles) DiscardProducedCaptureFile(Path);
	UnpublishedFiles.Reset();
}
}

bool FSequenceCapture::TryCreate(const FUeAgentRequestContext& Context, TSharedPtr<IViewportFrameCapture>& OutCapture,
	UE::UAI::Contract::FDiagnostic& OutError)
{
	auto Capture = MakeShared<FSequenceFrameCapture>(Context);
	if (!Capture->Prepare(OutError)) return false;
	OutCapture = MoveTemp(Capture);
	return true;
}
}
