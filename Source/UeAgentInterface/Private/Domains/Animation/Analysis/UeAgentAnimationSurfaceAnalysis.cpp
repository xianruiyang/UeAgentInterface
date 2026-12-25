#include "Domains/Animation/Analysis/UeAgentAnimationSurfaceAnalysis.h"
#include "Domains/Animation/Analysis/UeAgentAnimatedSurfaceGeometry.h"
#include "Domains/Animation/Analysis/UeAgentLocalOverlapEvents.h"
#include "Domains/Animation/Authoring/UeAgentAnimationAuthoringDocuments.h"

#include "Animation/AnimData/IAnimationDataModel.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimationPoseData.h"
#include "Animation/AttributesRuntime.h"
#include "Animation/Skeleton.h"
#include "AnimationRuntime.h"
#include "Async/ParallelFor.h"
#include "HAL/PlatformMemory.h"
#include "BoneContainer.h"
#include "BonePose.h"
#include "Components/SkeletalMeshComponent.h"
#include "Dom/JsonObject.h"
#include "Engine/SkeletalMesh.h"
#include "HAL/PlatformTime.h"
#include "Misc/MemStack.h"
#include "MeshDescription.h"
#include "RawIndexBuffer.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkinWeightVertexBuffer.h"
#include "UObject/StrongObjectPtr.h"
#include <cmath>
#include <limits>

namespace UE::UAI::AnimationSurface
{
namespace
{
    using Contract::FDiagnostic;
    bool Fail(FDiagnostic& Error, const TCHAR* Field, const FString& Reason)
    {
        Error = FDiagnostic::Failure(TEXT("animation_surface_analysis_failed"), Reason, TEXT("surface_analysis"));
        Error.PropertyPath = Field;
        return false;
    }

    bool ReadNumber(const FJsonObject& Params, const TCHAR* Name, double& Value, FDiagnostic& Error)
    {
        if (!Params.HasField(Name)) return true;
        if (!Params.HasTypedField<EJson::Number>(Name) || !Params.TryGetNumberField(Name, Value) || !FMath::IsFinite(Value))
            return Fail(Error, Name, FString::Printf(TEXT("%s must be a finite number."), Name));
        return true;
    }

    bool ReadFaces(const FSkeletalMeshLODRenderData& LOD, const FSkinWeightVertexBuffer& Weights,
        int32 BoneCount, TArray<FVector3f>& Reference, TArray<FFace>& Faces, TArray<FVertexSkin>& Skin, FDiagnostic& Error)
    {
        const auto& Positions = LOD.StaticVertexBuffers.PositionVertexBuffer;
        if (!Positions.GetVertexData() || !Weights.GetDataVertexBuffer()->GetWeightData() ||
            (Weights.GetVariableBonesPerVertex() && !Weights.GetLookupVertexBuffer()->GetLookupData()) ||
            Weights.GetNumVertices() != Positions.GetNumVertices() || !LOD.MultiSizeIndexContainer.IsIndexBufferValid())
            return Fail(Error, TEXT("lod"), TEXT("The selected render LOD has no readable positions, skin weights or index buffer."));
        const auto* Indices = LOD.MultiSizeIndexContainer.GetIndexBuffer();
        if (Indices->GetResourceDataSize() < int64(Indices->Num()) * LOD.MultiSizeIndexContainer.GetDataTypeSize())
            return Fail(Error, TEXT("lod"), TEXT("The selected render LOD index data is not CPU-resident."));
        Reference.Reserve(Positions.GetNumVertices());
        Skin.SetNum(Positions.GetNumVertices());
        for (uint32 V = 0; V < Positions.GetNumVertices(); ++V)
        {
            const FVector3f P = Positions.VertexPosition(V);
            if (P.ContainsNaN()) return Fail(Error, TEXT("lod"), TEXT("The selected LOD has a nonfinite reference vertex."));
            Reference.Add(P);
        }
        for (int32 S = 0; S < LOD.RenderSections.Num(); ++S)
        {
            const auto& Section = LOD.RenderSections[S];
            const uint64 EndVertex = uint64(Section.BaseVertexIndex) + Section.NumVertices;
            if (EndVertex > Positions.GetNumVertices() || uint64(Section.BaseIndex) + 3ull * Section.NumTriangles > uint64(Indices->Num()))
                return Fail(Error, TEXT("lod"), TEXT("A render section references vertices or indices outside the supplied LOD."));
            for (FBoneIndexType Bone : Section.BoneMap)
                if (Bone >= BoneCount) return Fail(Error, TEXT("skeletal_mesh"), TEXT("The LOD section bone map exceeds the reference skeleton."));
            // The engine skins all section vertices, including vertices not used by a visible face.
            for (uint32 V = Section.BaseVertexIndex; V < EndVertex; ++V)
                for (uint32 W = 0; W < Weights.GetMaxBoneInfluences(); ++W)
                {
                    const uint32 LocalBone = Weights.GetBoneIndex(V, W);
                    if (!Section.BoneMap.IsValidIndex(LocalBone))
                        return Fail(Error, TEXT("lod"), TEXT("A vertex references a bone outside its render section's bone map."));
                    const uint32 Weight = Weights.GetBoneWeight(V, W);
                    if (Weight)
                    {
                        Skin[V].Influences.Add({Section.BoneMap[LocalBone], Weight});
                        Skin[V].Sum += Weight;
                    }
                }
            if (!Section.IsValid()) continue;
            for (uint32 Tri = 0; Tri < Section.NumTriangles; ++Tri)
            {
                FIntVector V;
                TArray<TPair<int32, uint32>, TInlineAllocator<24>> BoneSums;
                for (int32 K = 0; K < 3; ++K)
                {
                    const uint32 Index = Indices->Get(Section.BaseIndex + 3 * Tri + K);
                    if (Index < Section.BaseVertexIndex || Index >= EndVertex)
                        return Fail(Error, TEXT("lod"), TEXT("A triangle vertex is outside its skinning section."));
                    V[K] = int32(Index);
                    if (!Skin[Index].Sum) return Fail(Error, TEXT("lod"), TEXT("A render triangle vertex has no skin weight."));
                    for (const auto& Influence : Skin[Index].Influences)
                    {
                        const uint32 Weight = Influence.Weight;
                        const int32 Bone = Influence.Bone;
                        auto* Found = BoneSums.FindByPredicate([Bone](const auto& Row){ return Row.Key == Bone; });
                        if (Found) Found->Value += Weight; else BoneSums.Emplace(Bone, Weight);
                    }
                }
                if (BoneSums.IsEmpty()) return Fail(Error, TEXT("lod"), TEXT("A triangle has no contributing skin weight."));
                auto Best = BoneSums[0];
                for (const auto& Sum : BoneSums)
                    if (Sum.Value > Best.Value || (Sum.Value == Best.Value && Sum.Key < Best.Key)) Best = Sum;
                Faces.Add({V, Best.Key, int32(Section.BaseIndex / 3 + Tri), S});
            }
        }
        return !Faces.IsEmpty() || Fail(Error, TEXT("lod"), TEXT("The requested render LOD contains no enabled triangles."));
    }

    FString MapSourceVertices(USkeletalMesh& Mesh, int32 LodIndex, const FSkeletalMeshLODRenderData& RenderLOD,
        const TArray<FVector3f>& Ref, const TArray<FVertexSkin>& Skin, TArray<int32>& Topology, int32& Recovered)
    {
        Topology.Reserve(Ref.Num());
        for (int32 I = 0; I < Ref.Num(); ++I) Topology.Add(I);
        const auto* Model = Mesh.GetImportedModel();
        if (!Model || !Model->LODModels.IsValidIndex(LodIndex)) return TEXT("none");
        const auto& LOD = Model->LODModels[LodIndex];
        const auto& Raw = LOD.GetRawPointIndices();
        if (LOD.NumVertices != uint32(Ref.Num()) || LOD.Sections.Num() != RenderLOD.RenderSections.Num()) return TEXT("none");
        const auto* Indices = RenderLOD.MultiSizeIndexContainer.GetIndexBuffer();
        if (LOD.IndexBuffer.Num() != Indices->Num()) return TEXT("none");
        for (int32 I = 0; I < Indices->Num(); ++I) if (LOD.IndexBuffer[I] != Indices->Get(I)) return TEXT("none");
        for (int32 S = 0; S < LOD.Sections.Num(); ++S)
        {
            const auto& A = LOD.Sections[S];
            const auto& B = RenderLOD.RenderSections[S];
            if (A.BaseVertexIndex != B.BaseVertexIndex || A.BaseIndex != B.BaseIndex || A.NumTriangles != B.NumTriangles ||
                A.SoftVertices.Num() != int32(B.NumVertices) || A.BoneMap != B.BoneMap) return TEXT("none");
            for (int32 I = 0; I < A.SoftVertices.Num(); ++I)
                if (A.SoftVertices[I].Position != Ref[B.BaseVertexIndex + I]) return TEXT("none");
        }
        // The builder records the matching original MeshDescription vertex as
        // well as the (possibly already split) source point of this built LOD.
        const auto* Description = LOD.MeshToImportVertexMap.Num() == Ref.Num() && Mesh.IsValidLODIndex(LodIndex) &&
            Mesh.HasMeshDescription(LodIndex) ? Mesh.GetMeshDescription(LodIndex) : nullptr;
        if (Description)
            for (int32 I=0; I<Ref.Num(); ++I)
            {
                const FVertexID Vertex(LOD.MeshToImportVertexMap[I]);
                if (LOD.MeshToImportVertexMap[I]<0 || !Description->IsVertexValid(Vertex) || Description->GetVertexPosition(Vertex)!=Ref[I])
                { Description=nullptr; break; }
            }
        if (!Description && Raw.Num() != Ref.Num()) return TEXT("none");
        // Preserve the native accumulation order as well as the global bone/weight pairs.
        TMultiMap<uint32,int32> Representatives;
        for (int32 I = 0; I < Ref.Num(); ++I)
        {
            const uint32 Source = Description ? uint32(LOD.MeshToImportVertexMap[I]) : Raw[I];
            if (Source > uint32(MAX_int32)) continue;
            auto Same = [&](int32 J)
            {
                if (Ref[I] != Ref[J] || Skin[I].Influences.Num() != Skin[J].Influences.Num()) return false;
                for (int32 K = 0; K < Skin[I].Influences.Num(); ++K)
                {
                    const auto& A = Skin[I].Influences[K]; const auto& B = Skin[J].Influences[K];
                    if (A.Bone != B.Bone || A.Weight != B.Weight) return false;
                }
                return true;
            };
            for (auto It = Representatives.CreateConstKeyIterator(Source); It; ++It)
                if (Same(It.Value())) { Topology[I] = It.Value(); ++Recovered; break; }
            if (Topology[I] == I) Representatives.Add(Source, I);
        }
        return Description ? TEXT("mesh_description_vertex") : TEXT("built_lod_source_point");
    }

    bool Skin(UAnimSequence& Sequence, const USkeletalMesh& Mesh, USkeletalMeshComponent& Holder,
        const FSkeletalMeshLODRenderData& LOD, const FSkinWeightVertexBuffer& Weights, const FBoneContainer& Bones,
        double Seconds, TArray<FVector3f>& Positions, TArray<FQuat>& Rotations, FDiagnostic& Error)
    {
        FMemMark Mark(FMemStack::Get());
        FCompactPose Pose;
        Pose.SetBoneContainer(&Bones);
        FBlendedCurve Curves;
        Curves.InitFrom(Bones);
        UE::Anim::FStackAttributeContainer Attributes;
        FAnimationPoseData Data(Pose, Curves, Attributes);
        FAnimExtractContext Context(Seconds, false);
        FCSPose<FCompactPose> ComponentPose;
        if (Sequence.IsValidAdditive())
        {
            Pose.ResetToAdditiveIdentity();
            Sequence.GetAnimationPose(Data, Context);
            FCompactPose Base;
            Base.SetBoneContainer(&Bones);
            FBlendedCurve BaseCurves;
            BaseCurves.InitFrom(Bones);
            UE::Anim::FStackAttributeContainer BaseAttributes;
            FAnimationPoseData BaseData(Base, BaseCurves, BaseAttributes);
            Sequence.GetAdditiveBasePose(BaseData, Context);
            FAnimationRuntime::AccumulateAdditivePose(BaseData, Data, 1.f, Sequence.GetAdditiveAnimType());
            Base.NormalizeRotations();
            ComponentPose.InitPose(MoveTemp(Base));
        }
        else
        {
            Pose.ResetToRefPose();
            Sequence.GetAnimationPose(Data, Context);
            ComponentPose.InitPose(MoveTemp(Pose));
        }
        const auto& InverseRef = Mesh.GetRefBasesInvMatrix();
        TArray<FMatrix44f> Matrices;
        Matrices.Reserve(InverseRef.Num());
        for (int32 I = 0; I < InverseRef.Num(); ++I)
        {
            const auto Compact = Bones.MakeCompactPoseIndex(FMeshPoseBoneIndex(I));
            if (Compact == INDEX_NONE) return Fail(Error, TEXT("skeletal_mesh"), TEXT("A required mesh bone is absent from the evaluated compact pose."));
            const auto& Transform=ComponentPose.GetComponentSpaceTransform(Compact);
            Rotations[I]=Transform.GetRotation();
            Matrices.Add(InverseRef[I] * FMatrix44f(Transform.ToMatrixWithScale()));
        }
        USkinnedMeshComponent::ComputeSkinnedPositions(&Holder, Positions, Matrices, LOD, Weights);
        if (Positions.Num() != LOD.GetNumVertices() || Positions.ContainsByPredicate([](const FVector3f& P){ return P.ContainsNaN(); }))
            return Fail(Error, TEXT("skeletal_mesh"), TEXT("Native CPU skinning did not return a finite position for every render vertex."));
        return true;
    }

    // Locate both sides of exactly the same point on the two *posed*
    // triangles. Inverting a single bone at that pose loses the skin blend.
    struct FMaterialWitness
    {
        struct FSide
        {
            int32 Bone=INDEX_NONE;
            double Share=0.,Radius=0.;
            FVector Local=FVector::ZeroVector;
            FVector Normal=FVector::ZeroVector;
        } A,B;
        FVector Direction=FVector::ZeroVector;

        void Observe(const FGroup& G,const FSurface& Surface,const TArray<FVector3f>& Reference,
            const TArray<FVector3f>& Positions,const USkeletalMesh& Mesh,const FStaticMeshVertexBuffer& Render,
            TConstArrayView<FQuat> Rotations)
        {
            auto Sample=[&](int32 Id, FSide& Side)
            {
                const auto V=Surface.Face(Id).Vertices;
                const FVector X(Positions[V.X]),Y(Positions[V.Y]),Z(Positions[V.Z]);
                if ((Y-X).Cross(Z-X).SizeSquared()<=0.) return;
                const auto Bary=FSurface::Barycentric(X,Y,Z,G.Witness);
                if (Bary.ContainsNaN() || Bary.GetMin() < -1.e-5) return;
                FBoneScores Shares;
                Surface.AddBoneScores(Id,Bary,1.,Shares);
                for (const auto& Influence : Shares)
                {
                    if (Influence.Value>Side.Share || (Influence.Value==Side.Share && Influence.Key<Side.Bone))
                    {
                        Side.Bone=Influence.Key;
                        Side.Share=Influence.Value;
                    }
                }
                if (Side.Bone==INDEX_NONE) return;
                const FVector P(Reference[V.X]),Q(Reference[V.Y]),R(Reference[V.Z]);
                const FVector Rest=P*Bary.X+Q*Bary.Y+R*Bary.Z;
                Side.Local=FVector(Mesh.GetRefBasesInvMatrix()[Side.Bone].TransformPosition(FVector3f(Rest)));
                Side.Radius=FMath::Max3((P-Rest).Size(),(Q-Rest).Size(),(R-Rest).Size());
                if (Render.GetNumVertices()!=uint32(Reference.Num()) || !Render.GetTangentData()) return;
                const FVector N=FVector(Render.VertexTangentZ(V.X))+FVector(Render.VertexTangentZ(V.Y))+FVector(Render.VertexTangentZ(V.Z));
                const double Sign=(Q-P).Cross(R-P).GetSafeNormal().Dot(N.GetSafeNormal());
                if (FMath::Abs(Sign)>UE_DOUBLE_KINDA_SMALL_NUMBER)
                    Side.Normal=(Y-X).Cross(Z-X).GetSafeNormal()*(Sign<0. ? -1. : 1.);
            };
            Sample(G.A,A);
            Sample(G.B,B);
            // Opposing rendered normals give a candidate separating axis.
            // Same-owner folds and ambiguous normals need individual review.
            if (A.Bone!=B.Bone && Rotations.IsValidIndex(B.Bone) && A.Normal.Dot(B.Normal)<0.)
                Direction=Rotations[B.Bone].UnrotateVector((B.Normal-A.Normal).GetSafeNormal());
        }
        void Write(FJsonObject& W,const FReferenceSkeleton& Skeleton) const;
    };

    struct FEvent
    {
        FIntVector Key;
        int32 Start = 0, End = 0, Peak = 0;
        FGroup PeakGroup;
        FMaterialWitness Material;
    };

    bool Stronger(const FEvent& A, const FEvent& B)
    {
        if (A.PeakGroup.Sum != B.PeakGroup.Sum) return A.PeakGroup.Sum > B.PeakGroup.Sum;
        if (A.Start != B.Start) return A.Start < B.Start;
        if (A.Key.X != B.Key.X) return A.Key.X < B.Key.X;
        return A.Key.Y < B.Key.Y;
    }

    TArray<TSharedPtr<FJsonValue>> PointJson(const FVector3d& P)
    {
        return {MakeShared<FJsonValueNumber>(P.X), MakeShared<FJsonValueNumber>(P.Y), MakeShared<FJsonValueNumber>(P.Z)};
    }

    void FMaterialWitness::Write(FJsonObject& W,const FReferenceSkeleton& Skeleton) const
    {
        if (A.Bone==INDEX_NONE || B.Bone==INDEX_NONE) return;
        auto Row=MakeShared<FJsonObject>();
        Row->SetStringField(TEXT("from_bone"),Skeleton.GetBoneName(A.Bone).ToString());
        Row->SetStringField(TEXT("target_bone"),Skeleton.GetBoneName(B.Bone).ToString());
        Row->SetNumberField(TEXT("from_skin_share"),A.Share);
        Row->SetNumberField(TEXT("target_skin_share"),B.Share);
        Row->SetArrayField(TEXT("from_cm"),PointJson(A.Local));
        Row->SetArrayField(TEXT("target_cm"),PointJson(B.Local));
        Row->SetNumberField(TEXT("face_radius_cm"),FMath::Max(A.Radius,B.Radius));
        if (!Direction.IsNearlyZero()) Row->SetArrayField(TEXT("direction"),PointJson(Direction));
        W.SetObjectField(TEXT("material_hint"),Row);
    }

    TSharedPtr<FJsonObject> FoldWitness(const FFoldEvidence& E,double Frame,const FReferenceFolds& Index)
    {
        auto R=MakeShared<FJsonObject>();
        R->SetNumberField(TEXT("frame"),Frame);
        E.WriteWitness(*R,Index);
        return R;
    }

    struct FRelativeVolumePose
    {
        double Frame=INDEX_NONE, OverlapLower=0, OverlapUpper=0, OccupiedLower=0, OccupiedUpper=0;
        double PercentLower=0, PercentUpper=0;
        FRelativeVolumePose()=default;
        FRelativeVolumePose(double InFrame,const FVolumeSample& V)
            :Frame(InFrame),OverlapLower(V.Lower),OverlapUpper(V.Upper),
             OccupiedLower(V.OccupiedLower),OccupiedUpper(V.OccupiedUpper)
        {
            if (OccupiedLower<=0.) return;
            // Keep directed bounds through division, scaling and the public
            // six-decimal percentage representation. Preserve exact zero.
            constexpr double ScaledPercent=100.e6;
            if (OverlapLower>0.)
            {
                const double Ratio=std::nextafter(OverlapLower/OccupiedUpper,0.);
                PercentLower=FMath::FloorToDouble(std::nextafter(Ratio*ScaledPercent,0.))/1.e6;
            }
            if (OverlapUpper>=OccupiedLower) PercentUpper=100.;
            else if (OverlapUpper>0.)
            {
                const double Inf=std::numeric_limits<double>::infinity();
                const double Ratio=std::nextafter(OverlapUpper/OccupiedLower,Inf);
                PercentUpper=FMath::Min(100.,FMath::CeilToDouble(std::nextafter(Ratio*ScaledPercent,Inf))/1.e6);
            }
        }
        void Write(FJsonObject& Row) const
        {
            Row.SetNumberField(TEXT("frame"),Frame);
            Row.SetNumberField(TEXT("lower_cm3"),OverlapLower);
            Row.SetNumberField(TEXT("upper_cm3"),OverlapUpper);
            Row.SetNumberField(TEXT("occupied_lower_cm3"),OccupiedLower);
            Row.SetNumberField(TEXT("occupied_upper_cm3"),OccupiedUpper);
            Row.SetStringField(TEXT("percent_status"),OccupiedLower>0. ? TEXT("available") : TEXT("occupied_volume_not_proven_positive"));
            if (OccupiedLower>0.)
            {
                Row.SetNumberField(TEXT("lower_percent"),PercentLower);
                Row.SetNumberField(TEXT("upper_percent"),PercentUpper);
            }
        }
    };

    TArray<int32> RankedBoneKeys(const FBoneScores& Scores)
    {
        TArray<int32> Keys;
        Scores.GetKeys(Keys);
        Keys.Sort([&](int32 A, int32 B){ return Scores[A] == Scores[B] ? A < B : Scores[A] > Scores[B]; });
        return Keys;
    }

    TSharedRef<FJsonObject> RankedBones(const FBoneScores& Scores, const FReferenceSkeleton& Skeleton, const TCHAR* Unit)
    {
        const TArray<int32> Keys=RankedBoneKeys(Scores);
        double Total = 0;
        for (int32 K : Keys) Total += Scores[K];
        TArray<TSharedPtr<FJsonValue>> Rows;
        for (int32 I=0; I<FMath::Min(Keys.Num(),6); ++I)
        {
            const int32 K = Keys[I];
            auto Row = MakeShared<FJsonObject>();
            Row->SetStringField(TEXT("bone"),Skeleton.GetBoneName(K).ToString());
            Row->SetNumberField(TEXT("score"), Scores[K]);
            Row->SetNumberField(TEXT("fraction"), Total > 0 ? Scores[K]/Total : 0);
            Rows.Add(MakeShared<FJsonValueObject>(Row));
        }
        auto Object = MakeShared<FJsonObject>();
        Object->SetStringField(TEXT("unit"), Unit);
        Object->SetNumberField(TEXT("total_score"), Total);
        Object->SetArrayField(TEXT("top_bones"), MoveTemp(Rows));
        return Object;
    }
}

void FFoldEvidence::WriteWitness(FJsonObject& Row,const FReferenceFolds& Index,const FVector& Origin) const
{
    Row.SetNumberField(TEXT("raw_length_cm"),RawCm);
    Row.SetNumberField(TEXT("accepted_length_cm"),AllowedCm);
    Row.SetArrayField(TEXT("start_cm"),PointJson(Origin+Line.End[0]));
    Row.SetArrayField(TEXT("end_cm"),PointJson(Origin+Line.End[1]));
    Row.SetNumberField(TEXT("triangle_a"),Line.Face[0]); Row.SetNumberField(TEXT("triangle_b"),Line.Face[1]);
    for (int Side=0; Side<2; ++Side)
    {
        TArray<TSharedPtr<FJsonValue>> Bary;
        for (int K=0; K<2; ++K)
            Bary.Add(MakeShared<FJsonValueArray>(PointJson(Line.Bary[Side][K])));
        Row.SetArrayField(Side ? TEXT("barycentric_b") : TEXT("barycentric_a"),MoveTemp(Bary));
    }
    Row.SetNumberField(TEXT("effective_length_cm"),RawCm-AllowedCm);
    TArray<TSharedPtr<FJsonValue>> Intervals;
    for (const auto& Segment:ReferenceIntervals)
    {
        auto J=MakeShared<FJsonObject>();
        J->SetNumberField(TEXT("from_fraction"),Segment.From);
        J->SetNumberField(TEXT("to_fraction"),Segment.To);
        J->SetStringField(TEXT("classification"),ReferenceFoldName(Segment.Reason));
        for (int S=0;S<2;++S)
        {
            if (Segment.Shape[S]==INDEX_NONE) continue;
            J->SetStringField(S?TEXT("shape_b"):TEXT("shape_a"),Index.ShapeName(Segment.Shape[S]));
            J->SetNumberField(S?TEXT("half_thickness_b_cm"):TEXT("half_thickness_a_cm"),Segment.HalfThickness[S]);
        }
        if (Segment.Reason==EReferenceFold::Accepted)
            J->SetNumberField(TEXT("surface_path_upper_cm"),Segment.PathUpper);
        Intervals.Add(MakeShared<FJsonValueObject>(J));
    }
    Row.SetStringField(TEXT("classification"),ReferenceIntervals.Num()==1 ?
        ReferenceFoldName(ReferenceIntervals[0].Reason):TEXT("partitioned_reference_line"));
    Row.SetArrayField(TEXT("intervals"),MoveTemp(Intervals));
}

bool ReadSurfaceLOD(USkeletalMesh& Mesh,int32 LODIndex,TArray<FVector3f>& Reference,TArray<FFace>& Faces,
    TArray<FVertexSkin>& Skin,TArray<int32>& Topology,FDiagnostic& Error,const FSkinWeightVertexBuffer* ObservedWeights)
{
    const auto* Render=Mesh.GetResourceForRendering();
    if(!Render || !Render->LODRenderData.IsValidIndex(LODIndex)) return Fail(Error,TEXT("lod"),TEXT("The native skeletal mesh render LOD is unavailable."));
    const auto& LOD=Render->LODRenderData[LODIndex];
    const auto* Weights=ObservedWeights?ObservedWeights:LOD.GetSkinWeightVertexBuffer();
    const int32 Count=Mesh.GetRefBasesInvMatrix().Num();
    if(!Weights || Count<=0 || Count>Mesh.GetRefSkeleton().GetNum()) return Fail(Error,TEXT("skeletal_mesh"),TEXT("Native skin weights or inverse bind transforms are unavailable."));
    if(!ReadFaces(LOD,*Weights,Count,Reference,Faces,Skin,Error)) return false;
    int32 Recovered=0;
    MapSourceVertices(Mesh,LODIndex,LOD,Reference,Skin,Topology,Recovered);
    return true;
}
bool Analyze(const FJsonObject& Params, TFunctionRef<bool()> Cancelled, FJsonObject& Result, FDiagnostic& Error)
{
    const double AnalysisStart = FPlatformTime::Seconds();
    using namespace UeAgentAnimationAuthoring;
    FString SequencePath, MeshPath;
    Params.TryGetStringField(TEXT("sequence"), SequencePath);
    Params.TryGetStringField(TEXT("skeletal_mesh"), MeshPath);
    UAnimSequence* Sequence = Cast<UAnimSequence>(LoadAsset(EAssetKind::AnimSequence, SequencePath));
    if (!Sequence || !Sequence->GetDataModel() || !Sequence->GetSkeleton())
        return Fail(Error, TEXT("sequence"), TEXT("Select an AnimSequence with an animation data model and skeleton."));
    USkeletalMesh* Mesh = Cast<USkeletalMesh>(LoadAsset(EAssetKind::SkeletalMesh, MeshPath));
    if (!Mesh || !Mesh->GetSkeleton() || !Mesh->GetSkeleton()->IsCompatibleForEditor(Sequence->GetSkeleton()))
        return Fail(Error, TEXT("skeletal_mesh"), TEXT("Select a SkeletalMesh with a skeleton compatible with this sequence."));
    const auto* Render = Mesh->GetResourceForRendering();
    double LodNumber = -1, Start = 0, End = Sequence->GetDataModel()->GetNumberOfFrames(), Step = 1, Limit = 12, Tol = FReferenceFolds::ReferenceToleranceCm;
    double VolumeError = 1., Refinements = 2048;
    const double LastFrame = End;
    const auto Rate = Sequence->GetDataModel()->GetFrameRate();
    if (!ReadNumber(Params, TEXT("lod"), LodNumber, Error) || !ReadNumber(Params, TEXT("start_frame"), Start, Error) ||
        !ReadNumber(Params, TEXT("end_frame"), End, Error) || !ReadNumber(Params, TEXT("step_frames"), Step, Error) ||
        !ReadNumber(Params, TEXT("event_limit"), Limit, Error) || !ReadNumber(Params, TEXT("tolerance_cm"), Tol, Error) ||
        !ReadNumber(Params,TEXT("volume_error_cm3"), VolumeError, Error) ||
        !ReadNumber(Params,TEXT("volume_max_refinements"), Refinements, Error)) return false;
    if (VolumeError <= 0) return Fail(Error,TEXT("volume_error_cm3"),TEXT("Use a positive target interval width in cubic centimeters."));
    if (Refinements < 0 || Refinements > MAX_int32 || Refinements != FMath::FloorToDouble(Refinements))
        return Fail(Error,TEXT("volume_max_refinements"),TEXT("Use a nonnegative integer refinement budget per sampled pose."));
    if (!Render || LodNumber < 0 || LodNumber >= Render->LODRenderData.Num() || LodNumber != FMath::FloorToDouble(LodNumber))
        return Fail(Error, TEXT("lod"), TEXT("Supply an existing integer render LOD index for the selected skeletal mesh."));
    if (Rate.Numerator <= 0 || Rate.Denominator <= 0)
        return Fail(Error, TEXT("sequence"), TEXT("The animation data model must have a positive frame rate."));
    if (Start < 0 || Start > LastFrame)
        return Fail(Error, TEXT("start_frame"), FString::Printf(TEXT("Use a start frame within 0 through %.0f."), LastFrame));
    if (End < Start || End > LastFrame)
        return Fail(Error, TEXT("end_frame"), FString::Printf(TEXT("Use an end frame within %.12g through %.0f."), Start, LastFrame));
    if (Step <= 0 || (End - Start) / Step > MAX_int32 - 1)
        return Fail(Error, TEXT("step_frames"), TEXT("Use a positive finite frame step with a representable sample count."));
    if (Limit < 0 || Limit > MAX_int32 || Limit != FMath::FloorToDouble(Limit))
        return Fail(Error, TEXT("event_limit"), TEXT("Use a nonnegative integer event count per measurement kind."));
    if (Tol <= 0) return Fail(Error, TEXT("tolerance_cm"), TEXT("Use a positive geometric tolerance in centimeters."));
    const auto& LOD = Render->LODRenderData[int32(LodNumber)];
    const auto* Weights = LOD.GetSkinWeightVertexBuffer();
    const auto& Skeleton = Mesh->GetRefSkeleton();
    const int32 NumInverse = Mesh->GetRefBasesInvMatrix().Num();
    if (!Weights || NumInverse <= 0 || NumInverse > Skeleton.GetNum())
        return Fail(Error, TEXT("skeletal_mesh"), TEXT("The selected mesh is missing its inverse bind transforms or LOD skin weights."));
    TArray<FFace> Faces;
    TArray<FVector3f> Reference;
    TArray<FVertexSkin> VertexSkin;
    TArray<int32> Topology;
    int32 Recovered = 0;
    if (!ReadFaces(LOD, *Weights, NumInverse, Reference, Faces, VertexSkin, Error)) return false;
    const FString SourceMapping = MapSourceVertices(*Mesh,int32(LodNumber),LOD,Reference,VertexSkin,Topology,Recovered);
    FSurface Surface(MoveTemp(Faces), Reference, MoveTemp(VertexSkin), MoveTemp(Topology));
    const auto Shapes=FReferenceFoldShapes::Capture(*Mesh,Mesh->GetPhysicsAsset(),{},Cancelled);
    const auto Index=FReferenceFolds::Build(Surface,Reference,Shapes,Tol,Cancelled);
    if (!Index) return Fail(Error,TEXT("sequence"),TEXT("Reference surface preparation was cancelled."));
    Surface.SetReferenceFolds(Index);
    FMemMark Mark(FMemStack::Get());
    TArray<FBoneIndexType> Indices;
    for (int32 I = 0; I < Skeleton.GetNum(); ++I) Indices.Add(FBoneIndexType(I));
    FBoneContainer Bones;
    Bones.InitializeTo(Indices, UE::Anim::FCurveFilterSettings(UE::Anim::ECurveFilterMode::DisallowAll), *Mesh);
    // A just-loaded sequence can expose the raw authoring pose until its
    // pending compression is installed. Follow the native motion reader:
    // finish only this sequence, once, before measuring the playback mesh.
    const bool ReadyAtLoad=Sequence->IsCompressedDataValid();
    const double SettleStart=FPlatformTime::Seconds();
    Sequence->WaitOnExistingCompression();
    const double SettleSeconds=FPlatformTime::Seconds()-SettleStart;
    const bool ReadyForScan=Sequence->IsCompressedDataValid();
    // The base-class CPU skinning helper reads the mesh and supplied matrices. No actor, world or animation instance.
    TStrongObjectPtr<USkeletalMeshComponent> Holder(NewObject<USkeletalMeshComponent>(GetTransientPackage()));
    // Use the component setter so the editor's skinned-asset cache is
    // notified before ComputeSkinnedPositions queries the transient mesh.
    Holder->SetSkeletalMesh(Mesh, false);
    int32 Intervals = FMath::CeilToInt((End - Start) / Step);
    if (Intervals > 1 && Start + (Intervals - 1) * Step >= End) --Intervals;
    auto FrameAt = [&](int32 I){ return I == Intervals ? End : FMath::Min(Start + I * Step, End); };
    double SkinSeconds = 0, RefitSeconds = 0, TraversalSeconds = 0;
    // The engine pose reader and component stay on the game thread. Each
    // lane has its own mutable bounds, normal cache and traversal workspace.
    // Only the completed, read-only reference fold index is shared.
    struct FScanLane
    {
        TUniquePtr<FSurface> Scratch;
        TArray<FVector3f> Points;
        TArray<FQuat> JointRotations;
        FSample Sample;
        bool Complete = false;
    };
    // Bound the number of copies by *mesh* size, never by clip length.
    // Include a reserve for the candidate list, per-face volume cuts and
    // the posed vertex buffer. A single scan always remains available.
    const uint64 LaneBytes = 512ull * Surface.NumFaces() + 192ull * Reference.Num()
        + sizeof(FQuat)*uint64(NumInverse) + (1ull << 20);
    const uint64 Budget = FMath::Min<uint64>(256ull << 20, FPlatformMemory::GetStats().AvailablePhysical / 12);
    const int32 Lanes = FMath::Min3(Intervals+1,
        1 + FTaskGraphInterface::Get().GetNumWorkerThreads(),
        1 + int32(FMath::Min<uint64>(7, Budget/LaneBytes)));
    TArray<FScanLane> Batch;
    Batch.SetNum(Lanes);
    for (int32 Slot=0; Slot<Lanes; ++Slot)
    {
        if (Cancelled()) return Fail(Error, TEXT("sequence"), TEXT("The surface analysis was cancelled."));
        if (Slot) Batch[Slot].Scratch = MakeUnique<FSurface>(Surface);
        Batch[Slot].JointRotations.SetNumUninitialized(NumInverse);
    }
    double ScanWallSeconds = 0.;
    TMap<FIntVector, FEvent> Active;
    struct FFoldRow { FFoldTotals Values; double AcceptedAt=0.,RetainedAt=0.; };
    TMap<FIntPoint,FFoldRow> FoldRows;
    int64 RawCrossings=0, AllowedPairSamples=0;
    double RawCm=0.,AllowedCm=0.,FoldSeconds=0.;
    FBoneScores AllLines;
    FVolumeSample PeakVolume;
    FRelativeVolumePose UpperVolumePose, PeakPercentLower, PeakPercentUpper;
    int32 WithPercent=0;
    struct FVolumeRun
    {
        int32 Start=INDEX_NONE, End=INDEX_NONE, Confirmed=0;
        double Lower=0, Upper=0;
    };
    FVolumeRun Run;
    TArray<FVolumeRun> VolumeRuns;
    int64 RunCount=0;
    auto FinishVolumeRun = [&]()
    {
        if (Run.Start==INDEX_NONE) return;
        ++RunCount;
        if (Limit>0)
        {
            auto StrongerRun=[](const FVolumeRun& A,const FVolumeRun& B)
            {
                if (A.Lower!=B.Lower) return A.Lower>B.Lower;
                if (A.Upper!=B.Upper) return A.Upper>B.Upper;
                return A.Start<B.Start;
            };
            if (VolumeRuns.Num()<Limit || StrongerRun(Run,VolumeRuns.Last()))
            {
                if (VolumeRuns.Num()>=Limit) VolumeRuns.Pop();
                VolumeRuns.Add(Run); VolumeRuns.Sort(StrongerRun);
            }
        }
        Run=FVolumeRun();
    };
    double VolumeSeconds = 0, LocalSeconds=0, MaxUpper = 0, Widest = 0;
    FLocalEventHistory LocalHistory{int32(Limit)};
    int32 PeakFrame = INDEX_NONE, UpperFrame = INDEX_NONE, WithVolume = 0, WithinError = 0, CompletePoses = 0;
    int32 MinEligible = Surface.ClosedCount;
    int64 DegenerateShellSamples = 0, SeparatedSeamSamples = 0, SaturatedFaceSamples = 0;
    TArray<FEvent> Top[2];
    int64 EventCount[2]{}, Crossings = 0, Coplanar = 0, Contacts = 0, Candidates = 0, Degenerates = 0;
    auto Finish = [&](const FEvent& E)
    {
        const int32 Kind = E.Key.Z;
        ++EventCount[Kind];
        auto& Best = Top[Kind];
        if (Limit == 0 || (Best.Num() >= Limit && !Stronger(E, Best.Last()))) return;
        if (Best.Num() >= Limit) Best.Pop();
        Best.Add(E); Best.Sort(Stronger);
    };
    const double SetupSeconds = FPlatformTime::Seconds() - AnalysisStart;
    for (int32 I=0; I<=Intervals; ++I)
    {
        const int32 Slot=I%Lanes;
        if (!Slot)
        {
            const int32 Count=FMath::Min(Lanes,Intervals-I+1);
            for (int32 J=0; J<Count; ++J)
            {
                if (Cancelled()) return Fail(Error, TEXT("sequence"), TEXT("The surface analysis was cancelled."));
                auto& Lane=Batch[J];
                Lane.Sample = FSample{};
                const double SkinStart = FPlatformTime::Seconds();
                if (!Skin(*Sequence,*Mesh,*Holder.Get(),LOD,*Weights,Bones,FrameAt(I+J)*Rate.AsInterval(),
                    Lane.Points,Lane.JointRotations,Error)) return false;
                SkinSeconds += FPlatformTime::Seconds()-SkinStart;
            }
            const double ScanStart=FPlatformTime::Seconds();
            ParallelFor(TEXT("UaiSequenceSurface"),Count,1,[&](int32 J)
            {
                auto& Lane=Batch[J];
                auto& Reader=J ? *Lane.Scratch : Surface;
                Lane.Complete=Reader.Scan(Lane.Points,Tol,VolumeError,int32(Refinements),Cancelled,Lane.Sample);
            },EParallelForFlags::Unbalanced);
            ScanWallSeconds += FPlatformTime::Seconds()-ScanStart;
        }
        // Preserve chronological ties, event continuity, the exact pose for
        // each material witness, and the original reduction order.
        auto& Lane=Batch[Slot];
        if (!Lane.Complete || Cancelled()) return Fail(Error, TEXT("sequence"), TEXT("The surface analysis was cancelled."));
        const auto& Positions=Lane.Points;
        const auto& Rotations=Lane.JointRotations;
        auto& Sample=Lane.Sample;
        VolumeSeconds += Sample.VolumeSeconds;
        RawCrossings+=Sample.Folds.RawPairs; RawCm+=Sample.Folds.RawCm; AllowedPairSamples+=Sample.Folds.AllowedPairs;
        AllowedCm+=Sample.Folds.AllowedCm; FoldSeconds+=Sample.FoldSeconds;
        for (const auto& Entry:Sample.FoldsByBone)
        {
            auto& Row=FoldRows.FindOrAdd(Entry.Key); auto& V=Row.Values; const auto& G=Entry.Value;
            V.RawPairs+=G.RawPairs; V.AllowedPairs+=G.AllowedPairs; V.RawCm+=G.RawCm; V.AllowedCm+=G.AllowedCm;
            if (G.Accepted.AllowedCm>V.Accepted.AllowedCm) { V.Accepted=G.Accepted; Row.AcceptedAt=FrameAt(I); }
            if (G.Retained.RawCm-G.Retained.AllowedCm>V.Retained.RawCm-V.Retained.AllowedCm)
            { V.Retained=G.Retained; Row.RetainedAt=FrameAt(I); }
        }
        LocalSeconds+=Sample.LocalSeconds;
        LocalHistory.Advance(FrameAt(I),Sample.LocalEvents);
        const auto& V = Sample.Volume;
        DegenerateShellSamples += V.DegenerateShells;
        SeparatedSeamSamples += V.SeparatedSeams;
        SaturatedFaceSamples += V.SaturatedFaces;
        MinEligible = FMath::Min(MinEligible,V.Eligible);
        if (V.Eligible && V.Upper>0)
        {
            if (Run.Start==INDEX_NONE) Run.Start=I;
            Run.End=I;
            Run.Confirmed+=int32(V.Lower>0);
            Run.Lower=FMath::Max(Run.Lower,V.Lower); Run.Upper=FMath::Max(Run.Upper,V.Upper);
        }
        else FinishVolumeRun();
        if (V.Eligible)
        {
            ++WithVolume;
            if (V.Eligible == Surface.ShellCount) ++CompletePoses;
            if (V.Upper - V.Lower <= VolumeError) ++WithinError;
            Widest = FMath::Max(Widest,V.Upper-V.Lower);
            const FRelativeVolumePose Relative(FrameAt(I),V);
            if (Relative.OccupiedLower>0.)
            {
                ++WithPercent;
                if (WithPercent==1 || Relative.PercentLower>PeakPercentLower.PercentLower)
                    PeakPercentLower=Relative;
                if (WithPercent==1 || Relative.PercentUpper>PeakPercentUpper.PercentUpper)
                    PeakPercentUpper=Relative;
            }
            if (UpperFrame == INDEX_NONE || V.Upper > MaxUpper) { UpperFrame = I; MaxUpper = V.Upper; UpperVolumePose=Relative; }
            if (PeakFrame == INDEX_NONE || V.Lower > PeakVolume.Lower || (V.Lower == PeakVolume.Lower && V.Upper > PeakVolume.Upper))
            { PeakFrame = I; PeakVolume = V; }
        }
        RefitSeconds += Sample.RefitSeconds;
        TraversalSeconds += Sample.TraversalSeconds;
        Crossings += Sample.Crossings; Coplanar += Sample.CoplanarPairs; Contacts += Sample.TouchingPairs;
        Candidates += Sample.CandidatePairs; Degenerates += Sample.DegenerateFaces;
        for (auto It = Active.CreateIterator(); It; ++It)
            if (!Sample.Groups.Contains(It.Key())) { Finish(It.Value()); It.RemoveCurrent(); }
        for (const auto& Pair : Sample.Groups)
        {
            for (const auto& It : Pair.Value.BonesA) AllLines.FindOrAdd(It.Key) += 0.5*It.Value;
            for (const auto& It : Pair.Value.BonesB) AllLines.FindOrAdd(It.Key) += 0.5*It.Value;
            FEvent& Event=Active.FindOrAdd(Pair.Key);
            Event.End=I;
            if (Event.PeakGroup.Pairs==0) { Event.Key=Pair.Key; Event.Start=I; }
            else if (Pair.Value.Sum<=Event.PeakGroup.Sum) continue;
            Event.Peak=I;
            Event.PeakGroup=Pair.Value;
            if (Limit>0 && Pair.Key.Z==int32(EHit::Crossing))
            {
                Event.Material=FMaterialWitness();
                Event.Material.Observe(Event.PeakGroup,Surface,Reference,Positions,*Mesh,
                    LOD.StaticVertexBuffers.StaticMeshVertexBuffer,Rotations);
            }
        }
    }
    for (const auto& Pair : Active) Finish(Pair.Value);
    LocalHistory.Finish();
    FinishVolumeRun();

    Result.SetStringField(TEXT("sequence"), Sequence->GetPathName());
    Result.SetStringField(TEXT("skeletal_mesh"), Mesh->GetPathName());
    Result.SetNumberField(TEXT("lod"), LodNumber);
    auto Coverage = MakeShared<FJsonObject>();
    Coverage->SetNumberField(TEXT("vertices"), LOD.GetNumVertices());
    Coverage->SetNumberField(TEXT("triangles"), Surface.NumFaces());
    Coverage->SetNumberField(TEXT("start_frame"), Start); Coverage->SetNumberField(TEXT("end_frame"), End);
    Coverage->SetNumberField(TEXT("step_frames"), Step); Coverage->SetNumberField(TEXT("sample_count"), Intervals + 1);
    Coverage->SetNumberField(TEXT("rate_numerator"), Rate.Numerator); Coverage->SetNumberField(TEXT("rate_denominator"), Rate.Denominator);
    Coverage->SetNumberField(TEXT("tolerance_cm"), Tol);
    Coverage->SetNumberField(TEXT("candidate_triangle_pairs"), double(Candidates));
    Coverage->SetNumberField(TEXT("degenerate_face_samples_skipped"), double(Degenerates));
    Coverage->SetStringField(TEXT("deformation"), TEXT("Mesh component space in cm. Native sequence pose with mesh retargeting, additive base and CPU linear skinning using this LOD's default weights."));
    Coverage->SetStringField(TEXT("limits"), TEXT("Discrete samples including both endpoints. No swept-time inference, cloth simulation, morph displacements, Deformer Graph, post-process AnimBP, physics or material WPO. Only enabled render sections. Indexed seams can leave shells open."));
    Result.SetNumberField(TEXT("crossing_pair_samples"), double(Crossings)); Result.SetNumberField(TEXT("coplanar_pair_samples"), double(Coplanar));
    Result.SetNumberField(TEXT("contact_pair_samples"), double(Contacts));
    auto Folds=MakeShared<FJsonObject>();
    Folds->SetBoolField(TEXT("reference_index_available"),Index.IsValid());
    Folds->SetStringField(TEXT("physics_asset"),Index->PhysicsAsset());
    Folds->SetNumberField(TEXT("scale_multiplier"),1.);
    {
        Folds->SetNumberField(TEXT("raw_crossing_pair_samples"),double(RawCrossings));
        Folds->SetNumberField(TEXT("raw_length_cm"),RawCm);
        Folds->SetNumberField(TEXT("accepted_pair_samples"),double(AllowedPairSamples));
        Folds->SetNumberField(TEXT("accepted_length_cm"),AllowedCm);
        Folds->SetNumberField(TEXT("effective_length_cm"),RawCm-AllowedCm);
        TArray<FIntPoint> Keys; FoldRows.GetKeys(Keys);
        Keys.Sort([&](const auto& A,const auto& B)
        {
            const auto& X=FoldRows.FindChecked(A).Values; const auto& Y=FoldRows.FindChecked(B).Values;
            if (X.AllowedCm!=Y.AllowedCm) return X.AllowedCm>Y.AllowedCm;
            if (X.RawCm!=Y.RawCm) return X.RawCm>Y.RawCm;
            return A.X==B.X ? A.Y<B.Y : A.X<B.X;
        });
        Folds->SetNumberField(TEXT("bone_pair_count"),Keys.Num());
        TArray<TSharedPtr<FJsonValue>> Rows;
        for (int I=0; I<FMath::Min(Keys.Num(),int32(Limit)); ++I)
        {
            const auto Key=Keys[I]; const auto& Row=FoldRows.FindChecked(Key); const auto& V=Row.Values;
            auto J=MakeShared<FJsonObject>();
            J->SetStringField(TEXT("part_a"),Skeleton.GetBoneName(Key.X).ToString());
            J->SetStringField(TEXT("part_b"),Skeleton.GetBoneName(Key.Y).ToString());
            J->SetNumberField(TEXT("raw_pair_samples"),double(V.RawPairs)); J->SetNumberField(TEXT("raw_length_cm"),V.RawCm);
            J->SetNumberField(TEXT("accepted_pair_samples"),double(V.AllowedPairs)); J->SetNumberField(TEXT("accepted_length_cm"),V.AllowedCm);
            J->SetNumberField(TEXT("effective_length_cm"),V.RawCm-V.AllowedCm);
            if (V.Accepted.RawCm>0.) J->SetObjectField(TEXT("accepted_witness"),FoldWitness(V.Accepted,Row.AcceptedAt,*Index));
            if (V.Retained.RawCm>0.) J->SetObjectField(TEXT("retained_witness"),FoldWitness(V.Retained,Row.RetainedAt,*Index));
            Rows.Add(MakeShared<FJsonValueObject>(J));
        }
        Folds->SetArrayField(TEXT("bone_pairs"),MoveTemp(Rows));
    }
    Result.SetObjectField(TEXT("adjacent_skin_folds"),Folds);
    for (int32 Kind = 0; Kind < 2; ++Kind)
    {
        const bool bCrossing = Kind == int32(EHit::Crossing);
        auto Summary = MakeShared<FJsonObject>();
        Summary->SetNumberField(TEXT("event_count"), double(EventCount[Kind]));
        TArray<TSharedPtr<FJsonValue>> Rows;
        if (bCrossing) Summary->SetObjectField(TEXT("sampled_bone_influence"),RankedBones(AllLines,Skeleton,TEXT("cm summed over samples, half per side")));
        for (const FEvent& E : Top[Kind])
        {
            const auto& G = E.PeakGroup;
            auto R = MakeShared<FJsonObject>();
            R->SetStringField(TEXT("part_a"), Skeleton.GetBoneName(E.Key.X).ToString());
            R->SetStringField(TEXT("part_b"), Skeleton.GetBoneName(E.Key.Y).ToString());
            R->SetNumberField(TEXT("start_frame"), FrameAt(E.Start)); R->SetNumberField(TEXT("end_frame"), FrameAt(E.End));
            R->SetNumberField(TEXT("peak_frame"), FrameAt(E.Peak)); R->SetNumberField(TEXT("peak_seconds"), FrameAt(E.Peak) * Rate.AsInterval());
            R->SetNumberField(bCrossing ? TEXT("peak_sum_length_cm") : TEXT("peak_sum_area_cm2"), G.Sum);
            R->SetNumberField(TEXT("peak_pairs"), double(G.Pairs));
            auto W = MakeShared<FJsonObject>();
            W->SetNumberField(TEXT("triangle_a"), Surface.Face(G.A).RenderTriangle); W->SetNumberField(TEXT("triangle_b"), Surface.Face(G.B).RenderTriangle);
            W->SetNumberField(TEXT("section_a"), Surface.Face(G.A).Section); W->SetNumberField(TEXT("section_b"), Surface.Face(G.B).Section);
            W->SetArrayField(TEXT("position_cm"), PointJson(G.Witness));
            W->SetNumberField(bCrossing ? TEXT("length_cm") : TEXT("area_cm2"), G.Largest);
            if (bCrossing)
            {
                E.Material.Write(*W,Skeleton);
                R->SetObjectField(TEXT("peak_line_bones_a"),RankedBones(G.BonesA,Skeleton,TEXT("cm")));
                R->SetObjectField(TEXT("peak_line_bones_b"),RankedBones(G.BonesB,Skeleton,TEXT("cm")));
            }
            R->SetObjectField(TEXT("peak_witness"), W); Rows.Add(MakeShared<FJsonValueObject>(R));
        }
        Summary->SetArrayField(TEXT("events"), MoveTemp(Rows));
        Result.SetObjectField(bCrossing ? TEXT("crossings") : TEXT("coplanar_overlaps"), Summary);
    }
    auto Volume = MakeShared<FJsonObject>();
    Volume->SetStringField(TEXT("coverage"), WithVolume == 0 ? TEXT("no_verified_closed_shell") :
        CompletePoses == Intervals+1 ? TEXT("all_shells") : TEXT("verified_closed_subset_only"));
    Volume->SetNumberField(TEXT("shells"),Surface.ShellCount);
    Volume->SetNumberField(TEXT("topologically_closed_shells"),Surface.ClosedCount);
    Volume->SetNumberField(TEXT("shells_with_boundary"),Surface.BoundaryShells);
    Volume->SetNumberField(TEXT("shells_with_nonmanifold_edges_or_fans"),Surface.NonmanifoldShells);
    Volume->SetNumberField(TEXT("shells_with_inconsistent_orientation"),Surface.InconsistentShells);
    Volume->SetStringField(TEXT("source_point_mapping"),SourceMapping);
    Volume->SetNumberField(TEXT("identical_source_vertices_rejoined"),Recovered);
    Volume->SetNumberField(TEXT("min_pose_eligible_shells"),MinEligible);
    Volume->SetNumberField(TEXT("degenerate_shell_samples_excluded"),double(DegenerateShellSamples));
    Volume->SetNumberField(TEXT("separated_seam_shell_samples_excluded"),double(SeparatedSeamSamples));
    Volume->SetNumberField(TEXT("face_samples_with_saturated_cut_list"),double(SaturatedFaceSamples));
    Volume->SetNumberField(TEXT("samples_with_closed_volume"),WithVolume);
    Volume->SetNumberField(TEXT("samples_within_error"),WithinError);
    Volume->SetNumberField(TEXT("requested_interval_width_cm3"),VolumeError);
    Volume->SetNumberField(TEXT("refinement_budget_per_pose"),Refinements);
    Volume->SetNumberField(TEXT("possible_event_count"),double(RunCount));
    TArray<TSharedPtr<FJsonValue>> RunRows;
    for (const auto& E : VolumeRuns)
    {
        auto Row=MakeShared<FJsonObject>();
        Row->SetNumberField(TEXT("start_frame"),FrameAt(E.Start));
        Row->SetNumberField(TEXT("end_frame"),FrameAt(E.End));
        Row->SetNumberField(TEXT("confirmed_positive_samples"),E.Confirmed);
        Row->SetNumberField(TEXT("peak_lower_cm3"),E.Lower);
        Row->SetNumberField(TEXT("peak_upper_cm3"),E.Upper);
        RunRows.Add(MakeShared<FJsonValueObject>(Row));
    }
    Volume->SetArrayField(TEXT("possible_events"),MoveTemp(RunRows));
    auto RelativePeak=MakeShared<FJsonObject>();
    RelativePeak->SetNumberField(TEXT("samples_with_percent"),WithPercent);
    RelativePeak->SetNumberField(TEXT("samples_without_closed_shell"),Intervals+1-WithVolume);
    RelativePeak->SetNumberField(TEXT("samples_without_positive_occupied_lower_bound"),WithVolume-WithPercent);
    RelativePeak->SetStringField(TEXT("status"),WithPercent==Intervals+1 ? TEXT("all_samples") :
        WithPercent>0 ? TEXT("measurable_samples_only") :
        WithVolume>0 ? TEXT("occupied_volume_not_proven_positive") : TEXT("no_verified_closed_shell"));
    if (WithPercent>0)
    {
        RelativePeak->SetNumberField(TEXT("sampled_peak_lower_percent"),PeakPercentLower.PercentLower);
        RelativePeak->SetNumberField(TEXT("sampled_peak_upper_percent"),PeakPercentUpper.PercentUpper);
        auto LowerPose=MakeShared<FJsonObject>();
        PeakPercentLower.Write(*LowerPose);
        RelativePeak->SetObjectField(TEXT("lower_bound_pose"),LowerPose);
        if (PeakPercentLower.Frame!=PeakPercentUpper.Frame)
        {
            auto UpperPose=MakeShared<FJsonObject>();
            PeakPercentUpper.Write(*UpperPose);
            RelativePeak->SetObjectField(TEXT("upper_bound_pose"),UpperPose);
        }
        RelativePeak->SetNumberField(TEXT("peak_lower_frame"),PeakPercentLower.Frame);
        RelativePeak->SetNumberField(TEXT("peak_upper_frame"),PeakPercentUpper.Frame);
    }
    Volume->SetObjectField(TEXT("relative_overlap"),RelativePeak);
    if (PeakFrame != INDEX_NONE)
    {
        Volume->SetNumberField(TEXT("sampled_peak_lower_cm3"),PeakVolume.Lower);
        Volume->SetNumberField(TEXT("sampled_peak_upper_cm3"),MaxUpper);
        Volume->SetNumberField(TEXT("peak_lower_frame"),FrameAt(PeakFrame));
        Volume->SetNumberField(TEXT("peak_upper_frame"),FrameAt(UpperFrame));
        Volume->SetNumberField(TEXT("widest_sample_interval_cm3"),Widest);
        auto Evidence = MakeShared<FJsonObject>();
        FRelativeVolumePose(FrameAt(PeakFrame),PeakVolume).Write(*Evidence);
        if (PeakFrame!=UpperFrame)
        {
            auto UpperEvidence=MakeShared<FJsonObject>();
            UpperVolumePose.Write(*UpperEvidence);
            Volume->SetObjectField(TEXT("upper_volume_peak_pose"),UpperEvidence);
        }
        Evidence->SetNumberField(TEXT("unresolved_face_area_cm2"),PeakVolume.UnresolvedArea);
        Evidence->SetNumberField(TEXT("refinements"),PeakVolume.Refinements);
        Evidence->SetNumberField(TEXT("shared_vertex_opposite_ray_pairs"),PeakVolume.SharedVertexOppositeRays);
        Evidence->SetNumberField(TEXT("interior_cut_faces"),PeakVolume.CutFaces);
        Evidence->SetNumberField(TEXT("failed_uncut_face_centers"),PeakVolume.FailedCenterFaces);
        Evidence->SetNumberField(TEXT("saturated_cut_faces"),PeakVolume.SaturatedFaces);
        Evidence->SetNumberField(TEXT("partition_limit_faces"),PeakVolume.PartitionLimitFaces);
        Evidence->SetNumberField(TEXT("partition_regions"),PeakVolume.PartitionRegions);
        Evidence->SetNumberField(TEXT("unclassified_partition_regions"),PeakVolume.UnclassifiedRegions);
        TArray<TSharedPtr<FJsonValue>> Sides;
        auto Participating = PeakVolume.OccupyingShells.Array();
        FBoneScores AllBoundary;
        TMap<int32,double> SideArea;
        for (const auto& Side : PeakVolume.BoundaryBones)
            for (const auto& It : Side.Value)
            {
                AllBoundary.FindOrAdd(It.Key) += It.Value;
                SideArea.FindOrAdd(Side.Key) += It.Value;
            }
        Participating.Sort([&](int32 A,int32 B)
        {
            const double X=SideArea.FindRef(A), Y=SideArea.FindRef(B);
            return X==Y ? A<B : X>Y;
        });
        Evidence->SetNumberField(TEXT("observed_boundary_side_shell_count"),Participating.Num());
        for (int32 S : Participating)
        {
            if (Sides.Num()==12) break;
            auto Side = MakeShared<FJsonObject>();
            Side->SetNumberField(TEXT("shell"),S);
            if (const auto* Scores = PeakVolume.BoundaryBones.Find(S))
            {
                Side->SetObjectField(TEXT("boundary_bones"),RankedBones(*Scores,Skeleton,TEXT("cm2")));
            }
            else Side->SetStringField(TEXT("evidence"),TEXT("occupied_side_without_resolved_boundary_patch"));
            Sides.Add(MakeShared<FJsonValueObject>(Side));
        }
        Evidence->SetArrayField(TEXT("observed_boundary_side_shells"),MoveTemp(Sides));
        Evidence->SetObjectField(TEXT("boundary_bones"),RankedBones(AllBoundary,Skeleton,TEXT("cm2")));
        Volume->SetObjectField(TEXT("peak_evidence"),Evidence);
    }
    Result.SetObjectField(TEXT("overlap_volume"),Volume);
    auto Review=MakeShared<FJsonObject>();
    const TCHAR* LocalNames[]={TEXT("priority_review"),TEXT("regular_review"),TEXT("above_light_extent_unresolved"),
        TEXT("extent_unresolved"),TEXT("light_observation")};
    static_assert(UE_ARRAY_COUNT(LocalNames)==LocalPriorityCount);
    auto Counts=MakeShared<FJsonObject>(), Omitted=MakeShared<FJsonObject>();
    int64 Shown[LocalPriorityCount]{};
    TArray<TSharedPtr<FJsonValue>> LocalRows;
    for (const auto& Event : LocalHistory.Top)
    {
        const auto& F=Event.Best;
        const auto EventPriority=Event.Priority();
        ++Shown[int32(EventPriority)];
        auto Row=MakeShared<FJsonObject>();
        Row->SetStringField(TEXT("priority"),LocalNames[int32(EventPriority)]);
        Row->SetStringField(TEXT("peak_sample_priority"),LocalNames[int32(F.Priority)]);
        auto PoseCounts=MakeShared<FJsonObject>();
        for (int32 K=0; K<LocalPriorityCount; ++K) PoseCounts->SetNumberField(LocalNames[K],Event.SampleCounts[K]);
        Row->SetObjectField(TEXT("sample_counts"),PoseCounts);
        Row->SetNumberField(TEXT("start_frame"),Event.Start); Row->SetNumberField(TEXT("end_frame"),Event.End);
        Row->SetNumberField(TEXT("peak_frame"),Event.Peak);
        Row->SetBoolField(TEXT("closed_intersection_contour"),F.CompleteContour);
        Row->SetStringField(TEXT("extent_basis"),!F.Measured ? TEXT("side_attribution_unavailable") :
            F.ThinByVolume ? TEXT("small_volume_upper_bound_on_both_shells") : TEXT("skin_weighted_boundary_area"));
        Row->SetNumberField(TEXT("line_length_cm"),F.Length);
        Row->SetNumberField(TEXT("segment_count"),F.SegmentCount);
        Row->SetNumberField(TEXT("segments_with_exact_endpoint_features"),F.ExactSegments);
        Row->SetNumberField(TEXT("unmatched_endpoints"),F.UnmatchedEnds);
        Row->SetNumberField(TEXT("ambiguous_endpoints"),F.AmbiguousEnds);
        Row->SetArrayField(TEXT("witness_position_cm"),PointJson(F.Witness));
        for (int32 K=0; K<2; ++K)
        {
            const auto& S=F.Side[K];
            auto Side=MakeShared<FJsonObject>();
            const auto& Face=Surface.Face(F.WitnessFace[K]);
            Side->SetNumberField(TEXT("witness_triangle"),Face.RenderTriangle);
            Side->SetNumberField(TEXT("witness_section"),Face.Section);
            Side->SetObjectField(TEXT("line_bones"),RankedBones(S.LineBones,Skeleton,TEXT("cm")));
            if (F.Measured)
            {
                Side->SetNumberField(TEXT("support_area_cm2"),S.SupportArea);
                Side->SetNumberField(TEXT("direct_cut_area_cm2"),S.DirectArea);
                Side->SetNumberField(TEXT("connected_whole_area_cm2"),S.ExtendedArea);
                Side->SetNumberField(TEXT("withheld_competing_contours_cm2"),S.WithheldCompetingArea);
                Side->SetNumberField(TEXT("withheld_uncertain_frontier_cm2"),S.WithheldUncertainArea);
                Side->SetNumberField(TEXT("affected_lower_cm2"),S.LowerArea); Side->SetNumberField(TEXT("affected_upper_cm2"),S.UpperArea);
                Side->SetNumberField(TEXT("lower_percent"),S.LowerPercent); Side->SetNumberField(TEXT("upper_percent"),S.UpperPercent);
                if (S.ShellVolumeUpperPercent>=0.) Side->SetNumberField(TEXT("shell_overlap_upper_percent"),S.ShellVolumeUpperPercent);
            }
            Row->SetObjectField(K ? TEXT("side_b") : TEXT("side_a"),Side);
        }
        LocalRows.Add(MakeShared<FJsonValueObject>(Row));
    }
    for (int32 K=0; K<LocalPriorityCount; ++K)
    {
        Counts->SetNumberField(LocalNames[K],double(LocalHistory.Count[K]));
        Omitted->SetNumberField(LocalNames[K],double(LocalHistory.Count[K]-Shown[K]));
    }
    Review->SetObjectField(TEXT("event_counts"),Counts); Review->SetObjectField(TEXT("omitted_counts"),Omitted);
    if (LocalHistory.NextByRatio)
    {
        TArray<TSharedPtr<FJsonValue>> Locators;
        auto AddLocator=[&](const FLocalEventRecord& Event,bool ByRatio,bool ByArea)
        {
            const auto& F=Event.Best;
            auto Row=MakeShared<FJsonObject>();
            TArray<TSharedPtr<FJsonValue>> Reasons;
            if (ByRatio) Reasons.Add(MakeShared<FJsonValueString>(TEXT("next_by_certified_percent")));
            if (ByArea) Reasons.Add(MakeShared<FJsonValueString>(TEXT("largest_bilateral_certified_area")));
            Row->SetArrayField(TEXT("selection"),MoveTemp(Reasons));
            Row->SetStringField(TEXT("priority"),LocalNames[int32(Event.Priority())]);
            Row->SetNumberField(TEXT("peak_frame"),Event.Peak);
            Row->SetArrayField(TEXT("witness_position_cm"),PointJson(F.Witness));
            for (int32 K=0; K<2; ++K)
            {
                const auto& S=F.Side[K];
                auto Side=MakeShared<FJsonObject>();
                const auto Keys=RankedBoneKeys(S.LineBones);
                if (!Keys.IsEmpty()) Side->SetStringField(TEXT("lead_line_bone"),Skeleton.GetBoneName(Keys[0]).ToString());
                Side->SetNumberField(TEXT("witness_triangle"),Surface.Face(F.WitnessFace[K]).RenderTriangle);
                Side->SetNumberField(TEXT("affected_lower_cm2"),S.LowerArea);
                Side->SetNumberField(TEXT("lower_percent"),S.LowerPercent);
                Side->SetNumberField(TEXT("upper_percent"),S.UpperPercent);
                Row->SetObjectField(K ? TEXT("side_b") : TEXT("side_a"),Side);
            }
            Locators.Add(MakeShared<FJsonValueObject>(Row));
        };
        const bool SharedLocator=LocalHistory.NextByRatio==LocalHistory.WidestBilateral;
        AddLocator(*LocalHistory.NextByRatio,true,SharedLocator);
        if (LocalHistory.WidestBilateral && !SharedLocator) AddLocator(*LocalHistory.WidestBilateral,false,true);
        Review->SetArrayField(TEXT("omitted_locators"),MoveTemp(Locators));
    }
    Review->SetNumberField(TEXT("priority_lower_percent"),PrioritySurfacePercent);
    Review->SetNumberField(TEXT("observation_upper_percent"),ObserveSurfacePercent);
    Review->SetNumberField(TEXT("thin_shell_volume_upper_percent"),ObserveThinVolumePercent);
    Review->SetStringField(TEXT("basis"),TEXT("Connected transverse contours; each side uses its posed skin-weighted support area. Priority requests structural review. Visual impact depends on the camera."));
    Review->SetArrayField(TEXT("events"),MoveTemp(LocalRows));
    Result.SetObjectField(TEXT("local_crossing_review"),Review);
    const double TotalSeconds = FPlatformTime::Seconds() - AnalysisStart;
    auto Timing = MakeShared<FJsonObject>();
    Timing->SetNumberField(TEXT("load_and_build"), SetupSeconds);
    Timing->SetNumberField(TEXT("reference_fold_build_within_setup"), Index->BuildSeconds);
    Timing->SetNumberField(TEXT("adjacent_fold_classification_within_traversal"), FoldSeconds);
    Timing->SetNumberField(TEXT("pose_and_skin"), SkinSeconds);
    Timing->SetNumberField(TEXT("bounds_and_refit"), RefitSeconds);
    Timing->SetNumberField(TEXT("traversal_and_intersections"), TraversalSeconds);
    Timing->SetNumberField(TEXT("volume_and_boundary_bones"),VolumeSeconds);
    Timing->SetNumberField(TEXT("local_crossing_attribution"),LocalSeconds);
    // Phase work seconds may overlap. Only geometry_wall and pose_and_skin
    // are deducted from elapsed time for the aggregation measurement.
    Coverage->SetNumberField(TEXT("geometry_lanes"),Lanes);
    Coverage->SetBoolField(TEXT("compression_ready_at_load"),ReadyAtLoad);
    Coverage->SetBoolField(TEXT("compression_ready_at_scan"),ReadyForScan);
    Timing->SetNumberField(TEXT("compression_within_setup"),SettleSeconds);
    Timing->SetNumberField(TEXT("geometry_wall"),ScanWallSeconds);
    Timing->SetNumberField(TEXT("aggregation_and_witnesses"), FMath::Max(0.0, TotalSeconds - SetupSeconds - SkinSeconds - ScanWallSeconds));
    Timing->SetNumberField(TEXT("total"), TotalSeconds);
    Coverage->SetObjectField(TEXT("timing_seconds"), Timing);
    Result.SetObjectField(TEXT("coverage"), Coverage);
    return true;
}
}
