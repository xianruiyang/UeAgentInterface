#pragma once
#include "CoreMinimal.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentBoneOutput.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "UeAgentDraftBindings.h"
#include "UObject/StrongObjectPtr.h"
class UUeAgentSkeletonDefinition;
namespace UeAgentAnimationAuthoring { struct FTrackObservations; struct FAssetApplyRequest; }
namespace UeAgentReflectionAuthoring { struct FAssetApplyRequest; }
namespace UeAgentAuthoringAssetWorkspaceApply { class FGroup; }
namespace UE::UAI::BoneAuthoring::Output
{
struct FDefinitionProposal
{
	USkeleton *Skeleton = nullptr;
	USkeletalMesh *Mesh = nullptr;
	TSharedPtr<FJsonObject> Fields;
	TStrongObjectPtr<UUeAgentSkeletonDefinition> Object;
};
struct FContribution
{
	FString Source;
	Preview::FNativeClip Clip;
	FPrepared Plan;
};
struct FProduct
{
	TArray<FContribution> Contributions;
	bool Prepared = false, Changed = false;
	TArray<AssetEdit::FDocumentEdit> ExplicitEdits;
	FPrepared Final;
	TSharedPtr<UeAgentAnimationAuthoring::FTrackObservations> TrackObservations;
TWeakObjectPtr<UAnimSequence> Reopened, Published, ContactProposal;
	TSet<FString> PendingContactProducts;
	AssetEdit::FIssue Issue;
};
struct FProducerOutput
{
	TSharedPtr<FObjectTracks> Objects;
	// Frozen only for a mixed native/intent draft. Never published as a second asset.
	TStrongObjectPtr<ULevelSequence> Staged;
	bool CaptureBoundary=false;
};
struct FSelectedBatch : AssetEdit::IDraftBatchData
{
	TMap<FString, FDefinitionProposal> Definitions;
	TMap<FString, FProduct> Products;
	TMap<FString,TSharedPtr<FProducerOutput>> Producers;
	TMap<FString,TFunction<bool(UeAgentAuthoringAssetWorkspaceApply::FGroup&,AssetEdit::FWriteResult&)>> Writers;
	TMap<FString,double> ProposalMs;
	static FSelectedBatch *Get(bool Create = false);
};
void StageSelected(const UeAgentReflectionAuthoring::FAssetApplyRequest& Request,
	const TMap<FString,TSharedPtr<FJsonObject>>& Bindings);
bool StageSelected(const UeAgentAnimationAuthoring::FAssetApplyRequest& Request,AssetEdit::FIssue& Issue);
void JoinPhysical(FSelectedBatch& Batch,const FString& Producer,const FString& Product);
bool CheckLatestContribution(const FProduct &Product, AssetEdit::FIssue &Issue);
bool HasProduct(const FString &Package);
bool ChangedProduct(const FString &Package);
bool ReadIssue(const FString &Package, const FString &Code, AssetEdit::FIssue &Issue);
bool SetNativeEdits(const FString &Package, TConstArrayView<AssetEdit::FDocumentEdit> Edits, AssetEdit::FIssue &Issue);
bool WriteSelected(UAnimSequence &Asset, const FString &Package, bool Proposal, AssetEdit::FIssue &Issue);
bool VerifySelected(UAnimSequence &Asset, const FString &Package, AssetEdit::FIssue &Issue);
void BindDiskObservation(const FString& Package,UAnimSequence* Asset);
void ObservePublished(UAnimSequence& Asset,const FString& Package);
bool ValidatePublicationContacts(FSelectedBatch& Batch, const FString& ReadyPackage, AssetEdit::FIssue& Issue);
TSharedPtr<FJsonObject> MotionReport(const FString& Package);
} // namespace UE::UAI::BoneAuthoring::Output
