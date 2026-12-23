#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneGoalRelation.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentPhysicalObjectTracks.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationSource.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneMotionAnalysis.h"
#include "Components/SkeletalMeshComponent.h"
#include "Dom/JsonObject.h"
#include "Engine/SkeletalMesh.h"
#include "GameFramework/Actor.h"
#include "LevelSequencePlayer.h"
#include "MovieSceneObjectBindingID.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkinWeightVertexBuffer.h"

namespace UE::UAI::BoneAuthoring::Preview
{
namespace
{
TArray<TSharedPtr<FJsonValue>> Values(FVector V)
{
	return {MakeShared<FJsonValueNumber>(V.X), MakeShared<FJsonValueNumber>(V.Y), MakeShared<FJsonValueNumber>(V.Z)};
}
TArray<TSharedPtr<FJsonValue>> Values4(FVector4d V)
{
	auto A = Values(FVector(V.X, V.Y, V.Z));
	A.Add(MakeShared<FJsonValueNumber>(V.W));
	return A;
}
TSharedPtr<FJsonObject> Transform(FTransform T)
{
	auto R = MakeShared<FJsonObject>();
	R->SetArrayField(TEXT("translation_cm"), Values(T.GetTranslation()));
	auto Q = T.GetRotation();
	R->SetArrayField(TEXT("rotation_xyzw"), Values4(FVector4d(Q.X, Q.Y, Q.Z, Q.W)));
	R->SetArrayField(TEXT("scale"), Values(T.GetScale3D()));
	return R;
}
UObject *Bound(ULevelSequencePlayer &Player, FGuid Id)
{
	const auto Objects = Player.GetBoundObjects(FMovieSceneObjectBindingID(Id));
	return Objects.Num() == 1 ? Objects[0] : nullptr;
}
bool RefWorld(ULevelSequencePlayer &Player, const FNativeClip &Clip, const FWatch &W, USkeletalMeshComponent &Mesh,
              FTransform &Out)
{
	const auto &Ref = W.Reference;
	Out = Ref.Anchor;
	if (Ref.Kind == Input::EReferenceKind::SequenceWorld)
		return true;
	if (Ref.Kind == Input::EReferenceKind::Component)
	{
		Out = Out * Mesh.GetComponentTransform();
		return true;
	}
	USkeletalMeshComponent *Other = &Mesh;
	if (Ref.Kind != Input::EReferenceKind::SameTreeBone)
	{
		const FGuid *Id = Clip.ExternalIds.Find(Ref.Binding);
		UObject *O = Id ? Bound(Player, *Id) : nullptr;
		if (Ref.Kind == Input::EReferenceKind::ExternalBinding)
		{
			if (auto *A = Cast<AActor>(O))
			{
				Out = Out * A->GetActorTransform();
				return true;
			}
			if (auto *C = Cast<USceneComponent>(O))
			{
				Out = Out * C->GetComponentTransform();
				return true;
			}
			return false;
		}
		Other = Source::BoundMeshComponent(O);
	}
	if (!Other || Other->GetBoneIndex(Ref.Bone) == INDEX_NONE)
		return false;
	Out = Out * Other->GetBoneTransform(Ref.Bone);
	return true;
}
int32 PickVertex(const FSkeletalMeshLODRenderData &LOD, FSkinWeightVertexBuffer &Weights, int32 Bone)
{
	uint32 BestWeight = 0;
	int32 Best = INDEX_NONE;
	for (const auto &S : LOD.RenderSections)
	{
		const int32 Local = S.BoneMap.IndexOfByKey(FBoneIndexType(Bone));
		if (Local == INDEX_NONE)
			continue;
		for (uint32 V = S.BaseVertexIndex; V < S.BaseVertexIndex + S.NumVertices; ++V)
		{
			uint32 Offset, Count;
			Weights.GetVertexInfluenceOffsetCount(V, Offset, Count);
			const auto *Data = Weights.GetDataVertexBuffer();
			for (uint32 I = 0; I < Count; ++I)
			{
				if (Data->GetBoneIndex(Offset, Count, I) != uint32(Local))
					continue;
				const uint32 Weight = Data->GetBoneWeight(Offset, Count, I);
				if (Weight > BestWeight)
				{
					BestWeight = Weight;
					Best = V;
					if (Weight == 65535)
						return Best;
				}
			}
		}
	}
	return Best;
}
} // namespace
bool FCapture::Observe(ULevelSequencePlayer &Player, FFrameTime Tick, FJsonObject &Frame, AssetEdit::FIssue &Issue)
{
	TArray<TSharedPtr<FJsonValue>> Rows, Untouched, CollisionRows, CoverageRows;
	TSet<USkeletalMeshComponent *> Refreshed;
	TArray<TSharedPtr<FJsonValue>> Analysis;
	for (const FGuid &Id : AnimatedBindings)
		for (UObject *Object : Player.GetBoundObjects(FMovieSceneObjectBindingID(Id)))
			if (auto *Mesh = Source::BoundMeshComponent(Object); Mesh && !Refreshed.Contains(Mesh))
			{
				Mesh->RefreshBoneTransforms();
				Mesh->UpdateComponentToWorld();
				Mesh->MarkRenderDynamicDataDirty();
				Refreshed.Add(Mesh);
			}
	for (auto &Clip : Clips)
	{
		if (Clip.Objects) Clip.Objects->Observe(Player,Tick,Frame);
		Diagnostics::AppendPreview(Clip, Analysis);
		if (Clip.PreviewCoverage && Clip.Ticks.Contains(Tick.FloorToFrame()))
		{
			const auto& Scope=*Clip.PreviewCoverage;
			auto Range=MakeShared<FJsonObject>();
			Range->SetStringField(TEXT("binding"),Clip.Alias);
			Range->SetBoolField(TEXT("formal"),false);
			if (Clip.PhysicalReport)
			{
				const TSharedPtr<FJsonObject>* Resume=nullptr;
				if (Clip.PhysicalReport->TryGetObjectField(TEXT("history"),Resume))
					Range->SetObjectField(TEXT("physical_history"),*Resume);
				if (Clip.PhysicalReport->TryGetObjectField(TEXT("window"),Resume))
					Range->SetObjectField(TEXT("physical_window"),*Resume);
			}
			Range->SetStringField(TEXT("mode"),Scope.Support.Begin==Clip.Window.Begin && Scope.Support.End==Clip.Window.End ?
				TEXT("draft_window") : TEXT("draft_local"));
			if (!Scope.Expansion.IsEmpty()) Range->SetStringField(TEXT("expanded_for"),Scope.Expansion);
			Range->SetNumberField(TEXT("authored_start_s"),Clip.Window.Begin.AsDouble());
			Range->SetNumberField(TEXT("authored_end_s"),Clip.Window.End.AsDouble());
			Range->SetNumberField(TEXT("support_start_s"),Scope.Support.Begin.AsDouble());
			Range->SetNumberField(TEXT("support_end_s"),Scope.Support.End.AsDouble());
			Range->SetNumberField(TEXT("rate_numerator"),Clip.Rate.Numerator);
			Range->SetNumberField(TEXT("rate_denominator"),Clip.Rate.Denominator);
			Range->SetNumberField(TEXT("native_keys"),Clip.SolvedSamples);
			Range->SetNumberField(TEXT("witnesses"),Clip.WindowFrames);
			Range->SetNumberField(TEXT("solving_bones"),Scope.SolvingBones);
			Range->SetNumberField(TEXT("updated_bones"),Scope.UpdatedBones);
			Range->SetNumberField(TEXT("compressed_times"),Scope.CompressedTimes);
			Range->SetStringField(TEXT("optimization"),TEXT("interactive"));
			Range->SetNumberField(TEXT("accepted_improvements"),Scope.AcceptedImprovements);
			Range->SetNumberField(TEXT("max_hard_ratio"),Scope.MaxHard);
			Range->SetBoolField(TEXT("soft_measured"),Scope.SoftMeasured);
			Range->SetStringField(TEXT("motion_solver"),Clip.Solver);
			if (Clip.CurveReach) Range->SetObjectField(TEXT("formula_reach_before_compression"), Clip.CurveReach);
			Range->SetBoolField(TEXT("auto_avoidance"),Clip.AutoAvoidance);
			if (Clip.AutoAvoidance) Range->SetNumberField(TEXT("unmeasured_surfaces"),Scope.UnmeasuredSurfaces);
			Range->SetNumberField(TEXT("reused_playback_pairs"),Scope.ReusedPairs);
			Range->SetStringField(TEXT("compression_settings"),Scope.ExistingProfile ? TEXT("existing_output") : TEXT("new_bake"));
			Range->SetBoolField(TEXT("transient_playback_measured"),Scope.Compressed);
			CoverageRows.Add(MakeShared<FJsonValueObject>(Range));
		}
		if (const auto *At = Clip.CollisionTimes.Find(Tick.AsDecimal()))
		{
			const auto *Solved = Clip.CollisionSamples.Find(*At);
			const Collision::FGeometryReadback *Worst = nullptr;
			for (const auto &X : Clip.CollisionPlayback)
				if (X.At == *At && (X.Native > 0. || !X.Issue.IsEmpty()) && (!Worst || X.Native > Worst->Native))
					Worst = &X;
			if (Solved || Worst || !Clip.CollisionCoverage.IsEmpty() || Clip.TargetContactGapCm)
			{
				auto Log = MakeShared<FJsonObject>();
				Log->SetStringField(TEXT("binding"), Clip.Alias);
				Log->SetNumberField(TEXT("seconds"), At->AsDouble());
				if (Clip.TargetContactGapCm)
				{
					Log->SetNumberField(TEXT("target_gap_cm"), *Clip.TargetContactGapCm);
					TArray<TSharedPtr<FJsonValue>> GapRows;
					if (const auto* Gaps = Clip.TargetContactSamples.Find(*At))
						for (const auto& Gap : *Gaps)
						{
							auto Row = MakeShared<FJsonObject>();
							Row->SetStringField(TEXT("surface_a"), Gap.Side[0].Instance + TEXT(".") + Gap.Side[0].Region.ToString());
							Row->SetStringField(TEXT("surface_b"), Gap.Side[1].Instance + TEXT(".") + Gap.Side[1].Region.ToString());
							Row->SetNumberField(TEXT("gap_cm"), Gap.GapCm);
							Row->SetNumberField(TEXT("error_cm"), Gap.ErrorCm);
							const double Target = *Clip.TargetContactGapCm;
							Row->SetBoolField(TEXT("reached"), Target > 0. ? Gap.GapCm >= Target - Gap.ErrorCm :
							                 Gap.GapCm >= 0. && Gap.GapCm <= Gap.ErrorCm);
							GapRows.Add(MakeShared<FJsonValueObject>(Row));
						}
					Log->SetArrayField(TEXT("solved_contact_gaps"), MoveTemp(GapRows));
				}
				if (Solved)
				{
					if (const auto& F=Solved->Folds)
					{
						auto Row=MakeShared<FJsonObject>();
						Row->SetStringField(TEXT("surface_a"),Solved->FoldSurface[0].Region.ToString());
						Row->SetStringField(TEXT("surface_b"),Solved->FoldSurface[1].Region.ToString());
						Row->SetNumberField(TEXT("raw_length_cm"),F->RawCm);
						Row->SetNumberField(TEXT("accepted_length_cm"),F->AllowedCm);
						Row->SetNumberField(TEXT("effective_length_cm"),F->RawCm-F->AllowedCm);
						Row->SetNumberField(TEXT("reference_index_build_ms"),1000.*F->ReferenceBuildSeconds);
						Row->SetNumberField(TEXT("pair_classification_ms"),1000.*F->ClassificationSeconds);
                        Row->SetStringField(TEXT("physics_asset"),F->Index->PhysicsAsset());
                        Row->SetStringField(TEXT("skeletal_mesh"),Solved->FoldSurface[0].Asset);
                        Row->SetNumberField(TEXT("lod"),Solved->FoldSurface[0].Lod);
                        Row->SetStringField(TEXT("witness_space"),TEXT("world_cm"));
                        Row->SetNumberField(TEXT("nearest_patch_pairs"),F->NearestPatchPairs);
                        Row->SetNumberField(TEXT("nearest_search_ms"),1000.*F->NearestSeconds);
						if (F->SearchedBeyondFold)
						{
							Row->SetBoolField(TEXT("searched_beyond_accepted_crossing"),true);
                            Row->SetBoolField(TEXT("outside_search_complete"),F->NearestComplete);
							Row->SetNumberField(TEXT("surface_pair_distance_lower_cm"),0.);
							if (F->OutsideNearestCm)
							{
								Row->SetNumberField(TEXT("outside_feature_distance_cm"),*F->OutsideNearestCm);
								Row->SetNumberField(TEXT("outside_triangle_0"),F->NearestFaces.X);
								Row->SetNumberField(TEXT("outside_triangle_1"),F->NearestFaces.Y);
							}
						}
						const auto& W=F->Accepted.RawCm>0. ? F->Accepted : F->Retained;
						if (W.RawCm>0.)
						{
							Row->SetNumberField(TEXT("render_triangle_0"),W.Line.Face[0]);
							Row->SetNumberField(TEXT("render_triangle_1"),W.Line.Face[1]);
							Row->SetNumberField(TEXT("witness_raw_cm"),W.RawCm);
							Row->SetNumberField(TEXT("witness_accepted_cm"),W.AllowedCm);
                            auto Detail=MakeShared<FJsonObject>();
                            W.WriteWitness(*Detail,*F->Index,Solved->FoldOrigin);
                            Row->SetObjectField(TEXT("witness"),Detail);
                            if (W.ReferenceIntervals.Num()==1 && W.AllowedCm>0.)
                            {
                                Row->SetNumberField(TEXT("accepted_from_fraction"),W.ReferenceIntervals[0].From);
                                Row->SetNumberField(TEXT("accepted_to_fraction"),W.ReferenceIntervals[0].To);
                                Row->SetNumberField(TEXT("surface_path_upper_cm"),W.ReferenceIntervals[0].PathUpper);
                            }
						}
                        auto AddWitness=[&](const TCHAR* Name,const AnimationSurface::FFoldEvidence& E)
                        {
                            if (E.RawCm<=0.) return;
                            auto Detail=MakeShared<FJsonObject>();
                            E.WriteWitness(*Detail,*F->Index,Solved->FoldOrigin);
                            Row->SetObjectField(Name,Detail);
                        };
                        if (F->Accepted.RawCm>0.) AddWitness(TEXT("retained_witness"),F->Retained);
                        AddWitness(TEXT("partial_witness"),F->Partial);
						Log->SetObjectField(TEXT("adjacent_skin_fold_pair"),Row);
					}
					if (Solved->BeforeKnown) Log->SetNumberField(TEXT("before"), Solved->Before);
					Log->SetNumberField(TEXT("after"), Solved->After);
					if (Solved->Before > 0.)
					{
						Log->SetStringField(TEXT("surface_a"), Solved->Surface[0].Instance + TEXT(".") +
						                                           Solved->Surface[0].Region.ToString());
						Log->SetStringField(TEXT("surface_b"), Solved->Surface[1].Instance + TEXT(".") +
						                                           Solved->Surface[1].Region.ToString());
					}
					if (!Solved->Source.IsEmpty())
						Log->SetStringField(TEXT("reason"), Solved->Source);
				}
				const FString Coverage =
				    Solved && !Solved->Coverage.IsEmpty() ? Solved->Coverage : Clip.CollisionCoverage;
				if (!Coverage.IsEmpty())
					Log->SetStringField(TEXT("coverage"), Coverage);
				const auto *Range = Clip.CollisionRanges.FindByPredicate(
				    [&](const auto &X) { return X.Range.Contains(*At) && X.Status != Collision::EInterval::Excluded; });
				if (Range)
				{
					Log->SetStringField(TEXT("interval"), Range->Status == Collision::EInterval::Observed
					                                          ? TEXT("observed")
					                                          : TEXT("unconfirmed"));
					Log->SetStringField(TEXT("interval_source"), Range->Source);
				}
				else if (Clip.CollisionSampledRange && Clip.CollisionSampledRange->Contains(*At))
					Log->SetStringField(TEXT("interval"), TEXT("sampled only; no continuous world deformation bound"));
				if (Worst)
				{
					Log->SetStringField(TEXT("surface_a"), Worst->Side[0]->Id.Region.ToString());
					Log->SetStringField(TEXT("surface_b"), Worst->Side[1]->Id.Instance + TEXT(".") +
					                                           Worst->Side[1]->Id.Region.ToString() + TEXT(".") +
					                                           Worst->Side[1]->Id.Shape);
					if (Worst->Measured)
						Log->SetNumberField(TEXT("native_defect"), Worst->Native);
					else
						Log->SetStringField(TEXT("native_coverage"), Worst->Issue);
				}
				CollisionRows.Add(MakeShared<FJsonValueObject>(Log));
			}
		}
		const auto *Watches = Clip.Watch.Find(Tick.AsDecimal());
		if (!Watches)
			continue;
		auto *Mesh = Source::BoundMeshComponent(Bound(Player, Clip.Binding));
		auto Failure = [&](FString Why) {
			Issue = {TEXT("animation_preview_pose_unavailable"), MoveTemp(Why), {TEXT("bone_animation"), Clip.Alias}};
			return false;
		};
		if (!Mesh || Mesh->GetSkeletalMeshAsset() != Clip.Mesh.Get())
			return Failure(TEXT("The isolated player did not bind the selected native skeletal component."));

		if (const auto *Witness = Clip.Untouched.Find(Tick.AsDecimal()))
		{
			const int32 J = Mesh->GetBoneIndex(Witness->Bone);
			const auto Locals = Mesh->GetBoneSpaceTransformsView();
			if (!Locals.IsValidIndex(J))
				return Failure(TEXT("A preserved native track cannot be read on the rendered mesh."));
			auto W = MakeShared<FJsonObject>();
			W->SetStringField(TEXT("binding"), Clip.Alias);
			W->SetStringField(TEXT("bone"), Witness->Bone.ToString());
			W->SetObjectField(TEXT("saved_local"), Transform(Witness->Native));
			W->SetObjectField(TEXT("playback_local"), Transform(Locals[J]));
			Untouched.Add(MakeShared<FJsonValueObject>(W));
		}
		auto *Render = Clip.Mesh->GetResourceForRendering();
		auto *Skin = Render && Render->LODRenderData.Num() ? Mesh->GetSkinWeightBuffer(0) : nullptr;
		TArray<FMatrix44f> ToLocal;
		for (const auto &W : *Watches)
		{
			const int32 Bone = Mesh->GetBoneIndex(W.Bone);
			if (Bone == INDEX_NONE)
				return Failure(TEXT("The rendered mesh has no selected native bone."));
			const auto BoneWorld = Mesh->GetBoneTransform(Bone);
			const auto Anchor = W.Anchor * BoneWorld;
			FTransform Ref;
			const bool HaveRef=RefWorld(Player,Clip,W,*Mesh,Ref);
			if (!HaveRef && W.Goal.Mode==Input::EGoalMode::Exact)
				return Failure(TEXT("The target reference could not be measured on the playback instance."));
			auto Row = MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("binding"), Clip.Alias);
			Row->SetStringField(TEXT("bone"), W.Bone.ToString());
			Row->SetStringField(TEXT("action"), W.Action);
			Row->SetStringField(TEXT("channel"), W.Channel.ToString());
			Row->SetNumberField(TEXT("axes"), W.Axes);
			Row->SetObjectField(TEXT("bone_world"), Transform(BoneWorld));
			Row->SetObjectField(TEXT("saved_bone_world"), Transform(W.SavedBoneWorld));
			Row->SetObjectField(TEXT("track_bone_world"), Transform(W.TrackBoneWorld));
			TArray<TSharedPtr<FJsonValue>> Grid;
			for (const auto &Sample : W.SolveErrors)
			{
				auto Key = MakeShared<FJsonObject>();
				Key->SetNumberField(TEXT("seconds"), Sample.Key);
				Key->SetNumberField(TEXT("error"), Sample.Value);
				Grid.Add(MakeShared<FJsonValueObject>(Key));
			}
			Row->SetArrayField(TEXT("solver_samples"), Grid);
			Row->SetObjectField(TEXT("anchor_world"), Transform(Anchor));
			if (HaveRef) Row->SetObjectField(TEXT("reference_world"), Transform(Ref));
			if (W.ConfirmedAtSample)
				Row->SetObjectField(TEXT("confirmed_reference_world"), Transform(*W.ConfirmedAtSample));
			FVector4d Actual(0, 0, 0, 0);
			FVector E = FVector::ZeroVector;
			double Norm = 0;
			auto Desired=W.Desired;
			const TCHAR* Missing=nullptr;
			if (W.Channel==TEXT("position") && (W.Goal.Mode!=Input::EGoalMode::Exact || Input::Relation::Missing(W.Goal)))
			{
				Row->SetStringField(TEXT("mode"),Input::Relation::Name(W.Goal.Mode));
				Row->SetNumberField(TEXT("confidence"),W.Goal.Confidence);
				Row->SetStringField(TEXT("unit"),Input::Relation::Unit(W.Goal.Mode));
				Missing=HaveRef ? Input::Relation::Observe(W.Goal,Anchor,Ref,Actual) : TEXT("reference");
				if (!Missing && !Input::Relation::Normalize(W.Goal,Desired)) Missing=TEXT("undefined_direction");
				if (Input::Relation::Band(W.Goal))
				{
					if (W.Goal.bHasMin) Row->SetNumberField(TEXT("min_cm"),W.Goal.Min);
					if (W.Goal.bHasMax) Row->SetNumberField(TEXT("max_cm"),W.Goal.Max);
				}
				if (!Missing)
				{
					E=Input::Relation::Residual(W.Goal,Actual,Desired);
					for (int J=0; J<3; ++J) if (!(W.Axes&(1<<J))) E[J]=0.;
					Norm=E.Size();
				}
			}
			else if (W.Channel == TEXT("orientation"))
			{
				const auto Q = (Ref.GetRotation().Inverse() * Anchor.GetRotation()).GetNormalized();
				Actual = FVector4d(Q.X, Q.Y, Q.Z, Q.W);
				Norm = FMath::RadiansToDegrees(
				    Q.AngularDistance(FQuat(W.Desired.X, W.Desired.Y, W.Desired.Z, W.Desired.W)));
				Row->SetStringField(TEXT("unit"), TEXT("deg"));
			}
			else
			{
				const bool Scale = W.Channel == TEXT("scale");
				const FVector V = Scale ? Anchor.GetScale3D() * FTransform::GetSafeScaleReciprocal(Ref.GetScale3D())
				                        : Ref.GetRotation().UnrotateVector(Anchor.GetLocation() - Ref.GetLocation());
				Actual = FVector4d(V, 0.);
				for (int32 J = 0; J < 3; ++J)
					if (W.Axes & (1 << J))
					{
						if (Scale && (V[J] <= 0 || W.Desired[J] <= 0))
							return Failure(TEXT("Rendered ratio is nonpositive."));
						E[J] = Scale ? FMath::Loge(V[J] / W.Desired[J]) : V[J] - W.Desired[J];
					}
				Norm = E.Size();
				Row->SetStringField(TEXT("unit"), Scale ? TEXT("log_ratio") : TEXT("cm"));
			}
			if (!Input::Relation::Band(W.Goal)) Row->SetArrayField(TEXT("desired"),Values4(Desired));
			if (Missing) Row->SetStringField(TEXT("unavailable"),Missing);
			else
			{
				Row->SetArrayField(TEXT("actual"),Values4(Actual));
				Row->SetNumberField(TEXT("error"),Norm);
			}
			if (Skin && Skin->GetDataVertexBuffer()->GetWeightData())
			{
				auto Key = TPair<USkeletalMesh *, FName>(Clip.Mesh.Get(), W.Bone);
				int32 *Vertex = Vertices.Find(Key);
				const auto &LOD = Render->LODRenderData[0];
				if (!Vertex)
					Vertex = &Vertices.Add(Key, PickVertex(LOD, *Skin, Bone));
				if (*Vertex != INDEX_NONE)
				{
					if (ToLocal.IsEmpty())
						Mesh->GetCurrentRefToLocalMatrices(ToLocal, 0);
					const FVector P(
					    USkinnedMeshComponent::GetSkinnedVertexPosition(Mesh, *Vertex, LOD, *Skin, ToLocal));
					Row->SetNumberField(TEXT("lod"), 0);
					Row->SetNumberField(TEXT("vertex"), *Vertex);
					Row->SetArrayField(TEXT("skin_world_cm"),
					                   Values(Mesh->GetComponentTransform().TransformPosition(P)));
				}
			}
			if (!Row->HasField(TEXT("vertex")))
				Row->SetStringField(TEXT("skin_status"), TEXT("no CPU-readable LOD0 vertex weighted to this bone"));
			Rows.Add(MakeShared<FJsonValueObject>(Row));
		}
	}
	if (!CoverageRows.IsEmpty())
		Frame.SetArrayField(TEXT("bone_preview_coverage"), CoverageRows);
	if (!CollisionRows.IsEmpty())
		Frame.SetArrayField(TEXT("bone_collisions"), CollisionRows);
	if (!Analysis.IsEmpty())
		Frame.SetArrayField(TEXT("bone_motion_analysis"), MoveTemp(Analysis));
	if (!Untouched.IsEmpty())
		Frame.SetArrayField(TEXT("untouched_bones"), Untouched);
	if (!Clips.IsEmpty())
		Frame.SetArrayField(TEXT("bone_animation"), Rows);
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Preview
