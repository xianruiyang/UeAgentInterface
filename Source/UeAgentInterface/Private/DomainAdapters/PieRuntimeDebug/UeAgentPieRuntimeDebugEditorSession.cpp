// Copyright Epic Games, Inc. All Rights Reserved.

#include "DomainAdapters/PieRuntimeDebug/UeAgentPieRuntimeDebugEditorSession.h"

#include "Core/Contract/UeAgentDiagnostic.h"
#include "DomainAdapters/PieRuntimeDebug/UeAgentPieRuntimeDiagnostics.h"
#include "DomainAdapters/EditorSessionOperation/UeAgentEditorSessionOperationContract.h"
#include "DomainAdapters/EditorSessionOperation/UeAgentPieLaunchPolicy.h"

#include "Async/Async.h"
#include "Containers/Ticker.h"
#include "Dom/JsonObject.h"
#include "Editor.h"
#include "Editor/UnrealEdEngine.h"
#include "Engine/Engine.h"
#include "Engine/GameInstance.h"
#include "Engine/GameViewportClient.h"
#include "Engine/World.h"
#include "Misc/ScopeLock.h"
#include "PlayInEditorDataTypes.h"
#include "Slate/SceneViewport.h"
#include "UnrealEdGlobals.h"
#include "UObject/UObjectGlobals.h"
#include "Utilities/UeAgentEditorCPUThrottleScope.h"

namespace UE::UAI::DomainAdapters::PieRuntimeDebug
{
	using namespace ContextResource;
	using namespace EditorSessionOperation;
	using namespace ExecutionMutation;
	using namespace StateSemantic;
	using namespace PieDiagnostics;

	namespace
	{
		const TCHAR* DebugPolicyId =
			TEXT("policy:runtime-session:pie-debug/v2");
		const TCHAR* SubjectPrefix = TEXT("runtime-subject:pie:");
		const FIntPoint DefaultPieViewportSize(1280, 720);

		bool Fail(UE::UAI::Contract::FDiagnostic& OutError, UE::UAI::Contract::FDiagnostic Diagnostic, const FString& Subject = FString())
        {
            OutError = MoveTemp(Diagnostic);
            if (OutError.SubjectId.IsEmpty()) OutError.SubjectId = Subject;
            return false;
        }


		bool TryReadRequest(
			const FUeAgentEditorSessionOperationTypedRequest& Request,
			int32& OutPieInstance,
			int32& OutLocalPlayerIndex,
			FIntPoint& OutViewportSize, FPieSessionOptions& OutOptions,
			FExecutionMutationError& OutError)
		{
			if (Request.GetFamily()
					!= EUeAgentEditorSessionOperationFamily::RuntimePreview
				|| Request.GetPolicyId() != DebugPolicyId
				|| !Request.GetSubjectRef().StartsWith(SubjectPrefix))
			{
				if (Request.GetFamily() != EUeAgentEditorSessionOperationFamily::RuntimePreview)
				{
					const auto* Family = FindEditorSessionOperationFamilyContract(Request.GetFamily());
					const TSharedPtr<FJsonValue> Actual = Family
						? TSharedPtr<FJsonValue>(MakeShared<FJsonValueString>(Family->GetFamilyId()))
						: Facts({ { TEXT("enum_value"), Number(static_cast<int32>(Request.GetFamily())) } });
					return Fail(OutError, Input(TEXT("pie_runtime_editor_session_request_invalid"), TEXT("PIE debugging requires the runtime_preview editor session family."),
						TEXT("execution"), TEXT("/family_id"), Actual, MakeShared<FJsonValueString>(TEXT("runtime_preview"))));
				}
				if (Request.GetPolicyId() != DebugPolicyId)
					return Fail(OutError, Input(TEXT("pie_runtime_editor_session_request_invalid"), TEXT("The editor session policy does not match the PIE debug policy."),
						TEXT("execution"), TEXT("/policy_id"), MakeShared<FJsonValueString>(Request.GetPolicyId()), MakeShared<FJsonValueString>(DebugPolicyId)));
				return Fail(OutError, Input(TEXT("pie_runtime_editor_session_request_invalid"), TEXT("The PIE subject reference has an unsupported prefix."),
					TEXT("execution"), TEXT("/subject_ref"), MakeShared<FJsonValueString>(Request.GetSubjectRef()), MakeShared<FJsonValueString>(TEXT("runtime-subject:pie:<nonnegative instance>"))));
			}

			const FString InstanceText = Request.GetSubjectRef().RightChop(
				FCString::Strlen(SubjectPrefix));
			if (InstanceText.IsEmpty()
				|| !LexTryParseString(OutPieInstance, *InstanceText)
				|| OutPieInstance < 0)
			{
				return Fail(OutError, Input(TEXT("pie_runtime_instance_invalid"), TEXT("The PIE subject reference must contain a nonnegative integer instance."),
					TEXT("execution"), TEXT("/subject_ref"), MakeShared<FJsonValueString>(Request.GetSubjectRef()), MakeShared<FJsonValueString>(TEXT("runtime-subject:pie:<nonnegative int32>"))));
			}

			const FUeAgentCanonicalValue& Parameters = Request.GetParameters().Get();
			if (Parameters.GetKind() != EUeAgentValueKind::Object)
			{
				return Fail(OutError, Input(TEXT("pie_runtime_editor_parameters_invalid"), TEXT("PIE editor session parameters must be an object."),
					TEXT("execution"), TEXT("/parameters"), CanonicalValueFact(Parameters), MakeShared<FJsonValueString>(TEXT("object"))));
			}
			OutLocalPlayerIndex = 0;
			OutViewportSize = DefaultPieViewportSize;
			TSet<FString> SeenParameters;
			for (const TPair<FString, FUeAgentCanonicalValueRef>& Item
				: Parameters.GetObjectItems())
			{
				const FString Token = Item.Key.Replace(TEXT("~"), TEXT("~0")).Replace(TEXT("/"), TEXT("~1"));
				const FString Pointer = TEXT("/parameters/") + Token;
				const bool bPlayerIndex = Item.Key == TEXT("local_player_index");
				const bool bWidth = Item.Key == TEXT("viewport_width");
				const bool bHeight = Item.Key == TEXT("viewport_height");
				if (SeenParameters.Contains(Item.Key))
					return Fail(OutError, Input(TEXT("pie_runtime_editor_parameters_invalid"), TEXT("The PIE editor session parameter is specified more than once."),
						TEXT("execution"), Pointer, Number(2), Number(1)));
				SeenParameters.Add(Item.Key);
				if (Item.Key == TEXT("snapshot"))
				{
					if (Item.Value->GetKind() != EUeAgentValueKind::String || !TryParsePieSnapshotScope(Item.Value->GetText(), OutOptions.Scope))
						return Fail(OutError, Input(TEXT("pie_snapshot_invalid"), TEXT("Unknown PIE snapshot scope."),
							TEXT("execution"), Pointer, CanonicalValueFact(Item.Value.Get()), MakeShared<FJsonValueString>(TEXT("player, cameras, references, world"))));
					continue;
				}
				if (Item.Key == TEXT("audio"))
				{
					if (Item.Value->GetKind() != EUeAgentValueKind::Boolean)
						return Fail(OutError, Input(TEXT("pie_audio_invalid"), TEXT("Use a boolean to opt in to isolated game audio."),
							TEXT("execution"), Pointer, CanonicalValueFact(Item.Value.Get()), MakeShared<FJsonValueString>(TEXT("boolean"))));
					OutOptions.bAudio = Item.Value->GetBoolean();
					continue;
				}
				if (!bPlayerIndex && !bWidth && !bHeight)
					return Fail(OutError, Input(TEXT("pie_runtime_editor_parameters_invalid"), TEXT("The PIE editor session does not support this parameter."),
						TEXT("execution"), Pointer, MakeShared<FJsonValueString>(Item.Key), MakeShared<FJsonValueString>(TEXT("local_player_index, viewport_width, viewport_height, snapshot, audio"))));
				int32 Value = 0;
				if (Item.Value->GetKind() != EUeAgentValueKind::Integer
					|| !LexTryParseString(Value, *Item.Value->GetLexeme())
					|| (bPlayerIndex ? Value != 0 : Value <= 0))
					return Fail(OutError, Input(TEXT("pie_runtime_editor_parameters_invalid"),
						bPlayerIndex ? TEXT("The PIE debug session requires local_player_index to be the integer zero.")
							: TEXT("A PIE viewport dimension must be a positive int32 pixel count."),
						TEXT("execution"), Pointer, CanonicalValueFact(Item.Value.Get()),
						bPlayerIndex ? Number(0) : Facts({{TEXT("minimum"), Number(1)}, {TEXT("maximum"), Number(MAX_int32)}})));
				if (bPlayerIndex) OutLocalPlayerIndex = Value;
				else if (bWidth) OutViewportSize.X = Value;
				else OutViewportSize.Y = Value;
			}
			return true;
		}

		bool IsActivationPendingError(
			const UE::UAI::Contract::FDiagnostic& Error,
			int32 PieInstance)
		{
			if (Error.Code == TEXT("pie_runtime_instance_not_found"))
			{
				if (!GEngine)
				{
					return true;
				}
				for (const FWorldContext& Context : GEngine->GetWorldContexts())
				{
					if (Context.WorldType == EWorldType::PIE && Context.World())
					{
						return false;
					}
				}
				return true;
			}
			if (Error.Code == TEXT("pie_runtime_game_instance_missing")
				|| Error.Code == TEXT("pie_runtime_player_controller_missing"))
			{
				return true;
			}
			if (Error.Code != TEXT("pie_runtime_requires_exactly_one_local_player"))
			{
				return false;
			}
			UEditorEngine* EditorEngine = Cast<UEditorEngine>(GEditor);
			FWorldContext* Context = EditorEngine
				? EditorEngine->GetPIEWorldContext(PieInstance)
				: nullptr;
			UGameInstance* GameInstance = Context && Context->World()
				? Context->World()->GetGameInstance()
				: nullptr;
			return GameInstance && GameInstance->GetLocalPlayers().IsEmpty();
		}

		enum class EDebugEditorSessionState : uint8
		{
			Scheduled,
			Launching,
			Active,
			Stopping,
			ExitedSuccess,
			ExitedFailure,
		};

		const TCHAR* StateName(EDebugEditorSessionState State)
		{
			switch (State)
			{
			case EDebugEditorSessionState::Scheduled: return TEXT("scheduled");
			case EDebugEditorSessionState::Launching: return TEXT("launching");
			case EDebugEditorSessionState::Active: return TEXT("active");
			case EDebugEditorSessionState::Stopping: return TEXT("stopping");
			case EDebugEditorSessionState::ExitedSuccess: return TEXT("exited_success");
			case EDebugEditorSessionState::ExitedFailure: return TEXT("exited_failure");
			}
			return TEXT("unknown");
		}

		class FPieRuntimeDebugEditorSession final
			: public IUeAgentEditorSessionNativeSession
			, public TSharedFromThis<
				FPieRuntimeDebugEditorSession,
				ESPMode::ThreadSafe>
		{
		public:
			FPieRuntimeDebugEditorSession(
				int32 InPieInstance,
				int32 InLocalPlayerIndex,
				FIntPoint InViewportSize, FPieSessionOptions InOptions,
				TSharedRef<FUeAgentPieRuntimeDebugRegistry, ESPMode::ThreadSafe>
					InRegistry)
				: PieInstance(InPieInstance)
				, LocalPlayerIndex(InLocalPlayerIndex)
				, ViewportSize(InViewportSize)
				, Options(InOptions)
				, Registry(MoveTemp(InRegistry))
			{
			}

			~FPieRuntimeDebugEditorSession() override
			{
				FTSTicker::FDelegateHandle LocalLifecycleTicker;
				FTSTicker::FDelegateHandle LocalStopTicker;
				{
					FScopeLock Lock(&Mutex);
					LocalLifecycleTicker = LifecycleTicker;
					LocalStopTicker = StopTicker;
					LifecycleTicker.Reset();
					StopTicker.Reset();
				}
				if (LocalLifecycleTicker.IsValid())
				{
					FTSTicker::GetCoreTicker().RemoveTicker(LocalLifecycleTicker);
				}
				if (LocalStopTicker.IsValid())
				{
					FTSTicker::GetCoreTicker().RemoveTicker(LocalStopTicker);
				}
			}

			bool Start(
				const FLongRunningOperationRequest& OperationRequest,
				const FUeAgentCancellationToken& Cancellation,
				FString& OutNativeResourceId,
				FExecutionMutationError& OutError) override
			{
				FScopeLock Lock(&Mutex);
				if (bStarted)
				{
					return Fail(OutError, Native(TEXT("pie_runtime_editor_session_already_started"), TEXT("The PIE editor session has already started."), TEXT("execution"), TEXT("started"), MakeShared<FJsonValueBoolean>(true), MakeShared<FJsonValueBoolean>(false)));
				}
				if (Cancellation.IsCancelled())
				{
					return Fail(OutError, Native(TEXT("pie_runtime_editor_session_cancelled_before_start"), TEXT("The PIE editor session was cancelled before it could start."), TEXT("execution"), TEXT("cancelled"), MakeShared<FJsonValueBoolean>(true), MakeShared<FJsonValueBoolean>(false)));
				}
				bStarted = true;
				CancellationToken = MakeUnique<FUeAgentCancellationToken>(Cancellation);
				NativeResourceId = TEXT("pie-runtime-editor-native:")
					+ OperationRequest.GetOperationId();
				OutNativeResourceId = NativeResourceId;
				const TSharedRef<FPieRuntimeDebugEditorSession, ESPMode::ThreadSafe>
					Self = StaticCastSharedRef<FPieRuntimeDebugEditorSession>(AsShared());
				AsyncTask(ENamedThreads::GameThread, [Self]() { Self->LaunchOnGameThread(); });
				return true;
			}

			bool Observe(
				FUeAgentEditorSessionNativeObservation& OutObservation,
				FExecutionMutationError& OutError) override
			{
				EDebugEditorSessionState ObservedState;
				UE::UAI::Contract::FDiagnostic ObservedDiagnostic;
				FString ObservedSessionRef;
				{
					FScopeLock Lock(&Mutex);
					if (!bStarted)
					{
						return Fail(OutError, Native(TEXT("pie_runtime_editor_session_not_started"), TEXT("The PIE editor session has not started."), TEXT("execution"), TEXT("started"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true)));
					}
					ObservedState = State;
					ObservedDiagnostic = StateDiagnostic;
					ObservedSessionRef = SessionRef;
				}

				FUeAgentPieRuntimeDebugCachedSnapshot CurrentSnapshot;
				if (ObservedState == EDebugEditorSessionState::Active)
				{
					UE::UAI::Contract::FDiagnostic SnapshotError;
					if (!Registry->TryGetCachedSnapshot(
							ObservedSessionRef, CurrentSnapshot, SnapshotError))
					{
						return Fail(OutError, MoveTemp(SnapshotError));
					}
				}

				ELongRunningWorkState WorkState = ELongRunningWorkState::Running;
				FString Phase = TEXT("scheduled");
				if (ObservedState == EDebugEditorSessionState::Launching)
				{
					Phase = TEXT("launching");
				}
				else if (ObservedState == EDebugEditorSessionState::Active)
				{
					Phase = TEXT("active");
				}
				else if (ObservedState == EDebugEditorSessionState::Stopping)
				{
					Phase = TEXT("stopping");
				}
				else if (ObservedState == EDebugEditorSessionState::ExitedSuccess)
				{
					WorkState = ELongRunningWorkState::ExitedSuccess;
					Phase = TEXT("exited");
				}
				else if (ObservedState == EDebugEditorSessionState::ExitedFailure)
				{
					WorkState = ELongRunningWorkState::ExitedFailure;
					Phase = TEXT("failed");
				}
				TSharedPtr<FJsonObject> Details;
				if (ObservedState == EDebugEditorSessionState::Active)
				{
					Details = MakeShared<FJsonObject>();
					Details->SetNumberField(
						TEXT("pause_epoch"), CurrentSnapshot.PauseEpoch);
					Details->SetNumberField(
						TEXT("workspace_revision"), CurrentSnapshot.WorkspaceRevision);
					Details->SetStringField(
						TEXT("workspace_path"), CurrentSnapshot.WorkspacePath);
					Details->SetNumberField(
						TEXT("pie_instance"), CurrentSnapshot.PieInstance);
					Details->SetNumberField(
						TEXT("local_player_index"), CurrentSnapshot.LocalPlayerIndex);
				}
				OutObservation = FUeAgentEditorSessionNativeObservation(
					WorkState,
					MoveTemp(Phase),
					MoveTemp(ObservedDiagnostic),
					MoveTemp(ObservedSessionRef),
					MoveTemp(Details));
				return true;
			}

			bool RequestStop(
				const FString& Reason,
				FExecutionMutationError& OutError) override
			{
				{
					FScopeLock Lock(&Mutex);
					if (!bStarted)
					{
						return Fail(OutError, Native(TEXT("pie_runtime_editor_session_not_started"), TEXT("The PIE editor session has not started."), TEXT("execution"), TEXT("started"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true)));
					}
					if (State == EDebugEditorSessionState::ExitedSuccess
						|| State == EDebugEditorSessionState::ExitedFailure
						|| bStopRequested)
					{
						return true;
					}
					bStopRequested = true;
				}
				const TSharedRef<FPieRuntimeDebugEditorSession, ESPMode::ThreadSafe>
					Self = StaticCastSharedRef<FPieRuntimeDebugEditorSession>(AsShared());
				AsyncTask(
					ENamedThreads::GameThread,
					[Self]() { Self->BeginStopOnGameThread(true, UE::UAI::Contract::FDiagnostic()); });
				return true;
			}

			bool Join(FExecutionMutationError& OutError) override
			{
				FScopeLock Lock(&Mutex);
				return State == EDebugEditorSessionState::ExitedSuccess
					|| State == EDebugEditorSessionState::ExitedFailure
					? true
					: Fail(OutError, Native(TEXT("pie_runtime_editor_session_join_before_exit"), TEXT("The PIE editor session must reach a terminal state before joining."),
						TEXT("execution"), TEXT("state"), MakeShared<FJsonValueString>(StateName(State)), MakeShared<FJsonValueString>(TEXT("exited_success or exited_failure"))));
			}

			bool Release(FExecutionMutationError& OutError) override
			{
				FScopeLock Lock(&Mutex);
				bReleased = true;
				return true;
			}

		private:
			void LaunchOnGameThread()
			{
				check(IsInGameThread());
				{
					FScopeLock Lock(&Mutex);
					if (bStopRequested)
					{
						// The already queued stop task owns cleanup.
						return;
					}
					if (!GUnrealEd || !GEditor || GEditor->PlayWorld
						|| GUnrealEd->GetPlaySessionRequest().IsSet())
					{
						State = EDebugEditorSessionState::ExitedFailure;
						const bool bEditorAvailable = GUnrealEd && GEditor;
						const TCHAR* Field = !bEditorAvailable ? TEXT("editor_available")
							: GEditor->PlayWorld ? TEXT("play_world_active") : TEXT("play_session_pending");
						StateDiagnostic = Native(TEXT("pie_runtime_editor_launch_unavailable"), TEXT("PIE cannot launch without an available editor and no active or pending play session."),
							TEXT("pie_session"), Field, MakeShared<FJsonValueBoolean>(bEditorAvailable), MakeShared<FJsonValueBoolean>(!bEditorAvailable));
						return;
					}
					State = EDebugEditorSessionState::Launching;
				}

				// Do not charge the background editor's long idle tick to the
				// opening gameplay frame. Drop the exemption while awaiting input.
				TransitionTicks = MakeShared<EditorRuntime::FScopedCPUThrottleExemption>();
				FRequestPlaySessionParams Params;
				Params.SessionDestination = EPlaySessionDestinationType::InProcess;
				Params.WorldType = EPlaySessionWorldType::PlayInEditor;
				const TWeakPtr<FPieRuntimeDebugEditorSession, ESPMode::ThreadSafe>
					WeakSelf = AsShared();
				UE::UAI::Contract::FDiagnostic LaunchError;
				if (!LaunchPolicy.RequestPlaySession(Params, [WeakSelf](bool bStarted, const UE::UAI::Contract::FDiagnostic& Error) {
					if (!bStarted)
						if (const auto Self = WeakSelf.Pin()) Self->BeginStopOnGameThread(false, Error);
				}, LaunchError, ViewportSize, Options.bAudio))
				{
					BeginStopOnGameThread(false, MoveTemp(LaunchError));
					return;
				}

				const FTSTicker::FDelegateHandle Handle =
					FTSTicker::GetCoreTicker().AddTicker(
						FTickerDelegate::CreateLambda(
							[WeakSelf](float)
							{
								const TSharedPtr<
									FPieRuntimeDebugEditorSession,
									ESPMode::ThreadSafe> Self = WeakSelf.Pin();
								return Self.IsValid()
									? Self->TickLifecycleOnGameThread()
									: false;
							}),
						0.0f);
				if (!Handle.IsValid())
				{
					{
						FScopeLock Lock(&Mutex);
						State = EDebugEditorSessionState::ExitedFailure;
						StateDiagnostic =
							Native(TEXT("pie_runtime_editor_launch_poll_schedule_failed"), TEXT("The PIE session lifecycle ticker could not be registered."), TEXT("pie_session"), TEXT("lifecycle_ticker_registered"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true));
					}
					if (GEditor && GEditor->PlayWorld) GUnrealEd->RequestEndPlayMap();
					else if (GUnrealEd->GetPlaySessionRequest().IsSet()) GUnrealEd->CancelRequestPlaySession();
					return;
				}
				{
					FScopeLock Lock(&Mutex);
					LifecycleTicker = Handle;
				}
			}

			bool TickLifecycleOnGameThread()
			{
				check(IsInGameThread());
				bool bLocalStopRequested = false;
				bool bCancelled = false;
				EDebugEditorSessionState LocalState;
				{
					FScopeLock Lock(&Mutex);
					bLocalStopRequested = bStopRequested;
					bCancelled = CancellationToken.IsValid()
						&& CancellationToken->IsCancelled();
					LocalState = State;
				}
				if (LocalState == EDebugEditorSessionState::Stopping
					|| LocalState == EDebugEditorSessionState::ExitedFailure
					|| LocalState == EDebugEditorSessionState::ExitedSuccess) return false;
				if (bLocalStopRequested || bCancelled)
				{
					BeginStopOnGameThread(true, UE::UAI::Contract::FDiagnostic());
					return false;
				}

				if (LocalState == EDebugEditorSessionState::Active)
				{
					if (!ActiveWorld.IsValid())
					{
						BeginStopOnGameThread(false, Native(TEXT("pie_runtime_editor_world_lost"), TEXT("The active PIE session lost its world."), TEXT("pie_session"), TEXT("world_available"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true)));
						return false;
					}
					return true;
				}

				// Hidden windows do not receive the normal visible Slate layout pass.
				// Initialize their native viewport before publishing the paused workspace.
				if (GEditor)
				{
					if (FWorldContext* Context = GEditor->GetPIEWorldContext(PieInstance))
					{
						UGameViewportClient* Client = Context->World()
							? Context->World()->GetGameViewport() : nullptr;
						FSceneViewport* Viewport = Client ? Client->GetGameViewport() : nullptr;
						if (Viewport && Viewport->GetSizeXY() != ViewportSize)
						{
							Viewport->SetViewportSize(ViewportSize.X, ViewportSize.Y);
							if (Viewport->GetSizeXY() != ViewportSize)
							{
								const FIntPoint Actual = Viewport->GetSizeXY();
								BeginStopOnGameThread(false, Native(TEXT("pie_runtime_viewport_size_mismatch"),
									TEXT("The native PIE viewport did not accept the requested pixel dimensions."),
									TEXT("pie_session"), TEXT("viewport_size"),
									Facts({{TEXT("width"), Number(Actual.X)}, {TEXT("height"), Number(Actual.Y)}}),
									Facts({{TEXT("width"), Number(ViewportSize.X)}, {TEXT("height"), Number(ViewportSize.Y)}})));
								return false;
							}
						}
					}
				}
				FUeAgentPieRuntimeDebugSnapshot ActivatedSnapshot;
				UE::UAI::Contract::FDiagnostic ActivationError;
				if (Registry->TryActivate(
						PieInstance,
						LocalPlayerIndex,
						ActivatedSnapshot,
						ActivationError, Options))
				{
					FScopeLock Lock(&Mutex);
					EditorRuntime::FScopedCPUThrottleExemption::BridgeTicks(MoveTemp(TransitionTicks));
					ActiveWorld = ActivatedSnapshot.World;
					SessionRef = MoveTemp(ActivatedSnapshot.SessionRef);
					State = EDebugEditorSessionState::Active;
					return true;
				}
				if (IsActivationPendingError(ActivationError, PieInstance))
				{
					return true;
				}
				BeginStopOnGameThread(false, MoveTemp(ActivationError));
				return false;
			}

			void BeginStopOnGameThread(bool bRequestedSuccess, UE::UAI::Contract::FDiagnostic FailureDiagnostic)
			{
				check(IsInGameThread());
				LaunchPolicy.Disarm();
				FString ActiveSessionRef;
				{
					FScopeLock Lock(&Mutex);
					if (State == EDebugEditorSessionState::ExitedSuccess
						|| State == EDebugEditorSessionState::ExitedFailure
						|| State == EDebugEditorSessionState::Stopping)
					{
						return;
					}
					State = EDebugEditorSessionState::Stopping;
					bTerminalSuccessRequested = bRequestedSuccess;
					PendingDiagnostic.Append(FailureDiagnostic);
					ActiveSessionRef = SessionRef;
					LifecycleTicker.Reset();
				}

				if (!TransitionTicks) TransitionTicks = MakeShared<EditorRuntime::FScopedCPUThrottleExemption>();
				if (!ActiveSessionRef.IsEmpty())
				{
					UE::UAI::Contract::FDiagnostic RegistryError;
					if (!Registry->TryEndSession(ActiveSessionRef, RegistryError))
					{
						FScopeLock Lock(&Mutex);
						bTerminalSuccessRequested = false;
						bRegistryCleanupPending = true;
						PendingDiagnostic.Append(RegistryError);
					}
				}

				if (!GUnrealEd)
				{
					CompleteStopOnGameThread(false, Native(TEXT("pie_runtime_editor_stop_unavailable"), TEXT("The Unreal Editor is unavailable to stop the PIE session."), TEXT("pie_session"), TEXT("editor_available"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true)));
					return;
				}
				if (GEditor && GEditor->PlayWorld)
				{
					GUnrealEd->RequestEndPlayMap();
				}
				else if (GUnrealEd->GetPlaySessionRequest().IsSet())
				{
					GUnrealEd->CancelRequestPlaySession();
				}

				const TWeakPtr<FPieRuntimeDebugEditorSession, ESPMode::ThreadSafe>
					WeakSelf = AsShared();
				const FTSTicker::FDelegateHandle Handle =
					FTSTicker::GetCoreTicker().AddTicker(
						FTickerDelegate::CreateLambda(
							[WeakSelf](float)
							{
								const TSharedPtr<
									FPieRuntimeDebugEditorSession,
									ESPMode::ThreadSafe> Self = WeakSelf.Pin();
								return Self.IsValid()
									? Self->TickStopOnGameThread()
									: false;
							}),
						0.05f);
				FScopeLock Lock(&Mutex);
				if (!Handle.IsValid())
				{
					State = EDebugEditorSessionState::ExitedFailure;
					StateDiagnostic = PendingDiagnostic;
					StateDiagnostic.Append(Native(TEXT("pie_runtime_editor_stop_poll_schedule_failed"), TEXT("The PIE session stop ticker could not be registered."), TEXT("pie_session"), TEXT("stop_ticker_registered"), MakeShared<FJsonValueBoolean>(false), MakeShared<FJsonValueBoolean>(true)));
				}
				else
				{
					StopTicker = Handle;
				}
			}

			bool TickStopOnGameThread()
			{
				check(IsInGameThread());
				if ((GEditor && GEditor->PlayWorld)
					|| (GUnrealEd && GUnrealEd->GetPlaySessionRequest().IsSet()))
				{
					return true;
				}
				bool bRetryRegistryCleanup = false;
				FString ActiveSessionRef;
				{
					FScopeLock Lock(&Mutex);
					bRetryRegistryCleanup = bRegistryCleanupPending;
					ActiveSessionRef = SessionRef;
				}
				if (bRetryRegistryCleanup && !ActiveSessionRef.IsEmpty())
				{
					UE::UAI::Contract::FDiagnostic RegistryError;
					if (!Registry->TryEndSession(ActiveSessionRef, RegistryError))
					{
						CompleteStopOnGameThread(false, MoveTemp(RegistryError));
						return false;
					}
					FScopeLock Lock(&Mutex);
					bRegistryCleanupPending = false;
				}
				CompleteStopOnGameThread(true, UE::UAI::Contract::FDiagnostic());
				return false;
			}

			void CompleteStopOnGameThread(bool bCleanupSucceeded, UE::UAI::Contract::FDiagnostic CleanupError)
			{
				if (TransitionTicks) EditorRuntime::FScopedCPUThrottleExemption::BridgeTicks(MoveTemp(TransitionTicks));
				UE::UAI::Contract::FDiagnostic PreferenceError;
				if (!LaunchPolicy.ReleaseSurface(PreferenceError))
				{
					bCleanupSucceeded = false;
					CleanupError.Append(PreferenceError);
				}
				FScopeLock Lock(&Mutex);
				StopTicker.Reset();
				const bool bSuccess = bCleanupSucceeded
					&& bTerminalSuccessRequested
					&& PendingDiagnostic.IsEmpty();
				State = bSuccess
					? EDebugEditorSessionState::ExitedSuccess
					: EDebugEditorSessionState::ExitedFailure;
				StateDiagnostic = PendingDiagnostic;
                StateDiagnostic.Append(CleanupError);
				if (!bSuccess && StateDiagnostic.IsEmpty())
				{
					StateDiagnostic = Native(TEXT("pie_runtime_editor_stop_failed"), TEXT("The PIE session stopped without satisfying its requested terminal and cleanup state."),
						TEXT("pie_session"), TEXT("stop"),
						Facts({ { TEXT("cleanup_succeeded"), MakeShared<FJsonValueBoolean>(bCleanupSucceeded) }, { TEXT("terminal_success_requested"), MakeShared<FJsonValueBoolean>(bTerminalSuccessRequested) } }),
						Facts({ { TEXT("cleanup_succeeded"), MakeShared<FJsonValueBoolean>(true) }, { TEXT("terminal_success_requested"), MakeShared<FJsonValueBoolean>(true) } }));
				}
			}

			const int32 PieInstance;
			const int32 LocalPlayerIndex;
			const FIntPoint ViewportSize;
			const FPieSessionOptions Options;
			FPieLaunchPolicy LaunchPolicy;
			TSharedPtr<EditorRuntime::FScopedCPUThrottleExemption> TransitionTicks;
			TSharedRef<FUeAgentPieRuntimeDebugRegistry, ESPMode::ThreadSafe> Registry;
			FCriticalSection Mutex;
			TUniquePtr<FUeAgentCancellationToken> CancellationToken;
			TWeakObjectPtr<UWorld> ActiveWorld;
			FString NativeResourceId;
			FString SessionRef;
			UE::UAI::Contract::FDiagnostic StateDiagnostic;
			UE::UAI::Contract::FDiagnostic PendingDiagnostic;
			FTSTicker::FDelegateHandle LifecycleTicker;
			FTSTicker::FDelegateHandle StopTicker;
			EDebugEditorSessionState State = EDebugEditorSessionState::Scheduled;
			bool bStarted = false;
			bool bStopRequested = false;
			bool bReleased = false;
			bool bTerminalSuccessRequested = false;
			bool bRegistryCleanupPending = false;
		};
	}

	bool TryCreatePieRuntimeDebugEditorSession(
		const FUeAgentEditorSessionOperationTypedRequest& Request,
		TSharedRef<FUeAgentPieRuntimeDebugRegistry, ESPMode::ThreadSafe> Registry,
		TSharedPtr<IUeAgentEditorSessionNativeSession, ESPMode::ThreadSafe>&
			OutSession,
		FExecutionMutationError& OutError)
	{
		OutSession.Reset();
		int32 PieInstance = INDEX_NONE;
		int32 LocalPlayerIndex = INDEX_NONE;
		FIntPoint ViewportSize;
		FPieSessionOptions Options;
		if (!TryReadRequest(
				Request, PieInstance, LocalPlayerIndex, ViewportSize, Options, OutError))
		{
			return false;
		}
		if (IsInGameThread())
			EditorRuntime::FScopedCPUThrottleExemption::BridgeTicks(MakeShared<EditorRuntime::FScopedCPUThrottleExemption>());
		OutSession = MakeShared<FPieRuntimeDebugEditorSession, ESPMode::ThreadSafe>(
			PieInstance, LocalPlayerIndex, ViewportSize, Options, MoveTemp(Registry));
		return true;
	}
}
