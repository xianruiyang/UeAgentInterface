#include "DomainAdapters/Sequence/UeAgentSequenceMotionEvaluation.h"
#include "UeAgentJsonFields.h"
#include "Core/HjsonWorkspace/UeAgentDraftServices.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "Algo/Count.h"
#include "Async/Async.h"
#include "Utilities/UeAgentThreadCpuTiming.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Channels/MovieSceneFloatChannel.h"
#include "Components/SkeletalMeshComponent.h"
#include "ControlRig.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "Sequencer/MovieSceneControlRigParameterSection.h"

namespace UE::UAI::DomainAdapters::Sequence::Animation
{
namespace
{
bool PositionVector(const FValue& Value, FVector& Out)
{
	if (!Value || Value->Type!=EJson::Array || Value->AsArray().Num()!=3) return false;
	for (int32 Axis=0; Axis<3; ++Axis)
	{
		const auto& Number=Value->AsArray()[Axis];
		if (!Number || Number->Type!=EJson::Number || !FMath::IsFinite(Number->AsNumber())) return false;
		Out[Axis]=Number->AsNumber();
	}
	return true;
}

struct FBonePoint
{
	FString Bone;
	FVector Offset=FVector::ZeroVector;

	bool Read(const FValue& Value)
	{
		if (!Value || Value->Type!=EJson::Object) return false;
		const auto& Spec=Value->AsObject();
		if (!Spec->TryGetStringField(TEXT("bone"),Bone) || Bone.IsEmpty()) return false;
		for (const auto& Member : Spec->Values)
			if (Member.Key!=TEXT("bone") && Member.Key!=TEXT("offset")) return false;
		return !Spec->HasField(TEXT("offset")) || PositionVector(Spec->TryGetField(TEXT("offset")),Offset);
	}

	TOptional<FVector> Measure(USceneComponent* Bound, TSet<USkeletalMeshComponent*>& Refreshed, const FObject& Out) const
	{
		Out->SetStringField(TEXT("bone"),Bone);
		Out->SetField(TEXT("bone_local_offset_cm"),Array(Offset,3));
		auto* Mesh=Cast<USkeletalMeshComponent>(Bound);
		if (!Mesh || !Mesh->IsRegistered()) {Out->SetStringField(TEXT("unavailable"),TEXT("bound skeletal mesh unavailable"));return {};}
		if (Mesh->LeaderPoseComponent.IsValid()) {Out->SetStringField(TEXT("unavailable"),TEXT("component uses a leader pose"));return {};}
		const int32 Index=Mesh->GetBoneIndex(*Bone);
		if (Index==INDEX_NONE) {Out->SetStringField(TEXT("unavailable"),TEXT("bone absent from bound mesh"));return {};}
		if (!Refreshed.Contains(Mesh))
		{
			Mesh->RefreshBoneTransforms();
			Mesh->UpdateComponentToWorld();
			Refreshed.Add(Mesh);
		}
		if (!Mesh->RequiredBones.Contains(Index) || !Mesh->GetComponentSpaceTransforms().IsValidIndex(Index))
		{Out->SetStringField(TEXT("unavailable"),TEXT("bone absent from evaluated pose"));return {};}
		const auto Pose=Mesh->GetBoneTransform(Index);
		if (Pose.ContainsNaN()) {Out->SetStringField(TEXT("unavailable"),TEXT("invalid bone transform"));return {};}
		const FVector Point=Pose.TransformPosition(Offset);
		Out->SetStringField(TEXT("source"),TEXT("evaluated_skeletal_mesh"));
		Out->SetStringField(TEXT("component"),Mesh->GetName());
		Out->SetField(TEXT("world_cm"),Array(Point,3));
		return Point;
	}
};
}

bool SampleContact(ULevelSequence& Sequence,const FObject& Document,const TArray<FString>& Key,FFrameTime Tick,
	const FObject& Points,FObject& Out,AssetEdit::FIssue& Issue)
{
	FBonePoint SourceBone,TargetBone;
	if (Points) for (const auto& Pair : Points->Values)
	{
		auto* Point=Pair.Key==TEXT("from") ? &SourceBone : Pair.Key==TEXT("target") ? &TargetBone : nullptr;
		if (!Point || !Point->Read(Pair.Value))
		{
			Issue={TEXT("invalid_contact_point"),TEXT("In where.points, use from or target with a bone name and an optional three-number bone-local offset in cm."),Key};
			return false;
		}
	}
	const auto Contact=Object(Object(Document,TEXT("contacts")),*Key[1]);
	const TArray<FValue>* Range=nullptr;
	FFrameNumber First,Last;
	const auto Events=Object(Document,TEXT("events"));
	if (!Contact || !Contact->TryGetArrayField(TEXT("range"),Range) || Range->Num()!=2 ||
		!Time(Sequence,(*Range)[0],Events,First) || !Time(Sequence,(*Range)[1],Events,Last))
	{Issue={TEXT("invalid_contact_range"),TEXT("The contact needs a resolvable range."),Key};return false;}

	Out=MakeShared<FJsonObject>();
	const auto* Scene=Sequence.GetMovieScene();
	Out->SetNumberField(TEXT("frame"),FFrameRate::TransformTime(Tick,Scene->GetTickResolution(),Scene->GetDisplayRate()).AsDecimal());
	Out->SetBoolField(TEXT("in_range"),Tick>=First && Tick<Last);
	Out->SetStringField(TEXT("reachability"),TEXT("unknown"));
	const FString From=Contact->GetStringField(TEXT("from"));
	const FString Target=Contact->GetStringField(TEXT("target"));
	TArray<FRigTarget> Targets;
	Discover(Sequence,Targets);
	FEvaluation Evaluation(Sequence,Targets);
	FTransform FromPose,TargetPose;
	USceneComponent* FromComponent=nullptr;
	USceneComponent* TargetComponent=nullptr;
	const auto Offset=Contact->TryGetField(TEXT("offset"));
	FVector LocalOffset=FVector::ZeroVector;
	bool bOffsetKnown=true;
	if (Offset && Offset->Type==EJson::String && Offset->AsString()==TEXT("keep"))
	{
		bOffsetKnown=Evaluation.Seek(First) && Evaluation.Reference(From,nullptr,FromPose) && Evaluation.Reference(Target,nullptr,TargetPose);
		if (bOffsetKnown) LocalOffset=TargetPose.InverseTransformPosition(FromPose.GetLocation());
	}
	else if (Offset)
	{
		const auto Position=Offset->Type==EJson::Object ? Offset->AsObject()->TryGetField(TEXT("position")) : Offset;
		bOffsetKnown=!Position || PositionVector(Position,LocalOffset);
	}
	if (!Evaluation.Seek(Tick) || !Evaluation.Reference(From,nullptr,FromPose,&FromComponent) ||
		!Evaluation.Reference(Target,nullptr,TargetPose,&TargetComponent))
	{
		Out->SetStringField(TEXT("unavailable"),TEXT("contact reference unavailable in the evaluated world"));
		return true;
	}
	Out->SetField(TEXT("from_control_world_cm"),Array(FromPose.GetLocation(),3));
	if (TargetComponent)
	{
		auto Bound=MakeShared<FJsonObject>();
		Bound->SetStringField(TEXT("object_ref"),TargetComponent->GetPathName());
		Bound->SetField(TEXT("relative_location_cm"),Array(TargetComponent->GetRelativeLocation(),3));
		Bound->SetField(TEXT("world_location_cm"),Array(TargetComponent->GetComponentLocation(),3));
		Bound->SetBoolField(TEXT("registered"),TargetComponent->IsRegistered());
		Out->SetObjectField(TEXT("target_component"),Bound);
	}
	TOptional<FVector> TargetPoint;
	const TArray<FValue>* Locks=nullptr;
	const bool bPositionLocked=Contact->TryGetArrayField(TEXT("lock"),Locks) &&
		Locks->ContainsByPredicate([](const FValue& Lock){return Lock->AsString()==TEXT("position");});
	if (bOffsetKnown && bPositionLocked)
	{
		TargetPoint=TargetPose.TransformPosition(LocalOffset);
		Out->SetField(TEXT("target_marker_world_cm"),Array(TargetPoint.GetValue(),3));
		const double Distance=FVector::Distance(FromPose.GetLocation(),TargetPoint.GetValue());
		Out->SetNumberField(TEXT("control_error_cm"),Distance);
		if (Tick>=First && Tick<Last && Distance>KINDA_SMALL_NUMBER)
			Out->SetObjectField(TEXT("constraint_evidence"),ConstraintEvidence(TEXT("candidate_violation"),From,TEXT("world"),
				Tick.FloorToFrame(),Tick.CeilToFrame(),TEXT("cm"),Array(TargetPoint.GetValue(),3),Array(FromPose.GetLocation(),3)));
	}
	TSet<USkeletalMeshComponent*> Refreshed;
	if (!TargetBone.Bone.IsEmpty())
	{
		auto Detail=MakeShared<FJsonObject>();
		TargetPoint=TargetBone.Measure(TargetComponent,Refreshed,Detail);
		Out->SetObjectField(TEXT("target_point"),Detail);
	}
	if (SourceBone.Bone.IsEmpty())
	{
		Out->SetStringField(TEXT("point_measurement"),TEXT("source bone not selected"));
		return true;
	}
	auto Detail=MakeShared<FJsonObject>();
	const auto FromPoint=SourceBone.Measure(FromComponent,Refreshed,Detail);
	Out->SetObjectField(TEXT("from_point"),Detail);
	if (FromPoint.IsSet() && TargetPoint.IsSet())
	{
		Out->SetStringField(TEXT("point_measurement"),TargetBone.Bone.IsEmpty() ? TEXT("bone_to_authored_marker") : TEXT("bone_to_bone"));
		Out->SetNumberField(TEXT("point_distance_cm"),FVector::Distance(FromPoint.GetValue(),TargetPoint.GetValue()));
	}
	else Out->SetStringField(TEXT("point_measurement"),TEXT("unavailable"));
	return true;
}

ULevelSequence* Preview(ULevelSequence& Sequence,const FObject& Document,Contract::FDiagnostic& Error)
{
	AssetEdit::FIssue Issue;
	if (!Validate(Sequence,Document,Issue)) {Error=Contract::FDiagnostic::Failure(Issue.Code,Issue.Message,TEXT("animation_preview"));Error.PropertyPath=FString::Join(Issue.Key,TEXT("."));return nullptr;}
	auto* Copy=DuplicateObject<ULevelSequence>(&Sequence,GetTransientPackage(),MakeUniqueObjectName(GetTransientPackage(),ULevelSequence::StaticClass(),TEXT("UAIAnimationPreview")));
	if (!Copy) {Error=Contract::FDiagnostic::Failure(TEXT("sequence_preview_unavailable"),TEXT("Could not create an isolated sequence for evaluation."));return nullptr;}
	Copy->ClearFlags(RF_Public|RF_Standalone); Copy->SetFlags(RF_Transient);
	return Apply(*Copy,Document,Error) ? Copy : nullptr;
}
class FBonePreviewWork final : public IPendingBonePreview,public TSharedFromThis<FBonePreviewWork>
{
public:
	void Begin(ULevelSequence& Sequence,ULevelSequence& Copy,FObject Document,TConstArrayView<FFrameTime> NativeTicks)
	{
		Inputs=MakeShared<AssetEdit::FDeferredDraftApply>();
		Inputs->Observe(&Sequence);
		TArray<FFrameTime> Ticks(NativeTicks);
		auto Self=AsShared();auto Job=BoneAuthoring::Input::FNativeJob::Begin();
		auto Work = Async(EAsyncExecution::ThreadPool,[Self,Job,&Sequence,Document,Ticks=MoveTemp(Ticks)]() mutable
		{
			Self->WorkerThread.Store(FPlatformTLS::GetCurrentThreadId());
			BoneAuthoring::Input::FNativePhase Phase(nullptr,Self->Inputs.Get(),[Self,Job]
			{
				const bool Stop = Self->Stopped.Load() || Job->Stopping();
				if (Stop && FPlatformTLS::GetCurrentThreadId() == Self->WorkerThread.Load() && !Self->ObservedStop)
				{
					Self->ObservedStop = true;
					UE_LOG(LogTemp, Display, TEXT("Bone preview worker observed cancellation tid=%u"), Self->WorkerThread.Load());
				}
				return Stop;
			});
			const double Start = FPlatformTime::Seconds();
			const auto Cpu = Timing::SampleThreadCpu();
			bool Sampled=!Self->Stopped.Load() && BoneAuthoring::Preview::Sample(Sequence,*Document,Ticks,Self->Capture,Self->Issue);
			UE_LOG(LogTemp, Display, TEXT("Bone preview native sample tid=%u ok=%d wall=%.6f cpu=%.6f"),
			       Self->WorkerThread.Load(), Sampled, FPlatformTime::Seconds()-Start,
			       Timing::ThreadCpuSeconds(Cpu, Timing::SampleThreadCpu()));
			Phase.Report(TEXT("preview"));
			return Sampled;
		});
		Work.Then([Self,Job,Copy=TStrongObjectPtr<ULevelSequence>(&Copy)](TFuture<bool> Result) mutable
		{
			const bool Sampled = Result.Get();
			if (Self->Stopped.Load())
				UE_LOG(LogTemp, Display, TEXT("Bone preview worker returned after cancellation tid=%u"), Self->WorkerThread.Load());
			AsyncTask(ENamedThreads::GameThread,[Self,Job,Copy=MoveTemp(Copy),Sampled,Posted=FPlatformTime::Seconds()]() mutable
			{
				const double Arrived=FPlatformTime::Seconds();
				Job->Finish();
				const bool Valid=!Self->Stopped.Load() && !Job->Stopping() && Self->Inputs->Validate(Self->Issue);
				const double Checked=FPlatformTime::Seconds();
				if(Valid && Sampled)
					Self->Success=BoneAuthoring::Preview::Install(*Copy.Get(),Self->Capture,Self->Issue);
				Self->Inputs.Reset();
				Copy.Reset();
				Self->Ready=true;
				if (Valid && Sampled)
					UE_LOG(LogTemp,Display,TEXT("Bone draft publish queue_ms=%.3f finish_and_validate_ms=%.3f install_and_release_ms=%.3f"),
					       1000.*(Arrived-Posted),1000.*(Checked-Arrived),1000.*(FPlatformTime::Seconds()-Checked));
				if (Self->Stopped.Load())
					UE_LOG(LogTemp, Display, TEXT("Bone preview game-thread cleanup finished tid=%u"), Self->WorkerThread.Load());
				auto Callbacks = MoveTemp(Self->CompletionCallbacks);
				for (auto& Done : Callbacks) Done();
			});
		});
	}
	bool Poll(bool& OutReady,BoneAuthoring::Preview::FCapture& Out,Contract::FDiagnostic& Error) override
	{
		OutReady=Ready;
		if(!Ready)return true;
		if(Success){Out=MoveTemp(Capture);return true;}
		Error=Contract::FDiagnostic::Failure(Issue.Code,Issue.Message,TEXT("animation_preview"));
		Error.PropertyPath=FString::Join(Issue.Key,TEXT("."));Error.Source.SourceFile=File;return false;
	}
	void Cancel() override
	{
		check(IsInGameThread());
		if (!Stopped.Exchange(true))
			UE_LOG(LogTemp, Display, TEXT("Bone preview cancellation requested tid=%u"), WorkerThread.Load());
	}
	void WhenFinished(TFunction<void()> Done) override
	{
		check(IsInGameThread());
		if (Ready) Done();
		else CompletionCallbacks.Add(MoveTemp(Done));
	}
private:
	TAtomic<bool> Stopped{false};
	TAtomic<uint32> WorkerThread{0};
	bool ObservedStop = false; // Only accessed on WorkerThread.
	TArray<TFunction<void()>> CompletionCallbacks;
	bool Ready=false,Success=false;
	TSharedPtr<AssetEdit::FDeferredDraftApply> Inputs;
	BoneAuthoring::Preview::FCapture Capture;
	AssetEdit::FIssue Issue;
};
ULevelSequence* PreviewDraft(ULevelSequence& Sequence,const FString& Directory,Contract::FDiagnostic& Error,
	TConstArrayView<FFrameTime> NativeTicks,BoneAuthoring::Preview::FCapture* BonePreview,TSharedPtr<IPendingBonePreview>* Pending)
{
	AssetEdit::FIssue Issue; TArray<AssetEdit::FDocumentEdit> Edits; FObject Document;
	if (!AssetEdit::ReadBoundDocumentIntents(Directory,Sequence.GetPackage()->GetName(),HjsonWorkspace::GetDraftServices(),Edits,Issue) || !Read(Sequence,Document,Issue))
	{Error=Contract::FDiagnostic::Failure(Issue.Code,Issue.Message,TEXT("animation_preview"));return nullptr;}
	for (const auto& E:Edits)
	{
		if (E.File!=File) {Error=Contract::FDiagnostic::Failure(TEXT("sequence_preview_document_unsupported"),TEXT("The draft also changes a document that cannot be evaluated in this preview."));Error.Source.SourceFile=E.File;return nullptr;}
		bool Delete=false;
		if (E.Desired && E.Desired->Type==EJson::Object) E.Desired->AsObject()->TryGetBoolField(TEXT("$delete"),Delete);
		AssetEdit::WriteDraftValue(Document,E.Key,Delete ? nullptr : E.Desired);
	}
	auto* Copy=Preview(Sequence,Document,Error);
	if (!Copy || !BonePreview || !Document->HasField(TEXT("bone_animation"))) return Copy;
	if(Pending && !Document->GetObjectField(TEXT("bone_animation"))->Values.IsEmpty())
	{
		auto Work=MakeShared<FBonePreviewWork>();Work->Begin(Sequence,*Copy,Document,NativeTicks);*Pending=Work;return Copy;
	}
	if (BoneAuthoring::Preview::Sample(Sequence,*Document,NativeTicks,*BonePreview,Issue) &&
	    BoneAuthoring::Preview::Install(*Copy,*BonePreview,Issue)) return Copy;
	Error=Contract::FDiagnostic::Failure(Issue.Code,Issue.Message,TEXT("animation_preview"));
	Error.PropertyPath=FString::Join(Issue.Key,TEXT("."));Error.Source.SourceFile=File;
	return nullptr;
}
bool Sample(ULevelSequence& Sequence,const FObject& Document,const TArray<FString>& Key,FFrameTime Tick,FObject& Out,AssetEdit::FIssue& Issue)
{
	if (Key.Num()<5 || Key[0]!=TEXT("targets") || Key[2]!=TEXT("controls")) {Issue={TEXT("animation_component_required"),TEXT("Choose a writable control component."),Key}; return false;}
	TArray<FRigTarget> Targets; Discover(Sequence,Targets);
	const auto* T=Targets.FindByPredicate([&](const auto& R){return R.Alias==Key[1];});
	const auto* Native=T ? T->Rig->FindControl(*Key[3]) : nullptr;
	if (!Native) { Issue={TEXT("animation_control_unresolved"),TEXT("The bound control is unavailable."),Key};return false; }
	TArray<FControlComponent> Channels;
	for (auto* Section:T->Sections) if (Section->GetRange().Contains(Tick.FloorToFrame())) Components(*Section,*Native,Channels);
	auto* C=Channels.FindByPredicate([&](const auto& V){return V.Name==Key[4];});
	if (!C || Algo::CountIf(Channels,[&](const auto& V){return V.Name==Key[4];})!=1) { Issue={TEXT("animation_section_unresolved"),TEXT("Choose a time with one active section for the requested component."),Key};return false; }
	FVector V=FVector::ZeroVector;
	for(int32 I=0;I<C->Axes.Num();++I) {float F; if (!C->Axes[I]->Evaluate(Tick,F)) {Issue={TEXT("animation_channel_empty"),TEXT("The native channel has no value at this time."),Key};return false;} V[I]=F;}
	const auto* Movie=Sequence.GetMovieScene();
	Out=MakeShared<FJsonObject>(); Out->SetNumberField(TEXT("frame"),FFrameRate::TransformTime(Tick,Movie->GetTickResolution(),Movie->GetDisplayRate()).AsDecimal());
	Out->SetStringField(TEXT("tick"),LexToString(Tick.GetFrame().Value)); Out->SetNumberField(TEXT("sub_tick"),Tick.GetSubFrame());
	Out->SetStringField(TEXT("source"),TEXT("native_control_channels")); Out->SetStringField(TEXT("space"),TEXT("control_local"));
	auto Events=Object(Document,TEXT("events"));
	auto Contains=[&](const FObject& O,const FObject& Parent)
	{
		const TArray<FValue>* R=nullptr; FFrameNumber A,B;
		if (!(O && O->TryGetArrayField(TEXT("range"),R)) && !(Parent && Parent->TryGetArrayField(TEXT("range"),R))) return false;
		return Time(Sequence,(*R)[0],Events,A) && Time(Sequence,(*R)[1],Events,B) && Tick>=A && Tick<B;
	};
	const auto Target=Object(Object(Document,TEXT("targets")),*Key[1]), Channel=Object(Object(Object(Target,TEXT("controls")),*Key[3]),*Key[4]);
	FString Driver=TEXT("native"),Ref=TEXT("control_local");
	FValue LockedValue;
	if(Channel) for(const auto& Mode:Channel->Values)
		for(const auto& Span:Mode.Value->AsObject()->Values)
		{
			const FString& SpanName = UaiJson::Name(Span.Key);
			const auto S=Span.Value->AsObject();
			if (!Contains(S,Target)) continue;
			Driver=UaiJson::Name(Mode.Key)+TEXT(".")+SpanName;
			if (auto Actions=Object(S,TEXT("actions"))) for(const auto& Action:Actions->Values)
			{
				const FString& ActionName = UaiJson::Name(Action.Key);
				const auto A=Action.Value->AsObject();
				if (A->HasField(TEXT("range")) && !Contains(A,S)) continue;
				Driver+=TEXT(".")+ActionName;
				if (Key.Num()>8 && Key[5]==TEXT("active") && Key[6]==SpanName && Key[8]==ActionName)
				{
					A->TryGetStringField(TEXT("space"),Ref);
					for (const auto& Knot:A->GetArrayField(TEXT("keys")))
					{
						FFrameNumber At;
						if (Time(Sequence,Knot->AsObject()->TryGetField(TEXT("at")),Events,At) && Tick==FFrameTime(At))
							LockedValue=Knot->AsObject()->TryGetField(TEXT("value"));
					}
				}
				break;
			}
		}
	if (const auto Contacts=Object(Document,TEXT("contacts"))) for(const auto& Pair:Contacts->Values)
	{
		const auto P=Pair.Value->AsObject();
		const FString From=P->GetStringField(TEXT("from"));
		if (Contains(P,nullptr) && (From==Key[3] || From==Key[1]+TEXT("/")+Key[3]) && P->GetArrayField(TEXT("lock")).ContainsByPredicate([&](const auto& L){return L->AsString()==Key[4];})) Driver=TEXT("contacts.")+UaiJson::Name(Pair.Key);
	}
	FEvaluation Evaluation(Sequence,Targets); FTransform Pose,Basis;
	FObject RotationObservation;
	if (LockedValue && Key[4]==TEXT("rotation")) RotationObservation=MakeShared<FJsonObject>();
	if (Evaluation.Seek(Tick) && Evaluation.Control(*T,*Key[3],Pose,Basis,nullptr,RotationObservation))
	{
		if (RotationObservation)
		{
			RotationObservation->SetField(TEXT("native_channels_degrees"),Array(V,3));
			Out->SetObjectField(TEXT("rotation_evaluation"),RotationObservation);
		}
		Out->SetField(TEXT("world_position"),Array(Pose.GetTranslation(),3)); Out->SetField(TEXT("world_rotation"),Array(Pose.GetRotation().Euler(),3));
		if (Ref!=TEXT("control_local"))
		{
			FTransform R;
			if (!Evaluation.Reference(Ref,T,R)) {Issue={TEXT("animation_reference_not_evaluated"),TEXT("The action's reference could not be evaluated."),Key};return false;}
			const auto Relative=Pose.GetRelativeTransform(R);
			V=Key[4]==TEXT("rotation") ? Relative.GetRotation().Euler() : Key[4]==TEXT("scale") ? Relative.GetScale3D() : Relative.GetLocation();
			Out->SetStringField(TEXT("space"),Ref);
		}
		if (LockedValue)
		{
			auto Measurement=MakeShared<FJsonObject>();
			Measurement->SetStringField(TEXT("space"),Ref);
			Measurement->SetField(TEXT("expected"),LockedValue);
			Measurement->SetField(TEXT("actual"),Array(V,C->Axes.Num()));
			if (Key[4]==TEXT("rotation") || Key[4]==TEXT("position"))
			{
				const bool Rotation=Key[4]==TEXT("rotation");
				const double Distance=Rotation ? FMath::RadiansToDegrees(FQuat::MakeFromEuler(Vector(LockedValue)).AngularDistance(FQuat::MakeFromEuler(V))) : FVector::Distance(V,Vector(LockedValue));
				Measurement->SetNumberField(Rotation ? TEXT("angular_error_degrees") : TEXT("error_cm"),Distance);
				if (Distance>KINDA_SMALL_NUMBER)
					Out->SetObjectField(TEXT("constraint_evidence"),ConstraintEvidence(TEXT("candidate_violation"),Key[3],Ref,
						Tick.FloorToFrame(),Tick.CeilToFrame(),Rotation ? TEXT("degrees") : TEXT("cm"),LockedValue,Array(V,C->Axes.Num())));
			}
			Out->SetObjectField(TEXT("locked_key_measurement"),Measurement);
		}
	}
	else
	{
		if (Ref!=TEXT("control_local")) {Issue={TEXT("animation_reference_not_evaluated"),TEXT("The selected action needs a resolvable live control and reference."),Key};return false;}
		Out->SetStringField(TEXT("world_pose"),TEXT("bound instance unavailable"));
	}
	Out->SetField(TEXT("value"),Array(V,C->Axes.Num())); Out->SetStringField(TEXT("driver"),Driver);
	return true;
}
}
