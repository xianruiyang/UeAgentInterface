#pragma once
#include "CoreMinimal.h"
#include "UeAgentDraftBindings.h"

namespace UE::UAI::EditorRuntime
{
class FScopedCPUThrottleExemption;
}

namespace UE::UAI::BoneAuthoring::Input
{
/** Keep a running preparation and its native cleanup alive through editor shutdown. */
class FNativeJob : public TSharedFromThis<FNativeJob>
{
  public:
	FNativeJob();
	~FNativeJob();
	static TSharedRef<FNativeJob> Begin();
	void Finish();
	bool Stopping() const
	{
		return Stop.Load();
	}

  private:
	TUniquePtr<EditorRuntime::FScopedCPUThrottleExemption> EditorTicks;
	FDelegateHandle PreExit;
	TAtomic<bool> Stop{false};
	bool Finished = false;
};
/** Worker-side orchestration only. Native observations always execute on the editor thread. */
class FNativePhase
{
  public:
	FNativePhase(AssetEdit::FDraftBindings *Bindings, AssetEdit::FDeferredDraftApply *Request,
	             TFunction<bool()> Cancelled);
	~FNativePhase();
	static bool Native(TFunctionRef<bool()> Function, bool Cleanup = false);
	static bool Cancelled();
	static TFunction<bool()> StopPredicate();
	static void Progress(const TCHAR* Phase,double Advanced=-1.,double Total=0.,int64 Attempts=0,int64 Steps=0);
	static void Observe(UObject *Object);
	int32 Calls = 0;
	double NativeMs = 0., LongestMs = 0., QueuedMs=0., WaitMs=0.;
	void Report(const TCHAR* Operation) const;

  private:
	double Began=0.;
	AssetEdit::FDraftBindings *Bindings;
	AssetEdit::FDeferredDraftApply *Request;
	TFunction<bool()> IsCancelled;
	FNativePhase *Previous;
};
} // namespace UE::UAI::BoneAuthoring::Input
