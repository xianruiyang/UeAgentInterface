// Copyright Epic Games, Inc. All Rights Reserved.

#include "DomainAdapters/EditorSessionOperation/UeAgentPieLaunchPolicy.h"
#include "UObject/Package.h"
#include "DomainAdapters/ContentGraphRead/UeAgentContentGraphReadProductionEnvironment.h"

#include "Async/Async.h"
#include "Dom/JsonObject.h"
#include "Editor.h"
#include "Editor/UnrealEdEngine.h"
#include "Engine/Blueprint.h"
#include "Features/IModularFeatures.h"
#if __has_include("IPIEBlueprintCompileErrorHandler.h")
#include "IPIEBlueprintCompileErrorHandler.h"
#define UAI_HAS_COMPILE_POLICY 1
#else
#include "IPIEAuthorizer.h"
#include "IOutOfDateAssetCompilation.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#define UAI_HAS_COMPILE_POLICY 0
#endif
#include "PlayInEditorDataTypes.h"
#include "DomainAdapters/EditorProject/UeAgentSettingsConfig.h"
#include "DomainAdapters/PieRuntimeDebug/UeAgentPieRuntimeDiagnostics.h"
#include "DomainAdapters/PieRuntimeDebug/UeAgentPieGameAudio.h"
#include "Framework/Application/SlateApplication.h"
#include "GenericPlatform/GenericWindow.h"
#include "RHIGlobals.h"
#include "Widgets/SWindow.h"
#include "Settings/LevelEditorPlaySettings.h"
#include "UnrealEdGlobals.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UObjectGlobals.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringDiagnostics.h"

namespace UE::UAI::DomainAdapters::EditorSessionOperation
{
	#if UAI_HAS_COMPILE_POLICY
	using FLaunchHook = IPIEBlueprintCompileErrorHandler;
#else
	using FLaunchHook = UE::PIE::IOutOfDateAssetCompilation;
#endif
	namespace
	{
		using namespace PieRuntimeDebug::PieDiagnostics;
		struct FPieWindowPreferences
		{
			FIntPoint Size;
			FIntPoint Position;
			FIntPoint LastSize;
			TArray<FIntPoint> InstancePositions;
			bool bCaptured = false;

			void Capture()
			{
				const ULevelEditorPlaySettings* Settings = GetDefault<ULevelEditorPlaySettings>();
				Size = FIntPoint(Settings->NewWindowWidth, Settings->NewWindowHeight);
				Position = Settings->NewWindowPosition;
				LastSize = Settings->LastSize;
				InstancePositions = Settings->MultipleInstancePositions;
				bCaptured = true;
			}

			bool Restore(UE::UAI::Contract::FDiagnostic& Error)
			{
				if (!bCaptured) return true;
				ULevelEditorPlaySettings* Settings = GetMutableDefault<ULevelEditorPlaySettings>();
				Settings->NewWindowWidth = Size.X;
				Settings->NewWindowHeight = Size.Y;
				Settings->NewWindowPosition = Position;
				Settings->LastSize = LastSize;
				Settings->MultipleInstancePositions = InstancePositions;
				Settings->PostEditChange();
				Settings->SaveConfig();
				TStrongObjectPtr<ULevelEditorPlaySettings> Readback(
					DuplicateObject<ULevelEditorPlaySettings>(Settings, GetTransientPackage()));
				const FString Filename = EditorProject::SettingsConfigFilename(*Settings);
				if (!EditorProject::ReadSettingsConfig(*Readback, *Settings, Filename, Error)) return false;
				if (Readback->NewWindowWidth != Size.X || Readback->NewWindowHeight != Size.Y
					|| Readback->NewWindowPosition != Position || Readback->MultipleInstancePositions != InstancePositions)
				{
					const auto PositionsFact = [](const TArray<FIntPoint>& Positions) {
						TArray<TSharedPtr<FJsonValue>> Values;
						for (const FIntPoint& Point : Positions)
							Values.Add(Facts({{TEXT("x"), Number(Point.X)}, {TEXT("y"), Number(Point.Y)}}));
						return MakeShared<FJsonValueArray>(MoveTemp(Values));
					};
					Error = Native(TEXT("pie_runtime_window_preferences_restore_failed"),
						TEXT("The saved Play window preferences differ from their values before native PIE shutdown."),
						TEXT("pie_session_cleanup"), TEXT("window_preferences"),
						Facts({{TEXT("width"), Number(Readback->NewWindowWidth)}, {TEXT("height"), Number(Readback->NewWindowHeight)},
							{TEXT("position_x"), Number(Readback->NewWindowPosition.X)}, {TEXT("position_y"), Number(Readback->NewWindowPosition.Y)},
							{TEXT("instance_positions"), PositionsFact(Readback->MultipleInstancePositions)}}),
						Facts({{TEXT("width"), Number(Size.X)}, {TEXT("height"), Number(Size.Y)},
							{TEXT("position_x"), Number(Position.X)}, {TEXT("position_y"), Number(Position.Y)},
							{TEXT("instance_positions"), PositionsFact(InstancePositions)}}));
					Error.Source.SourceFile = Filename;
					Error.TargetPath = Settings->GetPathName();
					return false;
				}
				bCaptured = false;
				return true;
			}
		};

	}

	struct FPieLaunchPolicy::FImpl final : FLaunchHook
	{
		TStrongObjectPtr<ULevelEditorPlaySettings> Settings;
		FCompletion Completion;
		mutable Contract::FDiagnostic Diagnostic;
		FDelegateHandle CancelHandle;
		FDelegateHandle StartedHandle;
		bool bRegistered = false;

		// One hidden, non-activating viewport for both native preview and paused play.
		// Only game-thread callbacks own Slate objects. An editor-owned window is
		// destroyed by UnrealEd, including the failed startup / cancellation path.
		FPieWindowPreferences Preferences;
		TSharedPtr<SWindow> Surface;
		TSharedPtr<bool> WindowClosed;
		FDelegateHandle PreEnd, Shutdown;
		Contract::FDiagnostic PreferenceFailure;
		bool bEditorOwnsSurface = false;

		~FImpl() { Disarm(); ReleaseSurface(); }

		void ReleaseSurface()
		{
			check(IsInGameThread());
			FEditorDelegates::PrePIEEnded.Remove(PreEnd);
			FEditorDelegates::ShutdownPIE.Remove(Shutdown);
			PreEnd.Reset();
			Shutdown.Reset();
			Contract::FDiagnostic Error;
			if (!Preferences.Restore(Error)) PreferenceFailure.Append(Error);
			if (Surface && !bEditorOwnsSurface && !*WindowClosed && FSlateApplication::IsInitialized())
				FSlateApplication::Get().RequestDestroyWindow(Surface.ToSharedRef());
			Surface.Reset();
			WindowClosed.Reset();
			bEditorOwnsSurface = false;
		}

		bool CreateSurface(FRequestPlaySessionParams& Params, FIntPoint ViewportSize, bool bAudio, Contract::FDiagnostic& OutError)
		{
			using namespace PieRuntimeDebug::PieDiagnostics;
			if (!FSlateApplication::IsInitialized())
			{
				OutError = Native(TEXT("pie_runtime_editor_slate_unavailable"), TEXT("Slate is unavailable for creating the PIE window."), TEXT("pie_session"), TEXT("slate_initialized"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true));
				return false;
			}
			const uint32 MaxDimension = GetMax2DTextureDimension();
			if (static_cast<uint32>(ViewportSize.X) > MaxDimension || static_cast<uint32>(ViewportSize.Y) > MaxDimension)
			{
				const bool bWidth = static_cast<uint32>(ViewportSize.X) > MaxDimension;
				OutError = Input(TEXT("pie_runtime_viewport_dimension_unsupported"),
					TEXT("The requested PIE viewport dimension exceeds the active renderer's maximum 2D texture dimension."),
					TEXT("pie_session"), bWidth ? TEXT("/parameters/viewport_width") : TEXT("/parameters/viewport_height"),
					Number(bWidth ? ViewportSize.X : ViewportSize.Y),
					Facts({{TEXT("minimum"), Number(1)}, {TEXT("maximum"), Number(MaxDimension)}}));
				return false;
			}
			ULevelEditorPlaySettings* PlaySettings = Settings.Get();
			PlaySettings->GameGetsMouseControl = false;
			PlaySettings->UseMouseForTouch = false;
			PlaySettings->ShowMouseControlLabel = false;
			PlaySettings->ViewportGetsHMDControl = false;
			PlaySettings->ShouldMinimizeEditorOnVRPIE = false;
			PlaySettings->bShouldMinimizeEditorOnNonVRPIE = false;
			// Keep the initial realtime device silent even when audio is requested.
			// UE replaces it before BeginPlay with a unique, hardware-free mixer.
			PlaySettings->EnableGameSound = false;
			PlaySettings->bUseNonRealtimeAudioDevice = bAudio;
			PlaySettings->SoloAudioInFirstPIEClient = false;
			PlaySettings->EnablePIEEnterAndExitSounds = false;
			PlaySettings->PIEAlwaysOnTop = false;
			PlaySettings->SetPlayNetMode(EPlayNetMode::PIE_Standalone);
			PlaySettings->SetRunUnderOneProcess(true);
			PlaySettings->SetPlayNumberOfClients(1);
			PlaySettings->bLaunchSeparateServer = false;

			const TSharedRef<SWindow> Window = SNew(SWindow)
				.Title(FText::FromString(TEXT("UAI Background PIE")))
				.Tag(TEXT("UAIBackgroundPIEWindow"))
				.ClientSize(FVector2D(ViewportSize))
				.AdjustInitialSizeAndPositionForDPIScale(false)
				.AutoCenter(EAutoCenter::None)
				.ScreenPosition(FVector2D::ZeroVector)
				.SizingRule(ESizingRule::FixedSize)
				.FocusWhenFirstShown(false)
				.ActivationPolicy(EWindowActivationPolicy::Never)
				.IsTopmostWindow(false)
				.HasCloseButton(false)
				.SupportsMaximize(false)
				.SupportsMinimize(false)
				.CreateTitleBar(false)
				.SaneWindowPlacement(false);
			Window->SetAllowFastUpdate(true);
			WindowClosed = MakeShared<bool>(false);
			Window->GetOnWindowClosedEvent().AddLambda([Closed = WindowClosed](const TSharedRef<SWindow>&) { *Closed = true; });
			Surface = Window;
			FSlateApplication::Get().AddWindow(Window, false);
			// A hidden window can still receive an explicit OS focus request when
			// the game viewport is registered. Disable input on our native host
			// only. Its Slate tree remains enabled for the session's virtual user.
			if (const auto Host = Window->GetNativeWindow()) Host->Enable(false);
			Params.CustomPIEWindow = Window;
			// Capture immediately before UE saves the hidden layout, so deliberate
			// preference changes during play survive. Never touch another PIE.
			PreEnd = FEditorDelegates::PrePIEEnded.AddLambda([this, bAudio](bool) {
				if (!GUnrealEd) return;
				const auto Active = GUnrealEd->GetPlayInEditorSessionInfo();
				if (Active.IsSet() && Active->OriginalRequestParams.EditorPlaySettings == Settings.Get())
				{
					bEditorOwnsSurface = true;
					Preferences.Capture();
					if (bAudio && GUnrealEd->PlayWorld)
						PieRuntimeDebug::ReleasePieAudioClock(*GUnrealEd->PlayWorld);
				}
			});
			Shutdown = FEditorDelegates::ShutdownPIE.AddLambda([this](bool) {
				Contract::FDiagnostic Error;
				if (!Preferences.Restore(Error)) PreferenceFailure.Append(Error);
			});
			return true;
		}

		void Disarm()
		{
			check(IsInGameThread());
			if (bRegistered)
			{
				IModularFeatures::Get().UnregisterModularFeature(GetModularFeatureName(), this);
#if !UAI_HAS_COMPILE_POLICY
				IModularFeatures::Get().UnregisterModularFeature(IPIEAuthorizer::GetModularFeatureName(), &Authorizer);
#endif
				bRegistered = false;
			}
			FEditorDelegates::CancelPIE.Remove(CancelHandle);
			FEditorDelegates::PostPIEStarted.Remove(StartedHandle);
			CancelHandle.Reset();
			StartedHandle.Reset();
		}

		void Complete(const bool bStarted)
		{
			if (!GUnrealEd) return;
			const auto Queued = GUnrealEd->GetPlaySessionRequest();
			const auto Active = GUnrealEd->GetPlayInEditorSessionInfo();
			const bool bOwnsQueued = Queued.IsSet() && Queued->EditorPlaySettings == Settings.Get();
			const bool bOwnsActive = bStarted && Active.IsSet()
				&& Active->OriginalRequestParams.EditorPlaySettings == Settings.Get();
			if (!bOwnsQueued && !bOwnsActive) return;
			bEditorOwnsSurface |= bOwnsActive;
			Disarm();
			if (!bStarted && Diagnostic.IsEmpty())
			{
				Diagnostic = Contract::FDiagnostic::Failure(TEXT("pie_launch_cancelled"),
					TEXT("The native editor cancelled the PIE launch before a play world became active."), TEXT("pie_launch"));
				Diagnostic.SourceKind = TEXT("native_result");
			}
			// CancelPIE is broadcast before UnrealEd resets its queued/session state.
			// Defer consumers so their cleanup cannot reenter that native cancellation.
			if (Completion)
				AsyncTask(ENamedThreads::GameThread,
					[Callback = MoveTemp(Completion), Error = Diagnostic, bStarted]() { Callback(bStarted, Error); });
		}

#if UAI_HAS_COMPILE_POLICY
		bool CancelOnBlueprintCompileErrors(const FRequestPlaySessionParams& Request,
			const TArray<UBlueprint*>& ErroredBlueprints) override
		{
			return RecordCompilationFailures(Request, ErroredBlueprints);
		}
#else
		// In stock 5.9 the native error dialog precedes out-of-date compilers.
		// Request permission is the last public, non-silent hook ahead of that
		// dialog. Never compile on an idle toolbar query or someone else's PIE.
		struct FAuthorizer final : IPIEAuthorizer
		{
			const FImpl& Policy;
			explicit FAuthorizer(const FImpl& In) : Policy(In) {}

			TValueOrError<bool, FText> IsPIEAuthorizedInternal(bool) const override
			{
				return MakeValue(true);
			}

			TValueOrError<bool, FText> RequestPIEPermissionInternal(bool) const override
			{
				if (!GUnrealEd) return MakeValue(true);
				const auto Request = GUnrealEd->GetPlaySessionRequest();
				if (!Request.IsSet() || Request->EditorPlaySettings != Policy.Settings.Get())
					return MakeValue(true);

				TArray<TWeakObjectPtr<UBlueprint>> Pending;
				for (TObjectIterator<UBlueprint> It; It; ++It)
				{
					UBlueprint* BP = *It;
					if (!IsValid(BP) || BP->IsUpToDate() || BP->Status == BS_Unknown
						|| BP->GetPackage()->HasAnyPackageFlags(PKG_ForDiffing)) continue;
					if ((BP->IsPossiblyDirty() || FBlueprintEditorUtils::IsLevelScriptBlueprint(BP))
						&& !FBlueprintEditorUtils::IsDataOnlyBlueprint(BP)) Pending.Add(BP);
				}

				TArray<UBlueprint*> Errors;
				for (const TWeakObjectPtr<UBlueprint>& Item : Pending)
				{
					UBlueprint* BP = Item.Get();
					if (!BP || BP->IsUpToDate()) continue;
					FKismetEditorUtilities::CompileBlueprint(BP, EBlueprintCompileOptions::SkipGarbageCollection);
					if (Item.IsValid() && !BP->IsUpToDate() && BP->Status != BS_Unknown)
						Errors.AddUnique(BP);
				}
				return MakeValue(!Policy.RecordCompilationFailures(Request.GetValue(), Errors));
			}
		};
		FAuthorizer Authorizer{*this};

		bool HandleOutOfDateAssets_Internal(const FRequestPlaySessionParams& Request, TArray<UObject*>&) const override
		{
			return !RecordCompilationFailures(Request, {});
		}
#endif

		bool RecordCompilationFailures(const FRequestPlaySessionParams& Request,
			const TArray<UBlueprint*>& ErroredBlueprints) const
		{
			if (Request.EditorPlaySettings != Settings.Get()) return false;
			TArray<UBlueprint*> Failures = ErroredBlueprints;
			TMap<const UBlueprint*, FString> ResidentPaths;
			// Native PIE scans loaded Blueprints. An earlier manual "Play anyway"
			// suppresses its warning, but must not silently permit UAI to run errors.
			for (TObjectIterator<UBlueprint> It; It; ++It)
			{
				UBlueprint* Blueprint = *It;
				if (IsValid(Blueprint) && Blueprint->Status == BS_Error) Failures.AddUnique(Blueprint);
				// The native existing-error branch also reports garbage objects. They
				// can still be resident, so preserve their identity before filtering
				// operations that require a valid authoring target. Never dereference
				// a raw error pointer that is no longer in the live object iterator.
				if (Failures.Contains(Blueprint)) ResidentPaths.Add(Blueprint, Blueprint->GetPathName());
			}
			if (Failures.IsEmpty()) return false;
			Diagnostic = Contract::FDiagnostic::Failure(TEXT("pie_blueprint_compile_failed"),
				TEXT("PIE was automatically cancelled because Blueprint compilation failed."), TEXT("compile"));
			Diagnostic.SourceKind = TEXT("native_result");
			Diagnostic.PropertyPath = TEXT("blueprints");
			TArray<TSharedPtr<FJsonValue>> Paths;
			for (UBlueprint* Blueprint : Failures)
			{
				const FString* Path = ResidentPaths.Find(Blueprint);
				if (!Path)
				{
					auto Missing = Contract::FDiagnostic::Failure(TEXT("blueprint_compile_error_identity_unavailable"),
						TEXT("Native PIE reported a Blueprint error whose object was no longer resident when cancellation was handled."), TEXT("compile"));
					Missing.SourceKind = TEXT("native_result");
					Diagnostic.Diagnostics.Add(MoveTemp(Missing));
					continue;
				}
				Paths.Add(MakeShared<FJsonValueString>(*Path));
				auto Failure = UeAgentAuthoringDiagnostics::MakeCompileFailure(
					TEXT("blueprint_compile_failed"), *Path, TArray<TSharedPtr<FJsonValue>>());
				Failure.PublicMessage = TEXT("Blueprint has unresolved native compiler errors; PIE was cancelled.");
				if (!IsValid(Blueprint))
				{
					Failure.PublicMessage = TEXT("Native PIE reported compilation errors on a resident Blueprint that is no longer valid; its identity was preserved.");
					Failure.PropertyPath = TEXT("native_object_valid");
					Failure.ActualValuePresent = true;
					Failure.ActualValue = MakeShared<FJsonValueBoolean>(false);
					Diagnostic.Diagnostics.Add(MoveTemp(Failure));
					continue;
				}
				ContentGraphRead::FUeAgentContentGraphCapture Capture;
				Capture.Owner = Blueprint;
				ContentGraphRead::FUeAgentContentGraphReadProductionEnvironment Environment;
				Contract::FDiagnostic CaptureError;
				if (Environment.TryCaptureDiagnostics(Capture, CaptureError))
				{
					for (const auto& Row : Capture.Diagnostics)
					{
						if (Row.Severity != TEXT("error")) continue;
						auto Item = Contract::FDiagnostic::Failure(Row.Code, Row.Message, TEXT("compile"));
						Item.TargetPath = *Path;
						Item.SubjectId = Row.OwnerId;
						Item.SourceKind = TEXT("native_result");
						Failure.Diagnostics.Add(MoveTemp(Item));
					}
				}
				else Failure.Append(CaptureError);
				Diagnostic.Diagnostics.Add(MoveTemp(Failure));
			}
			Diagnostic.ActualValuePresent = true;
			Diagnostic.ActualValue = MakeShared<FJsonValueArray>(MoveTemp(Paths));
			// Only record a decision here. UnrealEd owns EndPIE/navigation/CancelPIE.
			return true;
		}
	};

	FPieLaunchPolicy::FPieLaunchPolicy() : Impl(MakeUnique<FImpl>()) {}
	FPieLaunchPolicy::~FPieLaunchPolicy()
	{
		// Native sessions can be released by the operation worker after Join.
		FImpl* Owned = Impl.Release();
		if (IsInGameThread()) delete Owned;
		else AsyncTask(ENamedThreads::GameThread, [Owned]() { delete Owned; });
	}

	bool FPieLaunchPolicy::RequestPlaySession(FRequestPlaySessionParams& Params, FCompletion Completion,
		Contract::FDiagnostic& Error, FIntPoint ViewportSize, bool bAudio)
	{
		check(IsInGameThread());
		Impl->Disarm();
		if (!GUnrealEd)
		{
			Error = Contract::FDiagnostic::Failure(TEXT("pie_editor_unavailable"),
				TEXT("The native editor is unavailable to queue PIE."), TEXT("pie_launch"));
			return false;
		}
		Impl->Settings.Reset(DuplicateObject<ULevelEditorPlaySettings>(Params.EditorPlaySettings
			? Params.EditorPlaySettings.Get() : GetMutableDefault<ULevelEditorPlaySettings>(), GetTransientPackage()));
		if (!Impl->Settings.IsValid())
		{
			Error = Contract::FDiagnostic::Failure(TEXT("pie_play_settings_create_failed"),
				TEXT("The PIE launch could not create request-local play settings."), TEXT("pie_launch"));
			return false;
		}
		Impl->Settings->AutoRecompileBlueprints = true;
		if (!Impl->CreateSurface(Params, ViewportSize, bAudio, Error)) return false;
		Params.EditorPlaySettings = Impl->Settings.Get();
		Impl->Completion = MoveTemp(Completion);
		Impl->Diagnostic.Reset();
		IModularFeatures::Get().RegisterModularFeature(FImpl::GetModularFeatureName(), Impl.Get());
		#if !UAI_HAS_COMPILE_POLICY
		IModularFeatures::Get().RegisterModularFeature(IPIEAuthorizer::GetModularFeatureName(), &Impl->Authorizer);
#endif
		Impl->bRegistered = true;
		Impl->CancelHandle = FEditorDelegates::CancelPIE.AddRaw(Impl.Get(), &FImpl::Complete, false);
		Impl->StartedHandle = FEditorDelegates::PostPIEStarted.AddLambda([State = Impl.Get()](bool) { State->Complete(true); });
		GUnrealEd->RequestPlaySession(Params);
		// RequestPlaySession duplicates the supplied settings. Bind the actual
		// native request now, before the queued request can run on the next tick.
		const auto Queued = GUnrealEd->GetPlaySessionRequest();
		if (!Queued.IsSet())
		{
			Impl->Disarm();
			Impl->ReleaseSurface();
			Error = Contract::FDiagnostic::Failure(TEXT("pie_request_not_queued"),
				TEXT("The native editor did not retain the requested PIE launch."), TEXT("pie_launch"));
			return false;
		}
		Impl->Settings.Reset(Queued->EditorPlaySettings.Get());
		return true;
	}

	bool FPieLaunchPolicy::ReleaseSurface(Contract::FDiagnostic& Error)
	{
		Impl->ReleaseSurface();
		Error = Impl->PreferenceFailure;
		return Error.IsEmpty();
	}

	void FPieLaunchPolicy::Disarm() { Impl->Disarm(); }
}
