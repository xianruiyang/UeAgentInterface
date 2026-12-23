#include "Domains/Animation/BoneAuthoring/Output/UeAgentBoneSelectedOutput.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentPhysicalResponse.h"
#include "DomainAdapters/Sequence/UeAgentSequenceAnimation.h"
#include "Domains/Animation/Authoring/UeAgentAnimationAuthoringApplyProvider.h"
#include "Domains/Reflection/Authoring/UeAgentReflectionAuthoringApplyProvider.h"
#include "Utilities/AuthoringWorkspaceApply/UeAgentAuthoringAssetWorkspaceApply.h"
#include "UObject/Package.h"

namespace UE::UAI::BoneAuthoring::Output
{
using namespace AssetEdit;
using UeAgentAuthoringAssetWorkspaceApply::FGroup;

void StageSelected(const UeAgentReflectionAuthoring::FAssetApplyRequest& Request,
	const TMap<FString,TSharedPtr<FJsonObject>>& Bindings)
{
	if (auto* Batch=FSelectedBatch::Get())
		Batch->Writers.Add(Request.AssetPath,[Copy=Request,Bindings](FGroup& Group,FWriteResult& Result) mutable
		{
			UeAgentReflectionAuthoring::FAssetApplyResult Native;
			Copy.Group=&Group;
			Result.DocumentBindings=Bindings;
			if (ApplyAsset(Copy,Native)) return true;
			Result.Issue={Native.Diagnostic.Code,Native.Diagnostic.PublicMessage};
			if (Copy.TypeId==TEXT("sequence")) DomainAdapters::Sequence::Animation::LocateIssue(Native.Diagnostic,Result.Issue);
			return false;
		});
}

bool StageSelected(const UeAgentAnimationAuthoring::FAssetApplyRequest& Request,FIssue& Issue)
{
	auto* Batch=FSelectedBatch::Get();
	if (!Batch) return false;
	// The ordinary inspection and writer both preflight the same animation
	// proposal. Keep the latter under its owning batch rather than doing both.
	auto Pending=MakeShared<FGroup>();
	const double Before=FPlatformTime::Seconds();
	auto Copy=Request;
	Copy.Group=&Pending.Get();
	UeAgentAnimationAuthoring::FAssetApplyResult Native;
	if (!ApplyAsset(Copy,Native,FGuid::NewGuid().ToString()))
	{
		if (!ReadIssue(Copy.AssetPath,Native.Diagnostic.Code,Issue))
			Issue={Native.Diagnostic.Code,Native.Diagnostic.PublicMessage};
		return false;
	}
	Batch->ProposalMs.Add(Request.AssetPath,1000.*(FPlatformTime::Seconds()-Before));
	Batch->Writers.Add(Request.AssetPath,[Pending](FGroup& Group,FWriteResult&)
	{
		Group.Adopt(MoveTemp(*Pending));
		return true;
	});
	return true;
}

void JoinPhysical(FSelectedBatch& Batch,const FString& Producer,const FString& Product)
{
	auto* Selected=FDraftBindings::Current();
	Selected->Joined.Add(Producer);
	Selected->Joined.Add(Product);
	for (const auto& Package : Selected->Required(Product))
		if (Batch.Definitions.Contains(Package)) Selected->Joined.Add(Package);
	Selected->JointCommit=[&Batch,Selected](TConstArrayView<FString> Packages,TMap<FString,FWriteResult>& Results)
	{
		const double BeforeStaging=FPlatformTime::Seconds();
		FGroup Group;
		FIssue Problem;
		UeAgentAuthoringWorkspaceTransaction::FExecutionResult Native;
		auto* Request=FDeferredDraftApply::Current();
		if (Request) Request->Progress(TEXT("prepare_writers"));
		const auto Stopping=[Request] { return Request && Request->IsCancellationRequested(); };
		const auto CancelBeforeCommit=[&]()
		{
			if (!Stopping()) return false;
			Problem={TEXT("operation_cancelled"),TEXT("Stopped before publication. No member of this physical group was written.")};
			return true;
		};
		for (const FString& Package : Packages)
		{
			if (CancelBeforeCommit()) break;
			Selected->Select(Package);
			auto* Stage=Batch.Writers.Find(Package);
			auto& Item=Results.Add(Package);
			if (!Stage || !(*Stage)(Group,Item))
			{
				Problem=Stage ? Item.Issue : FIssue{TEXT("animation_product_missing"),TEXT("A generated package has no prepared native writer.")};
				Problem.Root=Package;
				break;
			}
		}
		const double BeforeCommit=FPlatformTime::Seconds();
		// A native commit can no longer be abandoned once it starts. Always
		// complete disk verification or restoration and return the real result.
		if (Request) Request->Progress(TEXT("native_transaction"));
		const bool Published=Problem.Code.IsEmpty() && !CancelBeforeCommit() && Group.Commit(Native);
		const bool LateStop=Stopping() && (Published || Native.MutationAttempts>0);
		const double GroupMs=1000.*(FPlatformTime::Seconds()-BeforeCommit);
		for (const auto& Entry:Batch.Products)
		{
			const auto& Package=Entry.Key;
			const bool InWriteSet=Packages.Contains(Package);
			if (!InWriteSet && (!Entry.Value.Prepared || Entry.Value.Changed)) continue;
			for (const auto& C:Entry.Value.Contributions)
				if (InWriteSet || Packages.Contains(C.Source))
					if (const auto& R=C.Clip.PhysicalReport)
					{
						R->SetNumberField(TEXT("group_commit_ms"),GroupMs);
						if (LateStop)
						{
							R->SetBoolField(TEXT("cancel_during_commit"),true);
							R->SetStringField(TEXT("commit_result"),Published ? TEXT("published") :
								Native.bRollbackSucceeded ? TEXT("restored") : TEXT("restore_unconfirmed"));
						}
						R->SetNumberField(TEXT("writer_preflight_ms"),Batch.ProposalMs.FindRef(Package));
						R->SetNumberField(TEXT("packages_in_commit"),Packages.Num());
						R->SetNumberField(TEXT("mutations_applied"),Native.MutationsApplied);
						R->SetNumberField(TEXT("writer_prepare_ms"),1000.*(BeforeCommit-BeforeStaging));
						R->SetNumberField(TEXT("rollback_capture_ms"),Native.CaptureMs);
						R->SetNumberField(TEXT("checkpoint_ms"),Native.CheckpointMs);
						R->SetNumberField(TEXT("mutation_and_verify_ms"),Native.MutationMs);
						R->SetNumberField(TEXT("finalize_ms"),Native.FinishMs);
						R->SetNumberField(TEXT("native_save_verify_ms"),Native.SaveMs);
						R->SetNumberField(TEXT("native_readback_ms"),Native.ReadbackMs);
						R->SetNumberField(TEXT("other_commit_ms"),FMath::Max(0.,GroupMs-Native.CaptureMs-Native.CheckpointMs-Native.MutationMs-Native.SaveMs-Native.ReadbackMs-Native.FinishMs));
						if (!InWriteSet)
						{
							R->SetNumberField(TEXT("native_write_calls"),0);
							R->SetNumberField(TEXT("key_samples_written"),0);
							R->SetNumberField(TEXT("native_write_ms"),0);
							if (Published)
							{
								// The sequence changed, but its generated animation is
								// unchanged on the native SRT grid (including q and -q).
								auto& Owner=Results.FindChecked(C.Source);
								if (!Owner.Readback) Owner.Readback=[Package]{return MotionReport(Package);};
							}
						}
						Diagnostics::UpdatePhysicalReport(C.Source,C.Clip.Alias,*R,Published?
							(InWriteSet?TEXT("published"):TEXT("unchanged_keys")):
							Native.bRollbackSucceeded?TEXT("restored"):Native.bRollbackAttempted?TEXT("restore_unconfirmed"):TEXT("not_published"));
					}
		}
		if (!Published && Problem.Code.IsEmpty())
		{
			Problem={Native.Diagnostic.Code,Native.Diagnostic.PublicMessage};
			if (!Native.Diagnostic.TargetPath.IsEmpty()) Problem.Root=Native.Diagnostic.TargetPath;
			for (const auto& Package : Packages)
				if (HasProduct(Package) && ReadIssue(Package,Native.Diagnostic.Code,Problem)) break;
		}
		for (const FString& Package : Packages)
		{
			auto& Item=Results.FindOrAdd(Package);
			Item.bSaved=Published;
			if (Published)
			{
				Item.State=TEXT("saved");
				if (const auto* Loaded=FindPackage(nullptr,*Package)) Item.PackageIdentity=Loaded->GetPersistentGuid();
				if (HasProduct(Package)) Item.Readback=[Package]{return MotionReport(Package);};
			}
			else
			{
				Item.Issue=Problem;
				Item.State=Native.bRollbackSucceeded ? TEXT("restored") :
					Native.MutationAttempts ? TEXT("unknown") : TEXT("not_started");
				if (Native.bRollbackAttempted)
				{
					Item.Restoration=MakeShared<FJsonObject>();
					Item.Restoration->SetBoolField(TEXT("disk_restored"),Native.bDiskRestored);
					Item.Restoration->SetBoolField(TEXT("memory_restored"),Native.bMemoryRestored);
					if (!Native.bRollbackSucceeded) Item.Restoration->SetStringField(TEXT("unconfirmed"),Package);
				}
			}
		}
	};
}
}
