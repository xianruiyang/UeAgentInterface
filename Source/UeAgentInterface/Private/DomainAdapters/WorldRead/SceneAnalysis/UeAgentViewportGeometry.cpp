#include "DomainAdapters/WorldRead/SceneAnalysis/UeAgentViewportGeometry.h"

#include "DomainAdapters/WorldRead/SceneAnalysis/UeAgentSceneGeometry.h"
#include "Curve/PolygonIntersectionUtils.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "HAL/PlatformTime.h"

namespace UE::UAI::SceneAnalysis
{
    namespace
    {
        using namespace UE::Geometry;
        using FJson=TSharedPtr<FJsonObject>;
        using FValue=TSharedPtr<FJsonValue>;
        FValue Vec(const FVector3d& V) {return MakeShared<FJsonValueArray>(TArray<FValue>{MakeShared<FJsonValueNumber>(V.X),MakeShared<FJsonValueNumber>(V.Y),MakeShared<FJsonValueNumber>(V.Z)});}
        double Area(const TArray<FGeneralPolygon2d>& Regions) {double A=0;for(const auto& R:Regions)A+=FMath::Abs(R.SignedArea());return A;}

        // Subtract real opposite-facing contact surfaces first. This handles a cap
        // fully backed by a floor (including several adjacent floor components),
        // without equating an AABB, a centroid, or volume intersection with enclosure.
        bool RemoveInternalContacts(const FGeometryFact& Fact, const TArray<FViewportGeometryShape>& Shapes,
            int32 A,int32 B,TArray<FGeneralPolygon2d>& Remaining,const TFunction<bool()>& Cancelled)
        {
            using namespace UE::Geometry;
            TArray<FGeneralPolygon2d> Cover;
            for(int32 C=0;C<Shapes.Num();++C)
            {
                if(C==A || C==B)continue;const auto& S=Shapes[C];
                if(!S.bReliableRenderSurface || !S.Geometry || !S.Geometry->bClosedOriented)continue;
                for(const auto& Surface:S.Geometry->Surfaces)
                {
                    if(Cancelled())return false;
                    const auto W=TransformSurfaceFrame(Surface.Frame,S.Matrix);
                    if(FVector3d::DotProduct(W.Normal,Fact.Frame.Normal)>-1+1e-8
                        || FMath::Abs(FVector3d::DotProduct(W.Origin-Fact.Frame.Origin,Fact.Frame.Normal))>1e-6)continue;
                    Cover.Append(ProjectSurfaceRegions(Surface,S.Matrix,Fact.Frame));
                }
            }
            Remaining=Fact.Regions;
            if(!Cover.IsEmpty())
            {
                TArray<FGeneralPolygon2d> United;double Ignored=0;
                if(!UnionRegions(Cover,United,Ignored) || !PolygonsDifference(MakeArrayView(Fact.Regions),MakeArrayView(United),Remaining))return false;
            }
            return true;
        }
    }

    FViewportGeometryResult AnalyzeViewportGeometry(FViewportGeometrySnapshot Snapshot,const TFunction<bool()>& IsCancelled)
    {
        using namespace UE::Geometry;
        const double Started=FPlatformTime::Seconds();
        // This is a bounded operation worker, not a persistent scene scanner.
        const auto Stop=[&](){return (IsCancelled && IsCancelled()) || FPlatformTime::Seconds()-Started>5.0;};
        FViewportGeometryResult Out;Out.Details=MakeShared<FJsonObject>();
        TArray<FValue> ShapeRows,Facts,GeometryRows;
        TSet<const FGeometry*> Built,EvidenceMeshes;
        for(auto& S:Snapshot.Shapes)
        {
            if(Stop())break;
            if(S.Geometry && !Built.Contains(S.Geometry.Get()))
            {
                FString Error;
                if(!BuildGeometry(*S.Geometry,Stop,Error)) {S.Limitations.Add(Error);S.Geometry.Reset();S.bReliableRenderSurface=false;}
                else Built.Add(S.Geometry.Get());
            }
            if(S.Geometry && S.Geometry->bPrepared)++Out.AnalyzedShapes;
            else Snapshot.bScopeComplete=false;
            if(S.Geometry && S.Geometry->bPrepared && S.Geometry->InternalDuplicateTriangles>0)
            {
                ++Out.SuspectedRegions;
                Snapshot.bScopeComplete=false;
                auto Row=MakeShared<FJsonObject>();Row->SetStringField(TEXT("a"),S.Id);Row->SetStringField(TEXT("b"),S.Id);
                Row->SetStringField(TEXT("kind"),TEXT("asset_internal_duplicate_triangle_candidate"));
                Row->SetStringField(TEXT("assessment"),TEXT("candidate_not_confirmed"));
                Row->SetNumberField(TEXT("duplicate_triangles"),S.Geometry->InternalDuplicateTriangles);
                Row->SetStringField(TEXT("limitation"),TEXT("same_or_opposite_winding_internal_or_multipass_exposure_not_established"));
                Facts.Add(MakeShared<FJsonValueObject>(Row));
                EvidenceMeshes.Add(S.Geometry.Get());
            }
        }
        int32 Candidates=0,AnalyzedPairs=0,OppositeContacts=0,InternalRegions=0,UnresolvedRegions=0;
        for(int32 A=0;A<Snapshot.Shapes.Num() && !Stop();++A)
        {
            const auto& SA=Snapshot.Shapes[A];if(!SA.Geometry || !SA.Geometry->bPrepared)continue;
            for(int32 B=A+1;B<Snapshot.Shapes.Num() && !Stop();++B)
            {
                const auto& SB=Snapshot.Shapes[B];
                if(!SA.Bounds.ExpandBy(.01).Intersect(SB.Bounds))continue;
                ++Candidates;if(!SB.Geometry || !SB.Geometry->bPrepared)continue;
                const auto Pair=CompareGeometry(*SA.Geometry,SA.Matrix,*SB.Geometry,SB.Matrix,.01,Stop);++AnalyzedPairs;
                if(!Pair.bComplete)Snapshot.bScopeComplete=false;
                for(const auto& F:Pair.Facts)
                {
                    if(Stop())break;
                    if(F.Kind==TEXT("touching")){++OppositeContacts;continue;}
                    if(!F.AreaCm2.IsSet() || (F.Kind!=TEXT("coplanar_overlap") && F.Kind!=TEXT("duplicate_surface") && F.Kind!=TEXT("near_coplanar_overlap")))continue;
                    if(!F.bSameFacing)continue;
                    // A back-facing solid boundary is not an exposed front face in this view.
                    if(FVector3d::DotProduct(Snapshot.Eye-F.Frame.Origin,F.Frame.Normal)<=0)continue;
                    TArray<FGeneralPolygon2d> Remaining;
                    bool Reliable=SA.bReliableRenderSurface && SB.bReliableRenderSurface;
                    if(!RemoveInternalContacts(F,Snapshot.Shapes,A,B,Remaining,Stop)){Reliable=false;Remaining=F.Regions;}
                    if(Area(Remaining)<=1e-8){++InternalRegions;continue;}
                    bool Enclosed=false,BoundaryUnknown=false;
                    FBox RegionBounds(ForceInit);
                    for(const auto& R:Remaining)for(const auto& P:R.GetOuter().GetVertices())RegionBounds+=F.Frame.Lift(P);
                    TArray<FValue> UnresolvedCover;
                    for(const auto& Unread:Snapshot.UncapturedBounds)
                    {
                        // AABB overlap is only an uncertainty/candidate test. It
                        // never establishes containment or confirms a bad join.
                        if(!Unread.Value.ExpandBy(1e-5).Intersect(RegionBounds))continue;
                        BoundaryUnknown=true;
                        if(UnresolvedCover.Num()<8)UnresolvedCover.Add(MakeShared<FJsonValueString>(Unread.Key));
                    }
                    for(int32 C=0;C<Snapshot.Shapes.Num() && !Enclosed && !Stop();++C)
                    {
                        if(C==A || C==B)continue;const auto& S=Snapshot.Shapes[C];
                        if(!S.Bounds.ExpandBy(1e-5).Intersect(RegionBounds))continue;
                        if(!S.Geometry || !S.bReliableRenderSurface || !S.Geometry->bClosedOriented)
                        {
                            BoundaryUnknown=true;
                            if(UnresolvedCover.Num()<8)UnresolvedCover.Add(MakeShared<FJsonValueString>(S.Id));
                            continue;
                        }
                        bool AllInside=true;
                        for(const auto& R:Remaining)
                        {
                            const auto Relation=ClassifyRegionAgainstSolid(R,F.Frame,FMath::Max(1e-5,2*FMath::Max(FMath::Abs(F.MinDistanceCm),FMath::Abs(F.MaxDistanceCm))),*S.Geometry,S.Matrix,Stop);
                            if(Relation!=ERegionSolidRelation::Inside)AllInside=false;
                            if(Relation==ERegionSolidRelation::BoundaryOrUnknown)BoundaryUnknown=true;
                        }
                        Enclosed=AllInside;
                    }
                    if(Enclosed){++InternalRegions;continue;}
                    if(!Reliable || BoundaryUnknown)Snapshot.bScopeComplete=false;
                    const bool Confirmed=Reliable && !BoundaryUnknown && F.Certainty==TEXT("source_geometry");
                    if(Confirmed)Out.ConfirmedRegions+=Remaining.Num();else Out.SuspectedRegions+=Remaining.Num();
                    if(BoundaryUnknown)++UnresolvedRegions;
                    if(Facts.Num()>=200){Snapshot.bScopeComplete=false;Snapshot.Limitations.AddUnique(TEXT("fact_evidence_budget_exceeded"));continue;}
                    auto Row=MakeShared<FJsonObject>();Row->SetStringField(TEXT("a"),SA.Id);Row->SetStringField(TEXT("b"),SB.Id);
                    Row->SetNumberField(TEXT("surface_a"),F.SurfaceA);Row->SetNumberField(TEXT("surface_b"),F.SurfaceB);
                    Row->SetStringField(TEXT("kind"),F.Kind);Row->SetStringField(TEXT("assessment"),Confirmed?TEXT("exterior_mesh_overlap_confirmed_not_pixel_cause"):TEXT("candidate_not_confirmed"));
                    Row->SetBoolField(TEXT("reliable_static_surface"),Reliable && !BoundaryUnknown);
                    Row->SetArrayField(TEXT("uninspected_enclosure_candidates"),UnresolvedCover);
                    Row->SetBoolField(TEXT("exposure_unresolved"),BoundaryUnknown);
                    Row->SetNumberField(TEXT("overlap_cm2"),Area(Remaining));
                    Row->SetNumberField(TEXT("min_plane_distance_cm"),F.MinDistanceCm);Row->SetNumberField(TEXT("max_plane_distance_cm"),F.MaxDistanceCm);
                    TArray<FValue> Regions;
                    for(const auto& R:Remaining)
                    {
                        auto P=MakeShared<FJsonObject>();TArray<FValue> Outer,Holes;
                        for(const auto& V:R.GetOuter().GetVertices())Outer.Add(Vec(F.Frame.Lift(V)));
                        for(const auto& H:R.GetHoles()){TArray<FValue> V;for(const auto& Point:H.GetVertices())V.Add(Vec(F.Frame.Lift(Point)));Holes.Add(MakeShared<FJsonValueArray>(V));}
                        P->SetArrayField(TEXT("outer_world_cm"),Outer);P->SetArrayField(TEXT("holes_world_cm"),Holes);Regions.Add(MakeShared<FJsonValueObject>(P));
                    }
                    Row->SetArrayField(TEXT("regions"),Regions);Facts.Add(MakeShared<FJsonValueObject>(Row));
                    EvidenceMeshes.Add(SA.Geometry.Get());EvidenceMeshes.Add(SB.Geometry.Get());
                }
            }
        }
        TMap<const FGeometry*,int32> GeometryIds;
        for(const auto& S:Snapshot.Shapes)
        {
            auto Row=MakeShared<FJsonObject>();Row->SetStringField(TEXT("object_ref"),S.Id);Row->SetStringField(TEXT("actor_ref"),S.Actor);Row->SetStringField(TEXT("label"),S.Label);
            Row->SetStringField(TEXT("mesh"),S.Mesh);Row->SetStringField(TEXT("representation"),S.Representation);Row->SetNumberField(TEXT("instance_index"),S.Instance);
            Row->SetBoolField(TEXT("reliable_render_surface"),S.bReliableRenderSurface);
            TArray<FValue> Limitations,Matrix;for(const auto& L:S.Limitations)Limitations.Add(MakeShared<FJsonValueString>(L));
            for(int32 I=0;I<4;++I)for(int32 J=0;J<4;++J)Matrix.Add(MakeShared<FJsonValueNumber>(S.Matrix.M[I][J]));
            Row->SetArrayField(TEXT("limitations"),Limitations);Row->SetArrayField(TEXT("world_matrix_row_major"),Matrix);
            if(S.Geometry && EvidenceMeshes.Contains(S.Geometry.Get()))
            {
                if(!GeometryIds.Contains(S.Geometry.Get()))
                {
                    const int32 Id=GeometryRows.Num();GeometryIds.Add(S.Geometry.Get(),Id);auto G=MakeShared<FJsonObject>();G->SetNumberField(TEXT("id"),Id);
                    TArray<FValue> Vertices,Triangles;for(const auto& V:S.Geometry->Mesh.Vertices)Vertices.Add(Vec(V));
                    for(const auto& T:S.Geometry->Mesh.Triangles)Triangles.Add(MakeShared<FJsonValueArray>(TArray<FValue>{MakeShared<FJsonValueNumber>(T.A),MakeShared<FJsonValueNumber>(T.B),MakeShared<FJsonValueNumber>(T.C)}));
                    G->SetArrayField(TEXT("local_vertices_cm"),Vertices);G->SetArrayField(TEXT("triangles"),Triangles);GeometryRows.Add(MakeShared<FJsonValueObject>(G));
                }
                Row->SetNumberField(TEXT("geometry_id"),GeometryIds[S.Geometry.Get()]);
            }
            ShapeRows.Add(MakeShared<FJsonValueObject>(Row));
        }
        Out.bComplete=Snapshot.bScopeComplete && !Stop();Out.ComputeSeconds=FPlatformTime::Seconds()-Started;
        auto D=Out.Details;D->SetStringField(TEXT("world"),Snapshot.WorldPath);
        D->SetStringField(TEXT("scope"),TEXT("loaded_editor_main_pass_components_intersecting_actual_view_within_5000cm; max128shapes_100000unique_triangles_5s_math"));
        D->SetBoolField(TEXT("coverage_complete_in_scope"),Out.bComplete);D->SetNumberField(TEXT("inventory_metadata_rows"),Snapshot.InventoryCount);
        D->SetNumberField(TEXT("in_scope_shapes"),Snapshot.InScopeCount);D->SetNumberField(TEXT("captured_shapes"),Snapshot.CapturedCount);D->SetNumberField(TEXT("analyzed_shapes"),Out.AnalyzedShapes);
        D->SetNumberField(TEXT("uncaptured_bounds_considered_for_enclosure"),Snapshot.UncapturedBounds.Num());
        D->SetNumberField(TEXT("unique_triangles"),Snapshot.Triangles);D->SetNumberField(TEXT("tracked_raw_geometry_array_bytes"),Snapshot.EstimatedBytes);
        D->SetStringField(TEXT("memory_scope"),TEXT("native raw vertex/index array allocations before topology preparation; excludes BVH, winding, polygon, JSON, GPU and process peak"));
        D->SetBoolField(TEXT("cancelled"),IsCancelled && IsCancelled());D->SetBoolField(TEXT("math_time_budget_exceeded"),FPlatformTime::Seconds()-Started>5.0);
        D->SetNumberField(TEXT("capture_seconds"),Snapshot.CaptureSeconds);D->SetNumberField(TEXT("compute_seconds"),Out.ComputeSeconds);
        D->SetNumberField(TEXT("candidate_pairs"),Candidates);D->SetNumberField(TEXT("analyzed_pairs"),AnalyzedPairs);
        D->SetNumberField(TEXT("opposite_contacts_ignored"),OppositeContacts);D->SetNumberField(TEXT("enclosed_regions_ignored"),InternalRegions);D->SetNumberField(TEXT("enclosure_unresolved"),UnresolvedRegions);
        D->SetArrayField(TEXT("shapes"),ShapeRows);D->SetArrayField(TEXT("facts"),Facts);D->SetArrayField(TEXT("geometry"),GeometryRows);
        TArray<FValue> Limits;for(const auto& L:Snapshot.Limitations)Limits.Add(MakeShared<FJsonValueString>(L));D->SetArrayField(TEXT("limitations"),Limits);
        D->SetStringField(TEXT("interpretation"),TEXT("mesh_overlap_not_rendered_zfight_cause; no_global_clean_claim; source_only_nanite_lod_or_material_unknowns_are_candidates; per_fact_areas_not_additive; screen_occlusion_not_pixel_identity"));
        return Out;
    }
}
