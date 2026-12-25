#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneSelectedSource.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentBoneSelectedOutput.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentSkeletonDefinition.h"
#include "DomainAdapters/Sequence/UeAgentSequenceAnimation.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Utilities/UeAgentEditorCPUThrottleScope.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentPhysicalResponse.h"
#include "Async/Async.h"
#include "Animation/AnimSequence.h"
#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"
#include "LevelSequence.h"
#include "Misc/PackageName.h"
#include "Serialization/JsonSerializer.h"

namespace UE::UAI::BoneAuthoring::Source
{
using namespace AssetEdit;
void PreparedDefinition(const FString &Package, USkeleton *Skeleton, USkeletalMesh *Mesh,
                        const TSharedPtr<FJsonObject> &Fields)
{
	if (auto *Batch = Output::FSelectedBatch::Get(true))
	{
		auto &P = Batch->Definitions.FindOrAdd(Package);
		P.Skeleton = Skeleton;
		P.Mesh = Mesh;
		P.Fields = Fields;
		P.Object.Reset();
	}
}
UUeAgentSkeletonDefinition *SelectedDefinition(const FString &Path, FIssue &Issue)
{
	const FString Package = FPackageName::ObjectPathToPackageName(Path);
	if (auto *Batch = Output::FSelectedBatch::Get())
		if (auto *P = Batch->Definitions.Find(Package))
		{
			if (!P->Object)
			{
				auto *Def = NewObject<UUeAgentSkeletonDefinition>(GetTransientPackage(), NAME_None, RF_Transient);
				Def->Skeleton = P->Skeleton;
				Def->TargetMesh = P->Mesh;
				if (!P->Fields->Values.IsEmpty() &&
				    !FJsonSerializer::Serialize(
				        P->Fields.ToSharedRef(),
				        TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Def->AuthoringOverrides)))
					return nullptr;
				P->Object.Reset(Def);
			}
			return P->Object.Get();
		}
	FString NativePath;
	if (!FDraftBindings::Resolve(Path, false, false, NativePath, Issue))
		return nullptr;
	return LoadObject<UUeAgentSkeletonDefinition>(nullptr, *NativePath);
}
bool NeedsSelectedDefinition(ULevelSequence &Sequence, FIssue &Issue)
{
	const auto *Batch = Output::FSelectedBatch::Get();
	if (!Batch || Batch->Definitions.IsEmpty())
		return false;
	TSharedPtr<const FJsonObject> Stored;
	if (!DomainAdapters::Sequence::Animation::ReadShared(Sequence, Stored, Issue))
		return false;
	const TSharedPtr<FJsonObject> *Rows = nullptr;
	if (Stored && Stored->TryGetObjectField(TEXT("bone_animation"), Rows))
		for (const auto &Pair : (*Rows)->Values)
		{
			const auto R = Pair.Value->AsObject();
			FString Ref;
			if (R && R->TryGetStringField(TEXT("skeleton_definition"), Ref) &&
			    Batch->Definitions.Contains(FPackageName::ObjectPathToPackageName(Ref)))
				return true;
		}
	return false;
}
bool PrepareOutputs(ULevelSequence &Sequence, const FJsonObject &Document, TConstArrayView<FDocumentEdit> Edits,
                    FIssue &Issue)
{
	const auto *Selected = FDraftBindings::Current();
	const TSharedPtr<FJsonObject> *Rows = nullptr;
	if (!Selected || !Document.TryGetObjectField(TEXT("bone_animation"), Rows))
		return true;
	const FString Producer = Sequence.GetOutermost()->GetName();
	const auto* BatchSource=Output::FSelectedBatch::Get();
	const auto PhysicalSource=BatchSource ? BatchSource->Producers.FindRef(Producer) : nullptr;
	auto& Origin=PhysicalSource && PhysicalSource->Staged.IsValid()?*PhysicalSource->Staged.Get():Sequence;
	struct FOutputs
	{
		TMap<FString,Output::FPrepared> Plans;
		TMap<FString,Output::FSampleGrid> Grids;
		Preview::FCapture Accepted;
		double Submitted=0.,WorkerStart=0.,WorkerEnd=0.;
	};
	auto Outputs=MakeShared<FOutputs>();
	auto& Plans=Outputs->Plans;
	auto& Grids=Outputs->Grids;
	TArray<FString> Names;
	UaiJson::GetKeys((*Rows)->Values, Names);
	Names.Sort();
	const auto *BatchDefinitions = Output::FSelectedBatch::Get();
	TMap<FString, TArray<FString>> Consumers, References;
	TSet<FString> Changed;
	// A native movie edit changes the observation boundary. It is not
	// itself an instruction to overwrite a saved animation (a duplicated
	// sequence may still refer to the original's output). Recompute only
	// requested products, or a scene explicitly edited by the author.
	const bool NewBoundary = &Origin != &Sequence;
	bool AllChanged = false;
	for (const auto &E : Edits)
	{
		if (E.File != TEXT("animation.hjson") || E.Key.IsEmpty())
			continue;
		if (NewBoundary || E.Key[0] == TEXT("physics_scene") || E.Key[0] == TEXT("events") || (E.Key[0] == TEXT("bone_animation") && E.Key.Num() == 1))
			AllChanged = true;
		else if (E.Key[0] == TEXT("bone_animation"))
			Changed.Add(E.Key[1]);
	}
	for (const auto &Name : Names)
	{
		const auto Row = (*Rows)->GetObjectField(Name);
		if (NewBoundary && !AllChanged)
		{
			const TSharedPtr<FJsonObject>* Output = nullptr;
			FString Path;
			if (Row->TryGetObjectField(TEXT("output"), Output) &&
			    (*Output)->TryGetStringField(TEXT("anim_sequence"), Path) &&
			    Selected->Selected(FPackageName::ObjectPathToPackageName(Path)))
				Changed.Add(Name);
		}
		FString Definition;
		if (BatchDefinitions && Row->TryGetStringField(TEXT("skeleton_definition"), Definition) &&
		    BatchDefinitions->Definitions.Contains(FPackageName::ObjectPathToPackageName(Definition)))
			Changed.Add(Name);
		auto FindReferences = [&](const TCHAR *Items, const TCHAR *Field) {
			const TSharedPtr<FJsonObject> *Collection = nullptr;
			if (!Row->TryGetObjectField(Items, Collection))
				return;
			for (const auto &Item : (*Collection)->Values)
			{
				const TSharedPtr<FJsonObject> *Ref = nullptr;
				FString Other;
				if (const auto Object = Item.Value->AsObject();
				    Object && Object->TryGetObjectField(Field, Ref) && (*Ref)->HasField(TEXT("bone")) &&
				    (*Ref)->TryGetStringField(TEXT("binding"), Other) && Other != Name)
				{
					Consumers.FindOrAdd(Other).AddUnique(Name);
					References.FindOrAdd(Name).AddUnique(Other);
				}
			}
		};
		FindReferences(TEXT("targets"), TEXT("reference"));
		FindReferences(TEXT("contacts"), TEXT("target"));
	}
	// A shared physical scene can transmit load via a third body without
	// any explicit target reference. The contact graph is not known yet.
	if (!Changed.IsEmpty() && Document.HasField(TEXT("physics_scene"))) AllChanged=true;
	TArray<FString> Pending = Changed.Array();
	for (int32 I = 0; !AllChanged && I < Pending.Num(); ++I)
		if (const auto *Next = Consumers.Find(Pending[I]))
			for (const auto &N : *Next)
				if (!Changed.Contains(N))
				{
					Changed.Add(N);
					Pending.Add(N);
				}
	if (!AllChanged)
		Names.StableSort(
		    [&](const FString &A, const FString &B) { return Changed.Contains(A) && !Changed.Contains(B); });
	TMap<FString, UAnimSequence *> Destinations;
	TMap<FString, TArray<FIntPoint>> EditedWindows;
	for (const auto &Name : Names)
	{
		const auto Row = (*Rows)->GetObjectField(Name);
		const TSharedPtr<FJsonObject> *O = nullptr;
		FString Path;
		if (!Row->TryGetObjectField(TEXT("output"), O) || !(*O)->TryGetStringField(TEXT("anim_sequence"), Path))
			continue;
		const auto Product = FPackageName::ObjectPathToPackageName(Path);
		const bool Edited = AllChanged || Changed.Contains(Name);
		if (!Edited && !EditedWindows.Contains(Product))
			continue;
		// A saved destination is an explicit write reference. An unsaved one must have its creation draft in this
		// batch.
		const auto *Target = Selected->Selected(Product);
		const bool Created = Target && Target->Create.IsValid();
		auto *Asset = Destinations.FindRef(Product);
		if (!Asset && !Created && !FPackageName::DoesPackageExist(Product))
		{
			Issue = {TEXT("animation_output_draft_required"),
			         TEXT("Select the new AnimSequence creation draft alongside this Sequence: ") + Product,
			         {TEXT("bone_animation"), Name, TEXT("output"), TEXT("anim_sequence")}};
			Issue.File = TEXT("animation.hjson");
			return false;
		}
		if (!Asset)
		{
			FString Resolved;
			if (!FDraftBindings::Resolve(Path, false, false, Resolved, Issue))
				return false;
			Asset = LoadObject<UAnimSequence>(nullptr, *Resolved);
			Destinations.Add(Product, Asset);
		}
		if (!Asset)
		{
			Issue = {TEXT("animation_output_type_mismatch"),
			         TEXT("The selected destination is not a native AnimSequence: ") + Product,
			         {TEXT("bone_animation"), Name, TEXT("output"), TEXT("anim_sequence")}};
			Issue.File = TEXT("animation.hjson");
			return false;
		}
		Output::FPrepared Prepared;
		if (!Output::Resolve(Origin, Document, {Name, Product, Asset, Created, {}}, Prepared, Issue))
			return false;
		const FIntPoint Span(Prepared.Start, Prepared.Start + Prepared.Grid.Intervals);
		auto &Windows = EditedWindows.FindOrAdd(Product);
		if (Edited)
			Windows.Add(Span);
		else if (!Created && !Windows.ContainsByPredicate([&](FIntPoint W) { return Span.X <= W.Y && W.X <= Span.Y; }))
			continue;
		auto *Bindings = FDraftBindings::Current();
		Bindings->Require(Producer, Product);
		TArray<FString> Sources{Name};
		if (Document.HasField(TEXT("physics_scene")))
			for (const auto& Participant:Names) Sources.AddUnique(Participant);
		for (int32 I = 0; I < Sources.Num(); ++I)
		{
			const auto Source = (*Rows)->TryGetField(Sources[I]);
			FString Ref;
			if (Source && Source->AsObject()->TryGetStringField(TEXT("skeleton_definition"), Ref))
			{
				const FString Package = FPackageName::ObjectPathToPackageName(Ref);
				if (Bindings->Selected(Package))
				{
					Bindings->Require(Producer, Package);
					Bindings->Require(Product, Package);
				}
			}
			if (const auto *Next = References.Find(Sources[I]))
				for (const auto &N : *Next)
					Sources.AddUnique(N);
		}
		Bindings->RequestSavedProduct(Product);
		if (!Created && !AllChanged && !(BatchDefinitions && BatchDefinitions->Definitions.Num()) &&
		    !References.Contains(Name) && Edited)
		{
			for (const auto &Edit : Edits)
				if (Edit.File == TEXT("animation.hjson") && Edit.Key.Num() >= 2 &&
				    Edit.Key[0] == TEXT("bone_animation") && Edit.Key[1] == Name)
					Prepared.Grid.ChangedSource.Add(Edit.Key);
		}
		Prepared.Grid.SourcePackage=Producer;
		Prepared.Grid.SearchOwner=Producer+TEXT("#")+Product+TEXT("#")+Name;
		Grids.Add(Name, Prepared.Grid);
		Plans.Add(Name, MoveTemp(Prepared));
	}
	if (Grids.IsEmpty())
		return true;
	TMap<FString, int> Producers;
	for (const auto &Entry : Plans)
		++Producers.FindOrAdd(Entry.Value.Selection.Package);
	for (auto &Entry : Grids)
	{
		auto &Grid = Entry.Value;
	auto &Plan = Plans.FindChecked(Entry.Key);
	Grid.ReadCandidate = [Baseline=&Plan](const Preview::FNativeClip& Clip,TConstArrayView<Input::FRational> Times,
	                                     Output::FSampleGrid::FPlayedLocals& Locals,FIssue& Failure) {
		return Output::ReadCandidate(*Baseline,Clip,Times,Locals,Failure);
	};
		if (Grid.ChangedSource.IsEmpty())
			continue;
		if (Selected->Selected(Plan.Selection.Package) || Producers[Plan.Selection.Package] != 1 ||
		    Output::HasProduct(Plan.Selection.Package))
		{
			Grid.ChangedSource.Reset();
			continue;
		}
		// An implicit existing destination has a single immutable native baseline at this point.
		// Apply rechecks its grid, membership and original keys on the actual transaction object.
		Grid.PrepareSparseMerge = [Prepared = &Plan](const Preview::FNativeClip &Clip, TBitArray<> &Extra,
		                                             FIssue &Failure) {
			if (!Output::Merge(Clip, *Prepared, Failure))
				return false;
			Extra = MoveTemp(Prepared->ChangedOutsideMeasurement);
			return true;
		};
	}
	auto Attach=[Producer,Outputs](FIssue& Issue)
	{
		auto& Plans=Outputs->Plans;
		auto& Accepted=Outputs->Accepted;
		auto *Batch = Output::FSelectedBatch::Get(true);
		for (auto &Clip : Accepted.Clips)
		{
			if (Clip.Objects)
			{
				auto& Publication=Batch->Producers.FindOrAdd(Producer);
				if (!Publication) Publication=MakeShared<Output::FProducerOutput>();
				Publication->Objects=Clip.Objects;
			}
			auto &Prepared = Plans.FindChecked(Clip.Alias);
			if (Clip.PhysicalReport)
			{
				auto& R=*Clip.PhysicalReport;
				R.SetNumberField(TEXT("freeze_ms"),Accepted.FreezeMs);
				if (Outputs->WorkerStart>0.)
				{
					R.SetNumberField(TEXT("queue_ms"),1000.*(Outputs->WorkerStart-Outputs->Submitted));
					R.SetNumberField(TEXT("prepare_wall_ms"),1000.*(Outputs->WorkerEnd-Outputs->WorkerStart));
					R.SetNumberField(TEXT("return_ms"),1000.*(FPlatformTime::Seconds()-Outputs->WorkerEnd));
				}
				Diagnostics::UpdatePhysicalReport(Producer,Clip.Alias,R,TEXT("prepared"));
				Output::JoinPhysical(*Batch,Producer,Prepared.Selection.Package);
			}
			auto &Product = Batch->Products.FindOrAdd(Prepared.Selection.Package);
			auto &Contribution = Product.Contributions.AddDefaulted_GetRef();
			UE_LOG(LogTemp, Display,
			       TEXT("Bone output source=%s binding=%s samples=%d seeks=%d freeze_ms=%.3f solve_ms=%.3f"), *Producer,
			       *Clip.Alias, Clip.SolvedSamples, Accepted.Seeks, Accepted.FreezeMs, Clip.SolveMs);
			Contribution.Source = Producer;
			Contribution.Clip = MoveTemp(Clip);
			Contribution.Plan = MoveTemp(Prepared);
			if (!Output::CheckLatestContribution(Product, Issue))
				return false;
		}
		return true;
	};
	if(auto* Request=FDeferredDraftApply::Current())
	{
		Request->Observe(&Sequence);
		for(const auto& P:Plans)Request->Observe(P.Value.Selection.Target);
		auto* Bindings=FDraftBindings::Current();
		// Enqueuing the deferred draft and dispatching it can straddle
		// background editor ticks. Do not keep the exemption for the solve.
		if (IsInGameThread() && !IsEngineExitRequested())
			EditorRuntime::FScopedCPUThrottleExemption::BridgeTicks(MakeShared<EditorRuntime::FScopedCPUThrottleExemption>());
		Request->Prepare([Producer,Request,Bindings,Outputs,&Origin,Document=MakeShared<FJsonObject>(Document),Attach=MoveTemp(Attach)]
			(TFunction<bool()> Cancelled,TFunction<void(FIssue)> Complete) mutable
		{
			Outputs->Submitted=FPlatformTime::Seconds();
			auto Job=Input::FNativeJob::Begin();
			auto Stopping=[Cancelled,Job]{return Job->Stopping() || Cancelled();};
			Request->Progress(TEXT("queued"));
			auto Worker=Async(EAsyncExecution::ThreadPool,[Request,Bindings,Outputs,&Origin,Document,Stopping]()
			{
				Outputs->WorkerStart=FPlatformTime::Seconds();
				Input::FNativePhase Phase(Bindings,Request,Stopping);
				Request->Progress(TEXT("capture_inputs"));
				FIssue Issue;
				const bool Sampled=!Stopping() && Preview::Sample(Origin,*Document,{},Outputs->Accepted,Issue,&Outputs->Grids);
				Outputs->WorkerEnd=FPlatformTime::Seconds();
				Phase.Report(TEXT("output"));
				return TPair<bool,FIssue>{Sampled,MoveTemp(Issue)};
			});
			Worker.Then([Producer,Request,Bindings,Outputs,Attach=MoveTemp(Attach),Job,Stopping,Complete=MoveTemp(Complete)](TFuture<TPair<bool,FIssue>> Result) mutable
			{
				auto Outcome=Result.Get();
				const double Returned=FPlatformTime::Seconds();
				Request->Progress(TEXT("await_editor"));
				AsyncTask(ENamedThreads::GameThread,[Returned,Producer,Request,Bindings,Outputs,Attach=MoveTemp(Attach),Job,Stopping,Sampled=Outcome.Key,Issue=MoveTemp(Outcome.Value),Complete=MoveTemp(Complete)]() mutable
				{
					FDraftBindings::FScope Scope(Bindings);
					Job->Finish();
					const double Received=FPlatformTime::Seconds();
					for (auto& Clip:Outputs->Accepted.Clips)
						if (const auto& R=Clip.PhysicalReport)
						{
							R->SetNumberField(TEXT("worker_returned_ms"),1000.*(Returned-Outputs->Submitted));
							R->SetNumberField(TEXT("thread_handoff_ms"),1000.*(Received-Returned));
							R->SetNumberField(TEXT("worker_cleanup_ms"),1000.*(Received-Outputs->WorkerEnd));
							Diagnostics::UpdatePhysicalReport(Producer,Clip.Alias,*R,
								Stopping()?TEXT("cancelled_before_publication"):TEXT("verify_inputs"));
						}
					Request->Progress(TEXT("verify_inputs"));
					if(Stopping())Issue={TEXT("operation_cancelled"),TEXT("The selected preparation was cancelled before native publication.")};
					else if(Request->Validate(Issue))
					{
						if(Sampled && Issue.Code.IsEmpty())Attach(Issue);
						else if(Issue.Code.IsEmpty())Issue={TEXT("animation_bone_preview_unavailable"),TEXT("The selected native preparation could not complete.")};
					}
					if (Stopping())
						UE_LOG(LogTemp,Display,TEXT("Physical worker retired before publication, cleanup_ms=%.3f"),
							1000.*(FPlatformTime::Seconds()-Outputs->WorkerEnd));
					const bool Publishing = Sampled && Issue.Code.IsEmpty();
					Complete(MoveTemp(Issue));
					// The synchronous native write has returned. Allow the consumer
					// to collect its receipt and reopen the saved assets on the next ticks.
					if (Publishing && !IsEngineExitRequested())
						EditorRuntime::FScopedCPUThrottleExemption::BridgeTicks(MakeShared<EditorRuntime::FScopedCPUThrottleExemption>());
				});
			});
		});
		return true;
	}
	return Preview::Sample(Origin,Document,{},Outputs->Accepted,Issue,&Grids) && Attach(Issue);
}
} // namespace UE::UAI::BoneAuthoring::Source
