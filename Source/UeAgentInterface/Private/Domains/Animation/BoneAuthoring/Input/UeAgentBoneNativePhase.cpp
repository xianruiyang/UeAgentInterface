#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Async/Async.h"
#include "HAL/Event.h"
#include "Async/TaskGraphInterfaces.h"
#include "Misc/CoreDelegates.h"
#include "HAL/PlatformProcess.h"
#include "Utilities/UeAgentEditorCPUThrottleScope.h"
namespace UE::UAI::BoneAuthoring::Input
{
namespace
{
thread_local FNativePhase *Current = nullptr;
}
FNativeJob::FNativeJob() = default;
FNativeJob::~FNativeJob() = default;

TSharedRef<FNativeJob> FNativeJob::Begin()
{
	check(IsInGameThread());
	auto Job = MakeShared<FNativeJob>();
	Job->EditorTicks = MakeUnique<EditorRuntime::FScopedCPUThrottleExemption>();
	TWeakPtr<FNativeJob> Weak = Job;
	Job->PreExit = FCoreDelegates::OnEnginePreExit.AddLambda([Weak] {
		if (auto Active = Weak.Pin())
		{
			Active->Stop.Store(true);
			// An existing capture can already have released its public handle while its player cleanup is queued.
			while (!Active->Finished)
			{
				FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);
				FPlatformProcess::SleepNoStats(.001f);
			}
		}
	});
	return Job;
}
void FNativeJob::Finish()
{
	check(IsInGameThread());
	Finished = true;
	FCoreDelegates::OnEnginePreExit.Remove(PreExit);
	EditorTicks.Reset();
}
FNativePhase::FNativePhase(AssetEdit::FDraftBindings *B, AssetEdit::FDeferredDraftApply *R, TFunction<bool()> C)
    : Bindings(B), Request(R), IsCancelled(MoveTemp(C)), Previous(Current)
{
	Began=FPlatformTime::Seconds();
	Current = this;
}
FNativePhase::~FNativePhase()
{
	Current = Previous;
}
bool FNativePhase::Cancelled()
{
	return Current && Current->IsCancelled && Current->IsCancelled();
}
TFunction<bool()> FNativePhase::StopPredicate()
{
	return Current ? Current->IsCancelled : TFunction<bool()>();
}
void FNativePhase::Progress(const TCHAR* Phase,double Advanced,double Total,int64 Attempts,int64 Steps)
{
	if (Current && Current->Request) Current->Request->Progress(Phase,Advanced,Total,Attempts,Steps);
}
void FNativePhase::Observe(UObject *Object)
{
	if (auto *R = AssetEdit::FDeferredDraftApply::Current())
		R->Observe(Object);
}
void FNativePhase::Report(const TCHAR* Operation) const
{
	const double Wall=(FPlatformTime::Seconds()-Began)*1000.;
	UE_LOG(LogTemp,Display,TEXT("Bone %s worker native phases=%d total_ms=%.3f longest_ms=%.3f queue_ms=%.3f wake_ms=%.3f outside_native_wait_ms=%.3f worker_wall_ms=%.3f"),
		Operation,Calls,NativeMs,LongestMs,QueuedMs,FMath::Max(0.,WaitMs-QueuedMs-NativeMs),FMath::Max(0.,Wall-WaitMs),Wall);
}
bool FNativePhase::Native(TFunctionRef<bool()> Function, bool Cleanup)
{
	if (IsInGameThread())
		return Function();
	auto *Context = Current;
	check(Context);
	// Only the worker waits. The editor returns to its event loop between native samples.
	FEvent *Done = FPlatformProcess::GetSynchEventFromPool(true);
	bool Result = false;
	const double Queued=FPlatformTime::Seconds();
	AsyncTask(ENamedThreads::GameThread, [&Function, &Result, Context, Done, Cleanup, Queued] {
		AssetEdit::FDraftBindings::FScope Scope(Context->Bindings);
		const double Start = FPlatformTime::Seconds();
		Context->QueuedMs+=(Start-Queued)*1000.;
		if (Cleanup || ((!Context->IsCancelled || !Context->IsCancelled()) &&
		                (!Context->Request || !Context->Request->InputChanged())))
		{
			if (Context->Request)
			{
				AssetEdit::FDeferredDraftApply::FScope Request(*Context->Request);
				Result = Function();
			}
			else
				Result = Function();
		}
		const double Ms = (FPlatformTime::Seconds() - Start) * 1000.;
		Context->NativeMs += Ms;
		Context->LongestMs = FMath::Max(Context->LongestMs, Ms);
		++Context->Calls;
		Done->Trigger();
	});
	Done->Wait();
	Context->WaitMs+=(FPlatformTime::Seconds()-Queued)*1000.;
	FPlatformProcess::ReturnSynchEventToPool(Done);
	return Result;
}
} // namespace UE::UAI::BoneAuthoring::Input
