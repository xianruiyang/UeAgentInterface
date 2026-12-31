#include "DomainAdapters/WorldRead/SceneAnalysis/UeAgentSceneAnalysis.h"
#include "Rendering/SubstrateMaterialShared.h"
#include "Misc/EngineVersionComparison.h"
#include "Algo/BinarySearch.h"

#include "DomainAdapters/WorldRead/SceneAnalysis/UeAgentSceneGeometry.h"
#include "DomainAdapters/WorldRead/SceneAnalysis/UeAgentRegionOverlap.h"
#include "DomainAdapters/WorldRead/SceneAnalysis/UeAgentLandscapeRegion.h"
#include "LandscapeComponent.h"
#include "LandscapeNaniteComponent.h"
#include "Components/SplineMeshComponent.h"
#include "DomainAdapters/WorldRead/SceneAnalysis/UeAgentViewportGeometry.h"
#include "Composition/HjsonImport/UeAgentSemanticWorkspaceImport.h"
#include "Core/HjsonWorkspace/UeAgentSemanticWorkspaceResolver.h"
#include "DomainAdapters/WorldSpatial/UeAgentLevelWorldDomainMechanics.h"
#include "DomainAdapters/WorldSpatial/UeAgentLevelDraftProvider.h"
#include "UeAgentAssetEdit.h"
#include "Domains/Level/Authoring/UeAgentLevelAuthoringSpatial.h"
#include "Domains/Level/Authoring/UeAgentLevelAuthoringState.h"
#include "Domains/Level/Authoring/UeAgentLevelAuthoringApplyProvider.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Components/MeshComponent.h"
#include "Components/PrimitiveComponent.h"
#include "Components/DynamicMeshComponent.h"
#include "Debug/DebugDrawComponent.h"
#include "DrawDebugHelpers.h"
#include "DynamicMesh/DynamicMesh3.h"
#include "DynamicMesh/DynamicMeshAttributeSet.h"
#include "UDynamicMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Misc/ScopeTryLock.h"
#include "GameFramework/Actor.h"
#include "GameFramework/WorldSettings.h"
#include "MeshDescription.h"
#include "StaticMeshAttributes.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Core/Contract/UeAgentContractJson.h"
#include "Misc/ScopeLock.h"
#include "Misc/ScopeExit.h"
#include "Misc/SecureHash.h"
#include "Misc/Paths.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringWorkspacePaths.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/ObjectKey.h"
#include "Async/Async.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialRelevance.h"
#include "StaticMeshResources.h"
#include "SceneView.h"
#include "ConvexVolume.h"
#include "Logging/LogMacros.h"

DEFINE_LOG_CATEGORY_STATIC(LogUaiSceneAnalysis, Log, All);

namespace UE::UAI::SceneAnalysis
{
namespace
{
    using FJson = TSharedPtr<FJsonObject>;
    using FValue = TSharedPtr<FJsonValue>;
    using FSharedGeometry = TSharedPtr<FGeometry, ESPMode::ThreadSafe>;
    constexpr int64 MaxCapturedVertices = 500000;
    constexpr int64 MaxGeometryBytes = 128 * 1024 * 1024;
    constexpr int32 MaxFacts = 20000;
    constexpr int32 MaxRecords = 8;
    constexpr int32 MaxGeometryCache = 64;
    constexpr int32 MaxInventoryObjects = 100000;
    constexpr int32 MaxSnapshotObjects = 20000;

    FJson Object(const FJson& Parent, const TCHAR* Key)
    {
        const FJson* Value = nullptr;
        return Parent && Parent->TryGetObjectField(Key, Value) ? *Value : nullptr;
    }
    FString String(const FJson& Parent, const TCHAR* Key)
    {
        FString Value; if (Parent) Parent->TryGetStringField(Key, Value); return Value;
    }
    TArray<FValue> Array(const FJson& Parent, const TCHAR* Key)
    {
        const TArray<FValue>* Value = nullptr;
        return Parent && Parent->TryGetArrayField(Key, Value) ? *Value : TArray<FValue>();
    }
    FValue Vec(const FVector& P) { return MakeShared<FJsonValueArray>(TArray<FValue>{
        MakeShared<FJsonValueNumber>(P.X), MakeShared<FJsonValueNumber>(P.Y), MakeShared<FJsonValueNumber>(P.Z)}); }
    FJson Box(const FBox& B)
    {
        auto O = MakeShared<FJsonObject>();
        O->SetField(TEXT("min_cm"), Vec(B.Min)); O->SetField(TEXT("max_cm"), Vec(B.Max)); return O;
    }
    FString Hash(const FString& Text)
    {
        FTCHARToUTF8 Utf8(*Text); uint8 Digest[20]; FSHA1::HashBuffer(Utf8.Get(), Utf8.Length(), Digest);
        return BytesToHex(Digest, 20);
    }
    bool Fail(Contract::FDiagnostic& Error, const TCHAR* Code, const FString& Message)
    {
        Error = Contract::FDiagnostic::Failure(Code, Message, TEXT("scene_analysis")); return false;
    }
    struct FShape
    {
        FString Id, ActorId, ManagedId, ActorGuid, ComponentName, Class, MeshPath, Parent;
        FString Label, Folder, Representation, Unsupported, Dependencies, BindingDependencies, ContentFingerprint;
        FString VolumeRelation, SplineKey;
        FMatrix44d Matrix = FMatrix44d::Identity;
        FMatrix44d InstanceMatrix = FMatrix44d::Identity;
        FVector RegionBuildScale = FVector::OneVector;
        FMatrix44d RegionToWorld() const {
            return RegionBuildScale==FVector::OneVector ? Matrix : FScaleMatrix(RegionBuildScale)*Matrix;
        }
        FTransform ComponentWorld = FTransform::Identity, Relative = FTransform::Identity;
        FBox Bounds = FBox(ForceInit);
        FBox LocalBounds = FBox(ForceInit);
        FSharedGeometry Geometry;
        TWeakObjectPtr<USceneComponent> Component;
        TWeakObjectPtr<UStaticMesh> StaticMesh;
        uint64 ObjectVersion = 0;
        uint64 MeshVersion = 0;
        int32 Instance = INDEX_NONE;
        bool bVisible = true, bChanged = false, bDeleted = false, bGeometry = false;
        bool bMaterializedGeometryAvailable = false;
        bool bTerrain = false, bTerrainProxy = false, bSplineMesh = false, bEmptyRegion = false;
        bool bHasRegionPartner = false;
        int32 ReplacementRegion = INDEX_NONE;
        bool bMainPassEligible = false;
        bool bExplicitReverseCulling = false, bRegionReverseWinding = false;
        bool bRoot=false,bAbsoluteLocation=false,bAbsoluteRotation=false,bAbsoluteScale=false;
    };
    struct FRecord
    {
        FString Ref, RequestId, WorkspaceRoot, WorkspaceFingerprint, PreparedBundleFingerprint, WorldPath;
        TWeakObjectPtr<UWorld> World;
        TArray<FShape> Shapes;
        TArray<FShape> ScopedOutShapes;
        TSharedPtr<FRecord,ESPMode::ThreadSafe> SurfaceOverlap;
        TArray<FBox> Regions;
        TArray<FBox> DraftPlacementBounds;
        TMap<FString, FString> Baseline;
        TMap<FString, FString> RegionMutableGeometry;
        TArray<FValue> Facts, SurfaceTotals;
        TArray<FValue> AppliedRecheck;
        FJson AppliedSummary;
        TArray<FString> Limitations;
        double Margin = 0, Near = .01, CaptureMs = 0, ComputeMs = 0;
        int32 CandidatePairs = 0, AnalyzedPairs = 0, Changed = 0;
        bool bGeometryRequested = false, bPending = false, bComplete = false, bCancelled = false;
        bool bScopeUnknown = false;
        bool bReplacement = false;
        bool bMainPassGeometryOnly = false;
        FString RegionMode;
        FString VolumeRef, VolumeSourceId;
        int32 VolumeMatches = 0;
        bool bContours = false, bRegionScanComplete = true, bRegionCoverageComplete = true;
        double HighlightSeconds = 0;
        struct FHighlight {TArray<FVector> Points; bool bCoplanar;};
        TArray<FHighlight> Highlights;
        int32 DrawnContours = 0;
        int64 TriangleBudget = 4000000, VisitedTriangles = 0, ClipPairs = 0, CandidateTriangles = 0;
        int64 ConfirmedFragments = 0, NearFragments = 0;
        int64 RegionSourceTriangles=0, RegionSourceArrayBytes=0;
        int32 RegionUniqueSources=0, RegionBuiltIndices=0;
        double RegionCaptureMs=0, RegionIndexMs=0;
        uint64 WorldVersion = 0, WorldSettingsVersion = 0;
        TAtomic<bool> bSuperseded{false};
        FString Failure;
        FCriticalSection Mutex;
    };
    struct FCache
    {
        struct FWorldIndex
        {
            TWeakObjectPtr<UWorld> World;
            TMap<FString,FShape> Shapes;
            TArray<FString> MinX;
            TArray<double> PrefixMaxX;
        };
        struct FJob { FString RequestId; TFunction<bool()> IsCancelled; TFunction<void()> Complete; };
        FCriticalSection Mutex, Worker;
        TArray<FJob> Jobs;
        bool bWorkerActive=false;
        TAtomic<bool> bShuttingDown{false};
        TFuture<void> WorkerFuture;
        FDelegateHandle ModifiedHandle,PropertyHandle,TransactionHandle;
        TMap<FString, TSharedPtr<FRecord, ESPMode::ThreadSafe>> Records;
        TArray<FString> Order;
        TMap<FString, FString> Requests;
        TMap<FString, FSharedGeometry> Geometry;
        FSharedGeometry LastReplacement;
        FString LastReplacementDigest;
        TArray<TPair<TWeakPtr<FGeometry,ESPMode::ThreadSafe>,int64>> Allocations;
        TMap<FString, FGeometryPairResult> PairResults;
        int64 PairBytes=0;
        TMap<FObjectKey, uint64> Versions;
        TArray<FWorldIndex> Worlds;
        uint64 Serial = 1;
        FCache()
        {
            ModifiedHandle=FCoreUObjectDelegates::OnObjectModified.AddLambda([this](UObject* Object)
            {
                if (Object) Versions.FindOrAdd(FObjectKey(Object)) = ++Serial;
            });
            PropertyHandle=FCoreUObjectDelegates::OnObjectPropertyChanged.AddLambda([this](UObject* Object, FPropertyChangedEvent&)
            {
                if (Object) Versions.FindOrAdd(FObjectKey(Object)) = ++Serial;
            });
            TransactionHandle=FCoreUObjectDelegates::OnObjectTransacted.AddLambda([this](UObject* Object, const FTransactionObjectEvent&)
            {if(Object)Versions.FindOrAdd(FObjectKey(Object))=++Serial;});
        }
        uint64 Version(UObject* Object)
        {
            if(!Object)return 0;
            const FObjectKey Key(Object);if(const uint64* V=Versions.Find(Key))return *V;
            const uint64 V=++Serial;Versions.Add(Key,V);return V;
        }
    };
    FCache* GCache=nullptr;
    FCache& Cache() { if(!GCache)GCache=new FCache();return *GCache; }

    FString ShapeSignature(const FShape& S)
    {
        FString Text = S.Id + S.MeshPath + S.Parent + S.Class + S.Dependencies + S.ContentFingerprint
            + BytesToHex(reinterpret_cast<const uint8*>(&S.Matrix.M[0][0]),sizeof(double)*16)
            + BytesToHex(reinterpret_cast<const uint8*>(&S.Bounds.Min),sizeof(FVector))
            + BytesToHex(reinterpret_cast<const uint8*>(&S.Bounds.Max),sizeof(FVector))
            + FString::Printf(TEXT("|%llu|%d|%d|%d|%d|"), S.ObjectVersion, S.Instance, S.bVisible,
                S.bExplicitReverseCulling, S.ComponentWorld.GetDeterminant()<0);
        return Hash(Text);
    }

    FString BindingSignature(const FShape& S)
    {
        // Persistent import reloads the World for independent readback. UObject
        // lifetimes invalidate caches, but are not semantic geometry changes.
        // Certify exact identities, measured state and asset dependencies instead.
        return Hash(S.Id+S.ActorGuid+S.ManagedId+S.MeshPath+S.Parent+S.Class+S.BindingDependencies+S.ContentFingerprint
            +BytesToHex(reinterpret_cast<const uint8*>(&S.Matrix.M[0][0]),sizeof(double)*16)
            +BytesToHex(reinterpret_cast<const uint8*>(&S.Bounds.Min),sizeof(FVector))
            +BytesToHex(reinterpret_cast<const uint8*>(&S.Bounds.Max),sizeof(FVector))
            +FString::Printf(TEXT("|%d|%d|"),S.Instance,S.bVisible));
    }

    bool IsMainPassPrimitiveEligible(const FShape& Shape, const UPrimitiveComponent* Primitive, bool bGameView)
    {
        return Primitive && Shape.bVisible && Primitive->IsRegistered() && Primitive->bRenderInMainPass
            && (!bGameView || (!Primitive->bHiddenInGame && !Primitive->GetOwner()->IsHidden()));
    }

    // A spline can change without replacing the mesh or moving the component.
    // Include the slice inputs even when old and new bounds happen to coincide.
    FString SplineGeometryKey(const USplineMeshComponent& Spline)
    {
        const FSplineMeshParams& P = Spline.SplineParams;
        const FVector Up = Spline.GetSplineUpDir();
        const double Values[] = {
            P.StartPos.X, P.StartPos.Y, P.StartPos.Z, P.EndPos.X, P.EndPos.Y, P.EndPos.Z,
            P.StartTangent.X, P.StartTangent.Y, P.StartTangent.Z, P.EndTangent.X, P.EndTangent.Y, P.EndTangent.Z,
            P.StartScale.X, P.StartScale.Y, P.EndScale.X, P.EndScale.Y, P.StartRoll, P.EndRoll,
            P.StartOffset.X, P.StartOffset.Y, P.EndOffset.X, P.EndOffset.Y,
            Up.X, Up.Y, Up.Z, Spline.SplineBoundaryMin, Spline.SplineBoundaryMax,
            double(Spline.GetForwardAxis()), Spline.bSmoothInterpRollScale ? 1.0 : 0.0
        };
        return TEXT("|s:") + Hash(BytesToHex(reinterpret_cast<const uint8*>(Values), sizeof(Values)));
    }

    bool HasSourceGeometryProvider(const FShape& Shape)
    {
        return Shape.bGeometry && (Shape.StaticMesh.IsValid() || Shape.Representation == TEXT("dynamic_mesh_snapshot"));
    }

    bool IsMainPassGeometryConsumer(const FShape& Shape)
    {
        return Shape.bMainPassEligible && HasSourceGeometryProvider(Shape);
    }

    bool HasGeometrySnapshot(const FShape& Shape)
    {
        return Shape.Geometry.IsValid() || Shape.bMaterializedGeometryAvailable;
    }

    bool IsRegionConsumer(const FShape& S)
    {
        return S.bMainPassEligible && !S.bTerrainProxy && (HasSourceGeometryProvider(S) || S.bTerrain || S.bSplineMesh);
    }

    FString RegionBinding(const FShape& S)
    {
        if (const auto* Terrain=Cast<ULandscapeComponent>(S.Component.Get()))
            return BindingSignature(S)+LandscapeRegionRevision(*Terrain);
        if (auto* Dynamic=Cast<UDynamicMeshComponent>(S.Component.Get()))
        {
            const auto* Source=Dynamic->GetDynamicMesh();
            return BindingSignature(S)+(Source && Dynamic->GetRenderMesh()==Source->GetMeshPtr()
                ?TEXT("|dynamic:source"):TEXT("|dynamic:unavailable"));
        }
        return BindingSignature(S)+FString::Printf(TEXT("|cull:%d:%d"),S.bExplicitReverseCulling,S.ComponentWorld.GetDeterminant()<0);
    }

    bool CaptureShapes(UWorld& World, TArray<FShape>& Shapes)
    {
        check(IsInGameThread());
        for (TActorIterator<AActor> It(&World); It; ++It)
        {
            if(Shapes.Num()>=MaxInventoryObjects)return false;
            AActor* Actor = *It;
            TInlineComponentArray<USceneComponent*> Components(Actor);
            if(Components.IsEmpty())
            {
                FShape S;S.Id=Actor->GetPathName();S.ActorId=S.Id;S.ManagedId=UeAgentLevelAuthoring::GetManagedActorId(*Actor);
                S.ActorGuid=Actor->GetActorGuid().ToString(EGuidFormats::DigitsWithHyphens);S.Class=Actor->GetClass()->GetPathName();
                S.Label=Actor->GetActorLabel();S.Folder=Actor->GetFolderPath().ToString();S.ComponentWorld=Actor->GetActorTransform();
                S.Matrix=S.ComponentWorld.ToMatrixWithScale();S.Bounds=FBox(Actor->GetActorLocation(),Actor->GetActorLocation());
                S.ObjectVersion=Cache().Version(Actor);S.bRoot=true;Shapes.Add(MoveTemp(S));
            }
            for (USceneComponent* Component : Components)
            {
                if(Shapes.Num()>=MaxInventoryObjects)return false;
                if (!IsValid(Component) || Component->IsVisualizationComponent() || Component->IsA<UDebugDrawComponent>()) continue;
                FShape S;
                S.Id = Component->GetPathName(); S.ActorId = Actor->GetPathName();
                S.ManagedId = UeAgentLevelAuthoring::GetManagedActorId(*Actor);
                S.ActorGuid = Actor->GetActorGuid().ToString(EGuidFormats::DigitsWithHyphens);
                S.Label = Actor->GetActorLabel(); S.Folder = Actor->GetFolderPath().ToString();
                S.ComponentName = Component->GetName(); S.Class = Component->GetClass()->GetPathName();
                S.Component = Component; S.Parent = Component->GetAttachParent() ? Component->GetAttachParent()->GetPathName() : FString();
                S.ComponentWorld=Component->GetComponentTransform();S.Relative=Component->GetRelativeTransform();
                S.bRoot=Actor->GetRootComponent()==Component;
                S.bAbsoluteLocation=Component->IsUsingAbsoluteLocation();S.bAbsoluteRotation=Component->IsUsingAbsoluteRotation();S.bAbsoluteScale=Component->IsUsingAbsoluteScale();
                S.Matrix = Component->GetComponentTransform().ToMatrixWithScale();
                S.bVisible = Component->IsVisible() && !Actor->IsHiddenEd();
                S.bMainPassEligible = IsMainPassPrimitiveEligible(S, Cast<UPrimitiveComponent>(Component), false);
                S.ObjectVersion = HashCombineFast(Cache().Version(Actor), Cache().Version(Component));
                S.Dependencies=FString::Printf(TEXT("%llu|%llu"),Cache().Version(Actor),Cache().Version(Component));
                S.Dependencies+=FString::Printf(TEXT("|%llu|%llu"),Cache().Version(Actor->GetClass()),Cache().Version(Actor->GetClass()->ClassGeneratedBy));
                S.BindingDependencies=FString::Printf(TEXT("|%llu|%llu"),Cache().Version(Actor->GetClass()),Cache().Version(Actor->GetClass()->ClassGeneratedBy));
                S.Bounds = Component->Bounds.GetBox();
                if (!S.Bounds.IsValid) S.Bounds = FBox(Component->GetComponentLocation(), Component->GetComponentLocation());
                S.bTerrain=Component->IsA<ULandscapeComponent>();
                if (S.bTerrain) S.LocalBounds=Component->CalcBounds(FTransform::Identity).GetBox();
                S.bTerrainProxy=Component->IsA<ULandscapeNaniteComponent>();
                S.bSplineMesh=Component->IsA<USplineMeshComponent>();
                if (auto* Static = Cast<UStaticMeshComponent>(Component))
                {
                    S.StaticMesh = Static->GetStaticMesh();
                    S.bExplicitReverseCulling = Static->IsReverseCulling();
                    if (UStaticMesh* Mesh = S.StaticMesh.Get())
                    {
                        S.MeshPath = Mesh->GetPathName(); S.LocalBounds = Mesh->GetBoundingBox();
                        S.ObjectVersion = HashCombineFast(S.ObjectVersion, Cache().Version(Mesh));
                        S.MeshVersion=Cache().Version(Mesh);
                        S.Dependencies+=FString::Printf(TEXT("|%llu"),Cache().Version(Mesh));
                        S.BindingDependencies+=FString::Printf(TEXT("|%llu"),Cache().Version(Mesh));
                        S.bGeometry = true;
                        if (const auto* Spline = Cast<USplineMeshComponent>(Static))
                        {
                            S.SplineKey = SplineGeometryKey(*Spline);
                            S.Dependencies += S.SplineKey;
                            S.BindingDependencies += S.SplineKey;
                            S.Representation = TEXT("spline_mesh_source_lod0");
                            S.LocalBounds = Spline->CalcBounds(FTransform::Identity).GetBox();
                            S.Bounds = Spline->CalcBounds(S.ComponentWorld).GetBox();
                        }
                        else
                        {
                            S.Bounds = S.LocalBounds.TransformBy(S.Matrix);
                            S.Representation = TEXT("static_mesh_source_lod0");
                        }
                    }
                    for (int32 I = 0; I < Static->GetNumMaterials(); ++I)
                    {
                        S.ObjectVersion = HashCombineFast(S.ObjectVersion, Cache().Version(Static->GetMaterial(I)));
                        S.Dependencies+=FString::Printf(TEXT("|%llu"),Cache().Version(Static->GetMaterial(I)));
                        S.BindingDependencies+=FString::Printf(TEXT("|%llu"),Cache().Version(Static->GetMaterial(I)));
                    }
                    if (auto* Instances = Cast<UInstancedStaticMeshComponent>(Static))
                    {
                        for (int32 I = 0; I < Instances->GetInstanceCount(); ++I)
                        {
                            if(Shapes.Num()>=MaxInventoryObjects)return false;
                            FShape Row = S; Row.Instance = I; Row.Id += FString::Printf(TEXT("#instance:%d"), I);
                            if (!Instances->PerInstanceSMData.IsValidIndex(I)) Row.Unsupported = TEXT("instance_transform_unavailable");
                            else
                            {
                                // GetInstanceTransform decomposes this native matrix into FTransform,
                                // losing shear. Preserve the actual instance matrix and row-vector order.
                                Row.InstanceMatrix=Instances->PerInstanceSMData[I].Transform;
                                Row.Matrix=Row.InstanceMatrix*S.Matrix;Row.Bounds=S.LocalBounds.TransformBy(Row.Matrix);
                            }
                            Shapes.Add(MoveTemp(Row));
                        }
                        if (Instances->GetInstanceCount() == 0) { S.bGeometry = false; Shapes.Add(MoveTemp(S)); }
                        continue;
                    }
                }
                else if (Component->IsA<UDynamicMeshComponent>())
                {
                    S.bGeometry=true;
                    S.Representation=TEXT("dynamic_mesh_snapshot");
                    S.LocalBounds=Component->CalcBounds(FTransform::Identity).GetBox();
                }
                else if (Cast<UPrimitiveComponent>(Component)) { S.bGeometry = true; S.Unsupported = TEXT("component_geometry_provider_unavailable"); }
                Shapes.Add(MoveTemp(S));
            }
        }
        Shapes.Sort([](const FShape& A, const FShape& B) { return A.Id < B.Id; });
        return true;
    }

    // Keep component/instance membership and bounds independently of collision. A
    // cheap live inventory also catches edits that bypass UObject notifications;
    // reflection, mesh extraction and pair comparison stay local to the query.
    FCache::FWorldIndex* RefreshIndex(UWorld& World,TArray<FShape>& Snapshot)
    {
        if(!CaptureShapes(World,Snapshot))return nullptr;
        auto& Worlds=Cache().Worlds;
        Worlds.RemoveAll([](const auto& I){return !I.World.IsValid();});
        auto* Index=Worlds.FindByPredicate([&](const auto& I){return I.World.Get()==&World;});
        if(!Index){Index=&Worlds.AddDefaulted_GetRef();Index->World=&World;}
        TSet<FString> Seen;bool BoundsChanged=false;
        for(const auto& S:Snapshot)
        {
            Seen.Add(S.Id);const auto* Old=Index->Shapes.Find(S.Id);
            if(!Old || Old->Bounds!=S.Bounds)BoundsChanged=true;
            if(!Old || ShapeSignature(*Old)!=ShapeSignature(S) || Old->bMainPassEligible!=S.bMainPassEligible)Index->Shapes.Add(S.Id,S);
        }
        for(auto It=Index->Shapes.CreateIterator();It;++It)if(!Seen.Contains(It.Key())){It.RemoveCurrent();BoundsChanged=true;}
        if(BoundsChanged)
        {
            Index->Shapes.GetKeys(Index->MinX);
            Index->MinX.Sort([&](const FString& A,const FString& B){return Index->Shapes.FindChecked(A).Bounds.Min.X<Index->Shapes.FindChecked(B).Bounds.Min.X;});
            Index->PrefixMaxX.Reset(Index->MinX.Num());
            double Maximum=-TNumericLimits<double>::Max();
            for (const auto& Id:Index->MinX)
            {
                Maximum=FMath::Max(Maximum,Index->Shapes.FindChecked(Id).Bounds.Max.X);
                Index->PrefixMaxX.Add(Maximum);
            }
        }
        return Index;
    }

    TSet<FString> Neighbors(const FCache::FWorldIndex& Index,const TArray<FBox>& Regions,double Margin)
    {
        TSet<FString> Result;
        for(const auto& Region:Regions)
        {
            const FBox Search=Region.ExpandBy(Margin);
            for(int32 I=Algo::LowerBound(Index.PrefixMaxX,Search.Min.X); I<Index.MinX.Num(); ++I)
            {
                const FString& Id=Index.MinX[I];
                const auto& S=Index.Shapes.FindChecked(Id);
                if(S.Bounds.Min.X>Search.Max.X)break;
                if(S.Bounds.Intersect(Search))Result.Add(Id);
            }
        }
        return Result;
    }

    void CopySourceTriangles(const FMeshDescription& Source, FGeometry& G)
    {
        const FMeshDescription* Description = &Source;
        FStaticMeshConstAttributes Attributes(*Description);
        const auto Positions = Attributes.GetVertexPositions();
        TMap<FVertexID,int32> Indices;
        for (FVertexID V : Description->Vertices().GetElementIDs())
        {
            const FVector3d P(Positions[V]);
            Indices.Add(V,G.Mesh.Vertices.Add(P));
            G.CapturedLocalBounds += P;
        }
        for (FTriangleID T:Description->Triangles().GetElementIDs())
        {
            const auto V=Description->GetTriangleVertices(T);
            G.Mesh.Triangles.Add({Indices[V[0]],Indices[V[1]],Indices[V[2]]});
            G.Mesh.SourceFaces.Emplace(T.GetValue(),Description->GetTrianglePolygonGroup(T).GetValue());
        }
    }

    FVector MeshBuildScale(const UStaticMesh& Mesh)
    {
        return Mesh.IsSourceModelValid(0) ? Mesh.GetSourceModel(0).BuildSettings.BuildScale3D : FVector::OneVector;
    }

    // Same position transform as USplineMeshComponent::PropagateSplineDeformationToMesh.
    // Work on the owned CPU snapshot only. Render buffers already include build scale.
    bool ApplySplineSlices(const USplineMeshComponent& Spline, FGeometry& G, const FVector& Scale)
    {
        check(IsInGameThread());
        const auto Axis = Spline.GetForwardAxis();
        FTransform Slice;
        TOptional<float> LastDistance;
        G.CapturedLocalBounds.Init();
        for (auto& Point : G.Mesh.Vertices)
        {
            FVector P = Point * Scale;
            double& Along = USplineMeshComponent::GetAxisValueRef(P, Axis);
            const float Distance = static_cast<float>(Along);
            Along = 0;
            if (!FMath::IsFinite(Distance)) return false;
            if (!LastDistance.IsSet() || Distance != LastDistance.GetValue())
            {
                Slice = Spline.CalcSliceTransform(Distance);
                LastDistance = Distance;
            }
            Point = Slice.TransformPosition(P);
            if (Point.ContainsNaN()) return false;
            G.CapturedLocalBounds += Point;
        }
        return true;
    }

    bool ReverseSplineFacing(const USplineMeshComponent& Spline)
    {
        const FVector2D Scale = Spline.GetStartScale();
        return (Scale.X < 0) != (Scale.Y < 0);
    }

    bool ReserveGeometryMemory(const FSharedGeometry& Geometry,int64 Bytes)
    {
        auto& C=Cache();
        auto UsedBytes=[&]()
        {
            C.Allocations.RemoveAll([](const auto& A){return !A.Key.IsValid();});
            int64 Used=0;
            for (const auto& A:C.Allocations) Used+=A.Value;
            return Used;
        };
        if (UsedBytes()+Bytes>MaxGeometryBytes)
        {
            C.Geometry.Empty();
            C.LastReplacement.Reset();
            C.LastReplacementDigest.Reset();
            if (UsedBytes()+Bytes>MaxGeometryBytes) return false;
        }
        C.Allocations.Add({Geometry,Bytes});
        return true;
    }

    // Only on the game thread. Preserve sparse source IDs and material IDs and
    // fingerprint exactly the data consumed even if a direct edit leaves bounds unchanged.
    FString ReadDynamicSource(const UE::Geometry::FDynamicMesh3& Mesh,FSharedGeometry Geometry={},bool bHash=true)
    {
        FSHA1 Digest;
        TMap<int32,int32> Indices;
        if (Geometry)
        {
            Indices.Reserve(Mesh.VertexCount());
            Geometry->Mesh.Vertices.Reserve(Mesh.VertexCount());
            Geometry->Mesh.Triangles.Reserve(Mesh.TriangleCount());
            Geometry->Mesh.SourceFaces.Reserve(Mesh.TriangleCount());
        }
        const auto* Materials=Mesh.HasAttributes()?Mesh.Attributes()->GetMaterialID():nullptr;
        auto HashValue=[&](const auto& Value){Digest.Update(reinterpret_cast<const uint8*>(&Value),sizeof(Value));};
        if (bHash) {HashValue(Mesh.VertexCount());HashValue(Mesh.TriangleCount());}
        for (const int32 Id:Mesh.VertexIndicesItr())
        {
            const auto P=Mesh.GetVertex(Id);
            if (bHash) {HashValue(Id);HashValue(P);}
            if (Geometry)
            {
                Indices.Add(Id,Geometry->Mesh.Vertices.Add(P));
                Geometry->CapturedLocalBounds += P;
            }
        }
        for (const int32 Id:Mesh.TriangleIndicesItr())
        {
            const auto T=Mesh.GetTriangle(Id);
            const int32 Material=Materials?Materials->GetValue(Id):INDEX_NONE;
            if (bHash) {HashValue(Id);HashValue(T);HashValue(Material);}
            if (Geometry)
            {
                Geometry->Mesh.Triangles.Add({Indices[T.A],Indices[T.B],Indices[T.C]});
                Geometry->Mesh.SourceFaces.Emplace(Id,Material);
            }
        }
        if (!bHash) return {};
        uint8 Bytes[20]; Digest.Final(); Digest.GetHash(Bytes);
        return BytesToHex(Bytes,UE_ARRAY_COUNT(Bytes));
    }

    // A regional query accepts a pair only when both world triangle AABBs
    // intersect the query box. Preserve entire faces, including triangles that
    // cross the box with all three vertices outside. The subset belongs to
    // this placement and snapshot only, never to the asset cache.
    bool CopyRegionFaces(const FMeshDescription& Source,FGeometry& Geometry,FShape& Shape,const FBox& Domain,
        TFunctionRef<bool(int64,int64)> Reserve)
    {
        const auto Positions=FStaticMeshConstAttributes(Source).GetVertexPositions();
        const FMatrix44d ToWorld=Shape.RegionToWorld();
        for (const FVertexID V:Source.Vertices().GetElementIDs())
        {
            const FVector P(Positions[V]);
            if (P.ContainsNaN()) {Shape.Unsupported=TEXT("non_finite_vertex");return false;}
            Geometry.CapturedLocalBounds+=P;
        }
        TArray<FTriangleID> Faces;
        TMap<FVertexID,int32> Remap;
        for (const FTriangleID T:Source.Triangles().GetElementIDs())
        {
            const auto V=Source.GetTriangleVertices(T);
            FBox World(ForceInit);
            for (int32 I=0;I<3;++I) World+=FVector(ToWorld.TransformPosition(FVector(Positions[V[I]])));
            if (!Domain.Intersect(World)) continue;
            Faces.Add(T);
            for (int32 I=0;I<3;++I) Remap.FindOrAdd(V[I],INDEX_NONE);
            if (Remap.Num()>MaxCapturedVertices || int64(Faces.Num())*192>MaxGeometryBytes)
            {
                Shape.Unsupported=TEXT("geometry_memory_budget_exceeded");
                return false;
            }
        }
        if (Faces.IsEmpty())
        {
            if (Source.Triangles().Num()==0) {Shape.Unsupported=TEXT("empty_or_unavailable_geometry");return false;}
            Shape.bEmptyRegion=true;
            return true;
        }
        if (!Reserve(Remap.Num(),Faces.Num())) return false;
        auto& Mesh=Geometry.Mesh;
        Mesh.Vertices.Reserve(Remap.Num());
        Mesh.Triangles.Reserve(Faces.Num());
        Mesh.SourceFaces.Reserve(Faces.Num());
        for (auto& Entry:Remap) Entry.Value=Mesh.Vertices.Add(FVector(Positions[Entry.Key]));
        for (const FTriangleID T:Faces)
        {
            const auto V=Source.GetTriangleVertices(T);
            Mesh.Triangles.Add({Remap[V[0]],Remap[V[1]],Remap[V[2]]});
            Mesh.SourceFaces.Emplace(T.GetValue(),Source.GetTrianglePolygonGroup(T).GetValue());
        }
        return true;
    }

    FSharedGeometry CaptureMesh(FShape& Shape, int64& CapturedVertices, const TArray<FBox>* RegionBoxes=nullptr,
        bool bIncludeHidden=false, const FBox* StaticDomain=nullptr)
    {
        check(IsInGameThread());
        if (!Shape.bGeometry || (!bIncludeHidden && !Shape.bVisible) || !Shape.Unsupported.IsEmpty()) return nullptr;
        auto& C = Cache();
        const FString Key = Shape.MeshPath.IsEmpty() ? Shape.Id + FString::Printf(TEXT("|%llu"), Shape.ObjectVersion)
            : Shape.MeshPath + FString::Printf(TEXT("|%llu"), C.Version(Shape.StaticMesh.Get())) + Shape.SplineKey;
        if (!StaticDomain)
            if (FSharedGeometry* Existing = C.Geometry.Find(Key)) return *Existing;
        FSharedGeometry G = MakeShared<FGeometry, ESPMode::ThreadSafe>();
        G->Mesh.Revision=++C.Serial;
        auto ReserveGeometry=[&](int64 Vertices,int64 Triangles)
        {
            if(CapturedVertices+Vertices>MaxCapturedVertices || !ReserveGeometryMemory(G,Vertices*32+Triangles*192))
            {
                Shape.Unsupported=TEXT("geometry_memory_budget_exceeded");
                return false;
            }
            return true;
        };
        if (RegionBoxes && Shape.bTerrain)
        {
            if (!CaptureLandscapeRegion(*CastChecked<ULandscapeComponent>(Shape.Component.Get()),Shape.Matrix,Shape.Bounds,*RegionBoxes,*G,ReserveGeometry,Shape.Unsupported)) return nullptr;
            if (G->Mesh.Triangles.IsEmpty()) {Shape.bEmptyRegion=true; return G;}
        }
        else if (UStaticMesh* Static = Shape.StaticMesh.Get())
        {
            const FMeshDescription* Description = Static->GetMeshDescription(0);
            if (!Description) { Shape.Unsupported = TEXT("source_lod0_unavailable"); return nullptr; }
            if (StaticDomain)
            {
                if (!CopyRegionFaces(*Description,*G,Shape,*StaticDomain,ReserveGeometry)) return nullptr;
                if (Shape.bEmptyRegion) return G;
            }
            else
            {
                if (!ReserveGeometry(Description->Vertices().Num(),Description->Triangles().Num())) return nullptr;
                CopySourceTriangles(*Description,*G);
            }
            if (Shape.bSplineMesh)
            {
                const auto* Spline = Cast<USplineMeshComponent>(Shape.Component.Get());
                if (!Spline || Spline->GetStaticMesh() != Static || !ApplySplineSlices(*Spline, *G, MeshBuildScale(*Static)))
                {
                    Shape.Unsupported = TEXT("spline_deformation_unavailable");
                    return nullptr;
                }
            }
            G->Limitations.Add(TEXT("source_lod0_not_final_render_lod_nanite_or_material_deformation"));
        }
        else if (auto* Dynamic = Cast<UDynamicMeshComponent>(Shape.Component.Get()))
        {
            auto* Source=Dynamic->GetDynamicMesh();
            if (!Source || (RegionBoxes && Dynamic->GetRenderMesh()!=Source->GetMeshPtr()))
            {
                Shape.Unsupported=Source?TEXT("dynamic_render_postprocessor_unpredicted"):TEXT("dynamic_mesh_unavailable");
                return nullptr;
            }
            Source->ProcessMesh([&](const UE::Geometry::FDynamicMesh3& Mesh)
            {
                if (!ReserveGeometry(Mesh.VertexCount(),Mesh.TriangleCount())) return;
                if (Shape.ContentFingerprint.IsEmpty()) Shape.ContentFingerprint=ReadDynamicSource(Mesh,G);
                else ReadDynamicSource(Mesh,G,false);
            });
            if (!Shape.Unsupported.IsEmpty()) return nullptr;
            // Dynamic meshes can be mutated without UObject property notifications.
            G->Limitations.Add(TEXT("dynamic_snapshot_requires_recapture"));
        }
        if (G->Mesh.Vertices.IsEmpty()) { Shape.Unsupported = TEXT("empty_or_unavailable_geometry"); return nullptr; }
        CapturedVertices += G->Mesh.Vertices.Num();
        if (StaticDomain) return G;
        if (C.Geometry.Num() >= MaxGeometryCache) C.Geometry.Empty();
        if (!Shape.MeshPath.IsEmpty()) C.Geometry.Add(Key, G);
        return G;
    }

    bool CaptureMutableFingerprint(FShape& Shape)
    {
        auto* Dynamic=Cast<UDynamicMeshComponent>(Shape.Component.Get());if(!Dynamic)return true;
        if (!Dynamic->GetDynamicMesh()) {Shape.Unsupported=TEXT("dynamic_mesh_unavailable");return false;}
        bool Complete=true;
        Dynamic->GetDynamicMesh()->ProcessMesh([&](const UE::Geometry::FDynamicMesh3& Mesh)
        {
            if(Mesh.VertexCount()>MaxCapturedVertices || Mesh.TriangleCount()>MaxCapturedVertices*4)
            {Complete=false;return;}
            Shape.ContentFingerprint=ReadDynamicSource(Mesh);
        });
        if(!Complete){Shape.Unsupported=TEXT("mutable_geometry_version_unavailable_within_budget");return false;}
        return true;
    }

    bool PatchTransform(const FJson& Value, UeAgentLevelAuthoring::ETransformFrame Frame,
        FTransform& Transform, Contract::FDiagnostic& Error)
    {
        if (!Value) return true;
        UeAgentLevelAuthoring::FTransformPatch Patch;
        if (!UeAgentLevelAuthoring::ParseTransformPatch(Value, Frame, Patch, Error)) return false;
        UeAgentLevelAuthoring::ApplyTransformPatch(Patch, Transform); return true;
    }
    void Change(FRecord& R, FShape& S)
    {
        if (!S.bChanged) { R.Regions.Add(S.Bounds); S.bChanged = true; ++R.Changed; }
    }
    void ProjectStaticMesh(FShape& Shape,UStaticMesh* Mesh)
    {
        if (Shape.bSplineMesh && Mesh)
        {
            // A different asset changes the native slice domain. The live component
            // cannot describe a future rebuild until the new mesh is installed.
            if (Shape.StaticMesh.Get() != Mesh) Shape.Unsupported=TEXT("native_property_effect_not_predictable");
            return;
        }
        Shape.StaticMesh=Mesh;
        Shape.MeshPath=Mesh ? Mesh->GetPathName() : FString();
        Shape.Geometry.Reset();
        Shape.Unsupported.Empty();
        Shape.Representation=Mesh ? TEXT("static_mesh_source_lod0") : FString();
        Shape.LocalBounds=Mesh ? Mesh->GetBoundingBox() : FBox(ForceInit);
        const bool bEmptyInstancer=Shape.Instance==INDEX_NONE && Cast<UInstancedStaticMeshComponent>(Shape.Component.Get());
        Shape.bGeometry=Mesh && !bEmptyInstancer;
    }
    bool ProjectBundle(UWorld& World, const FJson& Bundle, FRecord& R, Contract::FDiagnostic& Error)
    {
        const auto Units = Object(Bundle, TEXT("units"));
        if (!Units) return Fail(Error, TEXT("scene_bundle_missing"), TEXT("Prepared Level bundle has no units."));
        // Actor transforms precede relative component transforms, independent of JSON ordering.
        TArray<FJson> Rows;
        TSet<FString> WorldOverrides,RelativeEdits;
        for (const auto& Pair : Units->Values) if (Pair.Value->Type == EJson::Object) Rows.Add(Pair.Value->AsObject());
        Rows.Sort([](const FJson& A, const FJson& B) { return String(Object(A,TEXT("target")),TEXT("component_name")).IsEmpty() && !String(Object(B,TEXT("target")),TEXT("component_name")).IsEmpty(); });
        for (const FJson& Row : Rows)
        {
            FJson Target = Object(Row,TEXT("target")), Extension = Object(Row,TEXT("provider_extension"));
            if (!Target) continue;
            const FString Component = String(Target,TEXT("component_name"));
            const FString Managed = String(Target, Component.IsEmpty() ? TEXT("managed_id") : TEXT("owner_managed_id"));
            const FString Guid = String(Target, Component.IsEmpty() ? TEXT("actor_guid") : TEXT("owner_actor_guid"));
            const FString Path = String(Target,TEXT("object_path"));
            const FString Operation = String(Row,TEXT("operation"));
            if (Managed.IsEmpty() && Guid.IsEmpty() && Path.IsEmpty())
            {
                // The unchanged root unit is also present in every bundle. Only
                // actual WorldSettings/topology edits have properties/extension.
                if(!Array(Row,TEXT("properties")).IsEmpty() || (Extension && !Extension->Values.IsEmpty()))
                {R.bScopeUnknown=true;R.Limitations.AddUnique(TEXT("world_settings_or_topology_effects_not_predicted"));}
                continue;
            }
            TArray<int32> Matches;
            for (int32 I = 0; I < R.Shapes.Num(); ++I)
            {
                const auto& S = R.Shapes[I];
                if ((!Managed.IsEmpty() && S.ManagedId != Managed) || (!Guid.IsEmpty() && !S.ActorGuid.Equals(Guid,ESearchCase::IgnoreCase))
                    || (!Path.IsEmpty() && S.ActorId != Path) || (!Component.IsEmpty() && S.ComponentName != Component)) continue;
                Matches.Add(I);
            }
            TMap<FString,FString> Placement;
            if (Component.IsEmpty() && !UeAgentLevelAuthoring::ResolvePlacementSelectors(Extension,Placement,Error)) return false;
            if (Matches.IsEmpty() && Operation != TEXT("remove"))
            {
                FShape S; S.ActorId = TEXT("proposed:") + (!Managed.IsEmpty() ? Managed : Guid);
                S.ManagedId = Managed; S.ActorGuid = Guid; S.ComponentName = Component;
                S.Id = S.ActorId + TEXT(".") + Component; S.Class = String(Target,Component.IsEmpty() ? TEXT("actor_class") : TEXT("component_class"));
                S.bGeometry = true; S.Unsupported = TEXT("native_creation_not_yet_predictable");
                if(Component.IsEmpty() && (S.Class==TEXT("/Script/Engine.StaticMeshActor") || Placement.FindRef(TEXT("actor_class"))==TEXT("/Script/Engine.StaticMeshActor")))
                {
                    S.ComponentName=TEXT("StaticMeshComponent0"); S.Id=S.ActorId+TEXT(".")+S.ComponentName;
                    S.Class=TEXT("/Script/Engine.StaticMeshComponent");S.bRoot=true;S.bMainPassEligible=true;
                }
                S.Bounds = FBox(FVector::ZeroVector,FVector::ZeroVector); S.bChanged = true; ++R.Changed;
                Matches.Add(R.Shapes.Add(MoveTemp(S)));
            }
            for (int32 Index : Matches)
            {
                auto& S = R.Shapes[Index]; Change(R,S);
                if (Operation == TEXT("remove")) { S.bDeleted = true; continue; }
                if (Component.IsEmpty())
                {
                    AActor* Actor = S.Component.IsValid() ? S.Component->GetOwner() : nullptr;
                    FTransform Old = Actor ? Actor->GetActorTransform() : FTransform::Identity, New = Old;
                    if (!PatchTransform(Object(Extension,TEXT("transform")), UeAgentLevelAuthoring::ETransformFrame::ActorWorld, New, Error)) return false;
                    if(S.bRoot && Object(Extension,TEXT("transform"))) {S.ComponentWorld=New;WorldOverrides.Add(S.Id);}
                    if (const FJson Attachment=Object(Extension,TEXT("attachment")))
                    {
                        const FString ParentId=String(Attachment,TEXT("parent_managed_id")).TrimStartAndEnd();
                        const FString ParentGuid=String(Attachment,TEXT("parent_actor_guid"));
                        const FString Socket=String(Attachment,TEXT("socket_name")).TrimStartAndEnd();
                        const AActor* CurrentParent=Actor?Actor->GetAttachParentActor():nullptr;
                        const FString CurrentId=CurrentParent?UeAgentLevelAuthoring::GetManagedActorId(*CurrentParent):FString();
                        // Formal Apply detaches an empty parent with KeepWorldTransform.
                        // An unchanged exported attachment must not turn an ordinary
                        // actor transform into an unsupported construction prediction.
                        if(ParentId.IsEmpty() && ParentGuid.IsEmpty())
                        {
                            if(S.bRoot){S.Parent.Empty();S.ComponentWorld=New;WorldOverrides.Add(S.Id);}
                        }
                        else if(!Actor || (ParentGuid.IsEmpty() ? !CurrentId.Equals(ParentId,ESearchCase::IgnoreCase)
                            : !CurrentParent || !CurrentParent->GetActorGuid().ToString(EGuidFormats::DigitsWithHyphensLower).Equals(ParentGuid,ESearchCase::IgnoreCase))
                            || Actor->GetAttachParentSocketName()!=FName(*Socket))
                            S.Unsupported=TEXT("actor_attachment_preview_pending");
                    }
                    if (Object(Extension,TEXT("candidate")))
                    {
                        const FString Asset=Placement.FindRef(TEXT("asset_override"));
                        UStaticMesh* Mesh=LoadObject<UStaticMesh>(nullptr,*Asset);
                        if(Placement.FindRef(TEXT("actor_class"))==TEXT("/Script/Engine.StaticMeshActor") && Mesh)
                            ProjectStaticMesh(S,Mesh);
                        else S.Unsupported=TEXT("candidate_native_construction_unpredicted");
                    }
                    if (!String(Extension,TEXT("label")).IsEmpty()) S.Label = String(Extension,TEXT("label"));
                }
                else
                {
                    const FJson Attachment = Object(Extension,TEXT("attachment"));
                    if (Attachment)
                    {
                        if (!PatchTransform(Object(Attachment,TEXT("transform")), UeAgentLevelAuthoring::ETransformFrame::ComponentParentRelative, S.Relative, Error)) return false;
                        RelativeEdits.Add(S.Id);WorldOverrides.Remove(S.Id);
                        const FString ParentName = String(Attachment,TEXT("parent_component"));
                        const FShape* Parent = R.Shapes.FindByPredicate([&](const FShape& P) { return P.ActorId == S.ActorId && P.ComponentName == ParentName; });
                        if (!String(Attachment,TEXT("socket_name")).IsEmpty()) S.Unsupported = TEXT("socket_transform_preview_unavailable");
                        else if (Parent) S.Parent=Parent->Id;
                        else if (ParentName.IsEmpty()) S.Parent.Empty();
                        else S.Unsupported = TEXT("attachment_parent_unresolved");
                    }
                    const FString Asset = String(Extension,TEXT("asset_override"));
                    if (!Asset.IsEmpty())
                    {
                        UStaticMesh* Mesh = LoadObject<UStaticMesh>(nullptr,*Asset);
                        if (Mesh && S.Class.Contains(TEXT("StaticMeshComponent")))
                            ProjectStaticMesh(S,Mesh);
                        else S.Unsupported=TEXT("asset_brokerage_preview_unavailable");
                    }
                }
                for (const auto& Property : Array(Row,TEXT("properties")))
                {
                    const auto P = Property->AsObject(); const FString Name = String(P,TEXT("property_path"));
                    const FValue Value = P->TryGetField(TEXT("value"));
                    if (Name==TEXT("bVisible") && Value && Value->Type==EJson::Boolean)
                    {
                        auto* Primitive=Cast<UPrimitiveComponent>(S.Component.Get());
                        S.bVisible=Value->AsBool() && (!Primitive || !Primitive->GetOwner()->IsHiddenEd());
                        S.bMainPassEligible=Primitive?IsMainPassPrimitiveEligible(S,Primitive,false):S.bRoot && S.bVisible;
                    }
                    else if (Name==TEXT("bReverseCulling") && Value && Value->Type==EJson::Boolean && S.StaticMesh.IsValid())
                        S.bExplicitReverseCulling=Value->AsBool();
                    else if (Name==TEXT("StaticMesh") && Value)
                    {
                        const FString Asset=Value->Type==EJson::String?Value->AsString():Value->Type==EJson::Object?String(Value->AsObject(),TEXT("path")):FString();
                        UStaticMesh* Mesh=Asset.IsEmpty()?nullptr:LoadObject<UStaticMesh>(nullptr,*Asset);
                        if((Mesh || Value->Type==EJson::Null) && S.Class.Contains(TEXT("StaticMeshComponent")))
                            ProjectStaticMesh(S,Mesh);
                        else S.Unsupported=TEXT("reflected_mesh_reference_unresolved");
                    }
                    else if (Name.Contains(TEXT("Material"))) R.Limitations.AddUnique(TEXT("material_changes_not_final_render_geometry"));
                    else if (Name!=TEXT("bHiddenInGame") && Name!=TEXT("CastShadow") && !Name.Contains(TEXT("Collision"))) S.Unsupported=TEXT("native_property_effect_not_predictable");
                }
            }
        }
        // Use UE's SRT composition for SceneComponent attachment (instances retain
        // their native matrix composition). This also propagates across actor ownership.
        TMap<FString,int32> ComponentRows;
        for (int32 I=0;I<R.Shapes.Num();++I)
        {
            const auto& S=R.Shapes[I];
            const FString Id=S.Instance!=INDEX_NONE && S.Component.IsValid()?S.Component->GetPathName():S.Id;
            if (!ComponentRows.Contains(Id)) ComponentRows.Add(Id,I);
        }
        TArray<uint8> Visited;Visited.Init(0,R.Shapes.Num());
        TFunction<void(int32)> Resolve=[&](int32 Index)
        {
            if(Visited[Index]==2)return;
            auto& S=R.Shapes[Index];
            if(Visited[Index]==1){S.Unsupported=TEXT("attachment_cycle");return;}
            Visited[Index]=1;
            if(!WorldOverrides.Contains(S.Id))
            {
                if(const int32* Parent=S.Parent.IsEmpty()?nullptr:ComponentRows.Find(S.Parent))
                {
                    Resolve(*Parent);
                    const auto& P=R.Shapes[*Parent];
                    if(P.bDeleted){Change(R,S);S.Unsupported=TEXT("attachment_parent_deleted_native_result_unpredicted");}
                    else if(P.bChanged || RelativeEdits.Contains(S.Id))
                    {
                        Change(R,S);S.ComponentWorld=S.Relative*P.ComponentWorld;
                        if(S.bAbsoluteLocation)S.ComponentWorld.SetTranslation(S.Relative.GetTranslation());
                        if(S.bAbsoluteRotation)S.ComponentWorld.SetRotation(S.Relative.GetRotation());
                        if(S.bAbsoluteScale)S.ComponentWorld.SetScale3D(S.Relative.GetScale3D());
                    }
                }
                else if(RelativeEdits.Contains(S.Id))S.ComponentWorld=S.Relative;
            }
            if(S.bChanged && !S.bDeleted)
            {
                if(S.StaticMesh.IsValid())S.MeshVersion=Cache().Version(S.StaticMesh.Get());
                S.Matrix=S.InstanceMatrix*S.ComponentWorld.ToMatrixWithScale();
                if (S.bSplineMesh && S.StaticMesh.IsValid() && S.Component.IsValid())
                    S.Bounds=S.Component->CalcBounds(S.ComponentWorld).GetBox();
                else if(S.LocalBounds.IsValid)S.Bounds=S.LocalBounds.TransformBy(S.Matrix);
                R.Regions.Add(S.Bounds);
            }
            Visited[Index]=2;
        };
        for(int32 I=0;I<R.Shapes.Num();++I)Resolve(I);
        for(const auto& S:R.Shapes)if(S.bChanged &&
            (S.Unsupported.Contains(TEXT("construction")) || S.Unsupported.Contains(TEXT("creation")) || S.Unsupported==TEXT("native_property_effect_not_predictable")))
            R.bScopeUnknown=true;
        if(R.bScopeUnknown)R.Limitations.AddUnique(TEXT("affected_scope_not_fully_predicted"));
        return true;
    }

    bool InRegions(const FShape& S, const TArray<FBox>& Regions, double Margin)
    {
        for (const FBox& Region : Regions) if (Region.ExpandBy(Margin).Intersect(S.Bounds)) return true;
        return false;
    }
    bool ReadRegions(const FJson& Input, TArray<FBox>& Regions, Contract::FDiagnostic& Error)
    {
        for (const FValue& Value : Array(Input,TEXT("regions")))
        {
            const auto O=Value->AsObject(); const auto Min=Array(O,TEXT("min_cm")),Max=Array(O,TEXT("max_cm"));
            if (Min.Num()!=3 || Max.Num()!=3) return Fail(Error,TEXT("scene_region_invalid"),TEXT("Region requires min_cm/max_cm triples."));
            const FVector A(Min[0]->AsNumber(),Min[1]->AsNumber(),Min[2]->AsNumber()), B(Max[0]->AsNumber(),Max[1]->AsNumber(),Max[2]->AsNumber());
            if (A.ContainsNaN() || B.ContainsNaN() || A.X>B.X || A.Y>B.Y || A.Z>B.Z) return Fail(Error,TEXT("scene_region_invalid"),TEXT("Region endpoints must be finite and ordered."));
            Regions.Add(FBox(A,B));
        }
        return true;
    }

    void SelectDraftRegions(FRecord& R, const FCache::FWorldIndex& Live, const TArray<FBox>& Requested)
    {
        R.Regions.Reset();
        R.Changed=0;
        auto Add=[&](const FBox& Bounds)
        {
            if (!Bounds.IsValid || R.Regions.Contains(Bounds)) return;
            if (R.Regions.Num()<128) R.Regions.Add(Bounds);
            else
            {
                R.bScopeUnknown=true;
                R.Limitations.AddUnique(TEXT("draft_region_count_limited"));
            }
        };
        auto Include=[&](const FBox& Bounds)
        {
            if (!Bounds.IsValid) return;
            const FBox Neighborhood=Bounds.ExpandBy(R.Margin+FMath::Max(R.Near,1.e-7));
            if (!Requested.IsEmpty() && !Requested.ContainsByPredicate([&](const FBox& Box){return Box.Intersect(Neighborhood);})) return;
            if (!R.DraftPlacementBounds.Contains(Bounds))
            {
                if (R.DraftPlacementBounds.Num()<128) R.DraftPlacementBounds.Add(Bounds);
                else R.Limitations.AddUnique(TEXT("draft_placement_bounds_truncated"));
            }
            if (Requested.IsEmpty()) {Add(Neighborhood);return;}
            for (const FBox& Box:Requested) if (Box.Intersect(Neighborhood)) Add(Box.Overlap(Neighborhood));
        };
        for (auto& S:R.Shapes)
        {
            if (!S.bChanged) continue;
            const auto* Old=Live.Shapes.Find(S.Id);
            if (!S.bDeleted && S.Component.IsValid() && S.Component->GetOwner()->GetClass()->ClassGeneratedBy)
            {
                // An authored property or transform can rerun user construction.
                // Its extra placements and procedural changes are not projected.
                R.bScopeUnknown=true;
                S.Unsupported=TEXT("blueprint_construction_geometry_unpredicted");
                R.Limitations.AddUnique(S.Unsupported);
            }
            const bool Was=Old && IsRegionConsumer(*Old);
            const bool Will=!S.bDeleted && IsRegionConsumer(S);
            const bool Uncertain=!S.bDeleted && !S.Unsupported.IsEmpty() && (!Old || S.Unsupported!=Old->Unsupported);
            if (Uncertain)
            {
                R.bScopeUnknown=true;
                R.Limitations.AddUnique(S.Unsupported);
            }
            if ((!Was && !Will) || (Was && Will && !Uncertain && S.MeshPath==Old->MeshPath
                && S.Matrix.Equals(Old->Matrix,0.0) && S.Parent==Old->Parent && S.bVisible==Old->bVisible))
            {
                S.bChanged=false;
                continue;
            }
            ++R.Changed;
            if (Was) Include(Old->Bounds);
            if (Will) Include(S.Bounds);
        }
    }

    bool CaptureRegionSources(FRecord& R,const FCache::FWorldIndex& Index,bool bBindNative,Contract::FDiagnostic& Error,
        const FMeshDescription* Proposed=nullptr)
    {
        const bool Draft=!R.WorkspaceRoot.IsEmpty();
        if (!Draft && !R.bReplacement) R.Changed=0;
        // Bind the live neighborhood supplying the prediction. Its current placements
        // intentionally differ from the draft shapes passed to the worker.
        if (bBindNative)
            for (const auto& Entry:Index.Shapes)
                if (IsRegionConsumer(Entry.Value) && InRegions(Entry.Value,R.Regions,0))
                    R.Baseline.Add(Entry.Key,RegionBinding(Entry.Value));
        R.Shapes.RemoveAll([&](const FShape& S)
        {
            if (!R.bReplacement && !InRegions(S,R.Regions,0)) return true;
            if (IsRegionConsumer(S) || (Draft && S.bDeleted)) return false;
            if (S.Component.IsValid() && S.Component->IsA<UPrimitiveComponent>()) R.ScopedOutShapes.Add(S);
            return true;
        });
        if(R.Shapes.Num()>MaxSnapshotObjects)return Fail(Error,TEXT("scene_snapshot_budget_exceeded"),TEXT("Region inspection exceeds the snapshot memory budget."));
        for (auto& S:R.Shapes)
        {
            if (!Draft && !R.bReplacement) {S.bChanged=true;++R.Changed;}
            if (S.bTerrain) {
                if (S.Unsupported==TEXT("component_geometry_provider_unavailable")) S.Unsupported.Reset();
                S.Representation=TEXT("landscape_composed_height_mip0");
            }
            // Conventional ISM raster uses one component cull mode for its batch.
            // The triangle transform still includes each instance's exact matrix.
            S.bRegionReverseWinding=(S.ComponentWorld.GetDeterminant()<0) != S.bExplicitReverseCulling;
            if (const auto* Spline=Cast<USplineMeshComponent>(S.Component.Get()))
                S.bRegionReverseWinding ^= ReverseSplineFacing(*Spline);
            if (const UStaticMesh* Mesh=S.StaticMesh.Get()) {
                // MeshDescription is pre-build. The renderer bakes BuildScale
                // into positions without changing the component culling flag.
                if (!S.bSplineMesh) S.RegionBuildScale=MeshBuildScale(*Mesh);
                if (S.Instance!=INDEX_NONE && S.InstanceMatrix.Determinant()<0 && Mesh->HasValidNaniteData())
                    S.Unsupported=TEXT("mirrored_instance_nanite_raster_facing_unresolved");
            }
            if (FMath::Abs(S.RegionToWorld().Determinant())<UE_DOUBLE_SMALL_NUMBER) S.Unsupported=TEXT("singular_component_transform");
        }
        // Find at most one potential partner per source before touching its
        // vertices. The worker enumerates actual distinct placement pairs.
        TArray<int32> Order;
        TArray<double> PrefixMax;
        for (int32 I=0;I<R.Shapes.Num();++I) if (!R.Shapes[I].bDeleted) Order.Add(I);
        Order.Sort([&](int32 A,int32 B){return R.Shapes[A].Bounds.Min.X<R.Shapes[B].Bounds.Min.X;});
        const double Gap=FMath::Max(R.Near,1.e-7);
        for(int32 I=0;I<Order.Num();++I)
            PrefixMax.Add(FMath::Max(I?PrefixMax[I-1]:-TNumericLimits<double>::Max(),R.Shapes[Order[I]].Bounds.Max.X));
        TArray<int32> ReplacementOrder;
        TArray<double> ReplacementMax;
        if (R.bReplacement)
            for (const int32 I:Order) if (R.Shapes[I].ReplacementRegion!=INDEX_NONE)
            {
                ReplacementOrder.Add(I);
                ReplacementMax.Add(FMath::Max(ReplacementMax.IsEmpty()?-TNumericLimits<double>::Max():ReplacementMax.Last(),R.Shapes[I].Bounds.Max.X));
            }
        for(int32 I=0;I<Order.Num();++I)
        {
            auto& A=R.Shapes[Order[I]];
            if (A.bHasRegionPartner) continue;
            const FBox Expanded=A.Bounds.ExpandBy(Gap);
            if (R.bReplacement)
            {
                const bool IsAnchor=A.ReplacementRegion!=INDEX_NONE;
                const auto& Candidates=IsAnchor?Order:ReplacementOrder;
                const auto& MaxX=IsAnchor?PrefixMax:ReplacementMax;
                for (int32 J=Algo::LowerBound(MaxX,Expanded.Min.X); J<Candidates.Num(); ++J)
                {
                    auto& B=R.Shapes[Candidates[J]];
                    if (B.Bounds.Min.X>Expanded.Max.X) break;
                    if (&A!=&B && Expanded.Intersect(B.Bounds))
                    { A.bHasRegionPartner=B.bHasRegionPartner=true; break; }
                }
                continue;
            }
            auto Match=[&](int32 J){
                auto& B=R.Shapes[Order[J]];
                if (!Expanded.Intersect(B.Bounds)) return false;
                for (const auto& Box:R.Regions) if (Box.Intersect(A.Bounds) && Box.Intersect(B.Bounds))
                {A.bHasRegionPartner=B.bHasRegionPartner=true;return true;}
                return false;
            };
            for(int32 J=I-1;J>=0 && PrefixMax[J]>=Expanded.Min.X;--J) if(Match(J)) break;
            if (!A.bHasRegionPartner) for(int32 J=I+1;J<Order.Num() && R.Shapes[Order[J]].Bounds.Min.X<=Expanded.Max.X;++J) if(Match(J)) break;
        }
        int64 Vertices=0;
        const double Started=FPlatformTime::Seconds();
        // Reserve the proposed source once for all of its instances, before
        // neighbours compete for the snapshot. Keep unused replacements free.
        int64 ExpectedVertices=0,ExpectedBytes=0;
        if (Proposed)
        {
            const auto* Anchor=R.Shapes.FindByPredicate([](const FShape& S)
                {return S.ReplacementRegion!=INDEX_NONE && S.bHasRegionPartner;});
            if (Anchor)
            {
                ExpectedVertices=Proposed->Vertices().Num();
                ExpectedBytes=ExpectedVertices*32+int64(Proposed->Triangles().Num())*192;
                if (!ReserveGeometryMemory(Anchor->Geometry,ExpectedBytes))
                    return Fail(Error,TEXT("candidate_geometry_memory_budget"),TEXT("Unable to reserve the incoming LOD0 snapshot."));
            }
        }
        // Do not multiply the cost of shared instances. Only switch to
        // placement-local capture if the requested whole meshes cannot fit.
        TMap<UStaticMesh*,int32> Uses;
        for (const auto& S:R.Shapes)
            if (S.bHasRegionPartner && !S.Geometry && S.Unsupported.IsEmpty() && !S.bSplineMesh && S.StaticMesh.IsValid())
                ++Uses.FindOrAdd(S.StaticMesh.Get());
        for (const auto& Use:Uses)
        {
            if (const auto* D=Use.Key->GetMeshDescription(0))
            {
                ExpectedVertices+=D->Vertices().Num();
                ExpectedBytes+=int64(D->Vertices().Num())*32+int64(D->Triangles().Num())*192;
            }
        }
        const bool Narrow=ExpectedBytes>MaxGeometryBytes || ExpectedVertices>MaxCapturedVertices;
        for (auto& S:R.Shapes)
        {
            if (!S.bHasRegionPartner || S.Geometry) continue;
            FBox Domain(ForceInit);
            if (Narrow && !S.bSplineMesh && S.StaticMesh.IsValid() && Uses.FindRef(S.StaticMesh.Get())==1)
                for (const auto& Box:R.Regions)
                    if (Box.Intersect(S.Bounds)) Domain+=Box.ExpandBy(Gap);
            S.Geometry=CaptureMesh(S,Vertices,&R.Regions,false,Domain.IsValid ? &Domain : nullptr);
            if (bBindNative && S.Geometry && !S.ContentFingerprint.IsEmpty()) R.RegionMutableGeometry.Add(S.Id,S.ContentFingerprint);
        }
        R.RegionCaptureMs=(FPlatformTime::Seconds()-Started)*1000;
        return true;
    }

    bool IsVolumeMeshRow(const FShape& S)
    {
        return !S.bTerrainProxy && (S.bTerrain || HasSourceGeometryProvider(S) ||
            (S.Component.IsValid() && S.Component->IsA<UMeshComponent>()));
    }

    bool MatchesVolumeSource(const FShape& S, const FString& Ref)
    {
        return S.Id == Ref || S.ActorId == Ref ||
            (S.Instance != INDEX_NONE && S.Component.IsValid() && S.Component->GetPathName() == Ref);
    }

    FString VolumeBinding(const FShape& S)
    {
        return RegionBinding(S) + TEXT("|") + S.Label + TEXT("|") + S.Folder;
    }

    // Helpers on mesh actors have no independent spatial representation. Other actors
    // have one placement witness, even when an editor icon or a light has large bounds.
    void SelectVolumeRows(TArray<FShape>& Rows, const FRecord& R)
    {
        TSet<FString> MeshActors;
        for (const FShape& S : Rows) if (IsVolumeMeshRow(S)) MeshActors.Add(S.ActorId);
        const FBox& Bounds = R.Regions[0];
        Rows.RemoveAll([&](const FShape& S)
        {
            if (S.Id == R.VolumeSourceId) return false;
            if (MeshActors.Contains(S.ActorId)) return !IsVolumeMeshRow(S) || !S.Bounds.Intersect(Bounds);
            return !S.bRoot || !Bounds.IsInsideOrOn(S.ComponentWorld.GetLocation());
        });
    }

    void CaptureVolumeMesh(FShape& S, const TArray<FBox>& Regions, int64& Vertices)
    {
        if (S.bTerrain)
        {
            S.Unsupported.Reset();
            S.Representation = TEXT("landscape_composed_height_mip0");
        }
        if (const UStaticMesh* Mesh = S.StaticMesh.Get())
            if (!S.bSplineMesh) S.RegionBuildScale = MeshBuildScale(*Mesh);
        if (FMath::Abs(S.RegionToWorld().Determinant()) < UE_DOUBLE_SMALL_NUMBER)
            S.Unsupported = TEXT("singular_component_transform");
        S.Geometry = CaptureMesh(S,Vertices,&Regions,true);
        if (!S.Geometry && S.Unsupported.IsEmpty()) S.Unsupported = TEXT("source_geometry_unavailable");
    }

    bool PrepareVolume(FRecord& R, Contract::FDiagnostic& Error)
    {
        FShape* Source = nullptr;
        for (FShape& S : R.Shapes)
        {
            if (!MatchesVolumeSource(S,R.VolumeRef)) continue;
            if (!IsVolumeMeshRow(S)) continue;
            if (Source) return Fail(Error,TEXT("scene_volume_source_ambiguous"),TEXT("Select one component or one #instance:N object_ref."));
            Source = &S;
        }
        if (!Source || !HasSourceGeometryProvider(*Source) || Source->bTerrain)
            return Fail(Error,TEXT("scene_volume_source_unavailable"),TEXT("Select a loaded StaticMesh or DynamicMesh object with a closed final mesh."));
        R.VolumeSourceId = Source->Id;
        int64 Vertices = 0;
        CaptureVolumeMesh(*Source,R.Regions,Vertices);
        if (!Source->Geometry || !Source->Geometry->CapturedLocalBounds.IsValid)
            return Fail(Error,TEXT("scene_volume_source_unavailable"),Source->Unsupported);
        R.Regions.Add(Source->Geometry->CapturedLocalBounds.TransformBy(Source->RegionToWorld()));
        SelectVolumeRows(R.Shapes,R);
        if (R.Shapes.Num()>MaxSnapshotObjects)
            return Fail(Error,TEXT("scene_snapshot_budget_exceeded"),TEXT("Modeled volume exceeds the local component snapshot budget."));
        for (FShape& S : R.Shapes)
        {
            // Version the live placement before adding report-only representation/errors.
            FShape Live = S;
            Live.ContentFingerprint.Reset();
            R.Baseline.Add(S.Id,VolumeBinding(Live));
            if (S.Id != R.VolumeSourceId)
            {
                if (IsVolumeMeshRow(S)) CaptureVolumeMesh(S,R.Regions,Vertices);
                else { S.Unsupported.Reset(); S.Representation = TEXT("actor_location"); }
            }
            if (!S.ContentFingerprint.IsEmpty()) R.RegionMutableGeometry.Add(S.Id,S.ContentFingerprint);
        }
        R.Limitations.AddUnique(TEXT("loaded_editor_placements_source_meshes_and_nonmesh_actor_locations"));
        R.Limitations.AddUnique(TEXT("source_geometry_excludes_render_lod_nanite_and_material_deformation"));
        R.bPending = true;
        return true;
    }

    bool Prepare(UWorld& World, const FString& RequestId, const FJson& Input, bool Geometry,
        TSharedPtr<FRecord,ESPMode::ThreadSafe>& Out, Contract::FDiagnostic& Error)
    {
        const double Started=FPlatformTime::Seconds();
        HjsonWorkspace::FSemanticWorkspaceReadScope SourceReadScope;
        auto R=MakeShared<FRecord,ESPMode::ThreadSafe>(); R->World=&World; R->WorldPath=World.GetPathName();
        R->Limitations.Add(TEXT("editor_debug_draw_and_visualization_components_excluded"));
        if(World.IsPartitionedWorld())R->Limitations.Add(TEXT("loaded_world_partition_cells_only"));
        R->Ref=FGuid::NewGuid().ToString(EGuidFormats::Digits); R->RequestId=RequestId; R->bGeometryRequested=Geometry;
        R->WorkspaceRoot=String(Input,TEXT("workspace_root"));
        if (Input->HasField(TEXT("volume_ref")))
        {
            R->VolumeRef = String(Input,TEXT("volume_ref"));
            if (R->VolumeRef.IsEmpty() || Geometry)
                return Fail(Error,TEXT("scene_volume_ref_invalid"),TEXT("volume_ref requires a current modeled scene object in world.scene_context."));
            for (const TCHAR* Field : {TEXT("workspace_root"),TEXT("targets"),TEXT("regions"),TEXT("margin_cm"),TEXT("near_distance_cm"),TEXT("surface_overlap"),TEXT("include_contours"),TEXT("highlight_seconds")})
                if (Input->HasField(Field)) return Fail(Error,TEXT("scene_volume_scope_conflict"),FString(TEXT("volume_ref cannot be combined with "))+Field);
        }
        R->RegionMode=String(Input,TEXT("region_mode"));
        const FString SurfaceMode=String(Input,TEXT("surface_overlap"));
        if (!SurfaceMode.IsEmpty() && (Geometry || R->WorkspaceRoot.IsEmpty() || !R->RegionMode.IsEmpty()))
            return Fail(Error,TEXT("scene_surface_overlap_context_required"),TEXT("surface_overlap belongs to a proposed Level scene context."));
        const FString& Mode=SurfaceMode.IsEmpty()?R->RegionMode:SurfaceMode;
        if (!Mode.IsEmpty())
        {
            if ((!Geometry && SurfaceMode.IsEmpty()) || Input->HasField(TEXT("targets")) || (R->WorkspaceRoot.IsEmpty() && Array(Input,TEXT("regions")).IsEmpty())
                || (Mode!=TEXT("exists") && Mode!=TEXT("fragments")))
                return Fail(Error,TEXT("scene_region_mode_invalid"),TEXT("Use exists or fragments with workspace_root or explicit world regions."));
            Input->TryGetBoolField(TEXT("include_contours"),R->bContours);
            if (Input->HasField(TEXT("highlight_seconds")) &&
                (!Input->TryGetNumberField(TEXT("highlight_seconds"),R->HighlightSeconds) || R->HighlightSeconds<0 || R->HighlightSeconds>10))
                return Fail(Error,TEXT("scene_highlight_duration_invalid"),TEXT("highlight_seconds must be in [0,10]."));
            if (Input->HasField(TEXT("triangle_budget"))) {
                int32 Budget=0;
                if (!Input->TryGetNumberField(TEXT("triangle_budget"),Budget) || Budget<1)
                    return Fail(Error,TEXT("scene_triangle_budget_invalid"),TEXT("triangle_budget must be a positive integer."));
                R->TriangleBudget=Budget;
            }
        }
        else if (!R->VolumeRef.IsEmpty() && Input->HasField(TEXT("triangle_budget")))
        {
            int32 Budget=0;
            if (!Input->TryGetNumberField(TEXT("triangle_budget"),Budget) || Budget<1)
                return Fail(Error,TEXT("scene_triangle_budget_invalid"),TEXT("triangle_budget must be a positive integer."));
            R->TriangleBudget=Budget;
        }
        else if (Input->HasField(TEXT("include_contours")) || Input->HasField(TEXT("triangle_budget")) || Input->HasField(TEXT("highlight_seconds")))
            return Fail(Error,TEXT("scene_region_mode_required"),TEXT("These options apply to a strict region inspection."));
        if(!R->WorkspaceRoot.IsEmpty())R->WorkspaceRoot=UeAgentAuthoringWorkspacePaths::NormalizeAbsolutePath(R->WorkspaceRoot);
        const FString GeometryScope=String(Input,TEXT("geometry_scope"));
        if (!R->RegionMode.IsEmpty() && GeometryScope==TEXT("all"))
            return Fail(Error,TEXT("scene_region_scope_invalid"),TEXT("Region inspection covers eligible loaded main-pass components."));
        if(Input->HasField(TEXT("geometry_scope")) && GeometryScope!=TEXT("all") && GeometryScope!=TEXT("main_pass_eligible"))
            return Fail(Error,TEXT("scene_geometry_scope_invalid"),TEXT("geometry_scope must be all or main_pass_eligible."));
        R->bMainPassGeometryOnly=GeometryScope==TEXT("main_pass_eligible");
        if(R->bMainPassGeometryOnly && (!Geometry || !R->WorkspaceRoot.IsEmpty()))
            return Fail(Error,TEXT("scene_geometry_scope_current_world_only"),TEXT("main_pass_eligible describes current-world geometry only; proposed/context preparation keeps its complete binding contract."));
        Input->TryGetNumberField(TEXT("margin_cm"),R->Margin);
        Input->TryGetNumberField(TEXT("near_distance_cm"),R->Near);
        TFunction<void(UWorld*, TArray<UPackage*>*)> PartitionReadScope;
        ON_SCOPE_EXIT { if (PartitionReadScope) PartitionReadScope(nullptr, nullptr); };
        auto Bundle=MakeShared<FJsonObject>();
        Composition::HjsonImport::FPreparedAuthoringImportPtr Prepared;
        if (!R->WorkspaceRoot.IsEmpty())
        {
            HjsonWorkspace::FWorkspaceError E;
            if (AssetEdit::IsAssetDraftDirectory(R->WorkspaceRoot))
            {
                TSharedPtr<FJsonObject> Proposal;
                if (!DomainAdapters::WorldSpatial::InspectLevelDraft(World,R->WorkspaceRoot,Proposal,Error)) return false;
                Bundle=Proposal.ToSharedRef();
            }
            else
            {
                if (!DomainAdapters::WorldSpatial::TryPrepareLevelWorkspace(World,R->WorkspaceRoot,TEXT("scene_editing"),Prepared,Bundle,E,nullptr,nullptr,&PartitionReadScope)) { Error=E.GetDiagnostic(); return false; }
                R->WorkspaceFingerprint=Prepared->GetWorkspace()->GetWorkspaceFingerprint();
            }
            FString CanonicalBundle;
            if(!Contract::Json::TryCanonicalize(Bundle,CanonicalBundle,Error))return false;
            R->PreparedBundleFingerprint=Hash(CanonicalBundle);
        }
        // Preparation may load the selected Partition targets/references. The
        // geometry index consumes that same actual scope, once, before its
        // native references are released at the end of this read-only request.
        auto* Index=RefreshIndex(World,R->Shapes);
        if(!Index)return Fail(Error,TEXT("scene_inventory_budget_exceeded"),TEXT("Component/instance inventory exceeded the bounded snapshot budget; no complete context or geometry result was produced."));
        if (!R->VolumeRef.IsEmpty())
        {
            if (!PrepareVolume(*R,Error)) return false;
            R->CaptureMs = (FPlatformTime::Seconds()-Started)*1000;
            Out = R;
            return true;
        }
        TMap<FString,FShape> OriginalMutable;
        if (R->RegionMode.IsEmpty()) for (const auto& S:R->Shapes)
        {
            if (S.Representation==TEXT("dynamic_mesh_snapshot")) OriginalMutable.Add(S.Id,S);
            if (!R->bMainPassGeometryOnly || IsMainPassGeometryConsumer(S)) R->Baseline.Add(S.Id,BindingSignature(S));
        }
        if (!R->WorkspaceRoot.IsEmpty())
        {
            if (!ProjectBundle(World,Bundle,*R,Error)) return false;
        }
        R->WorldVersion=Cache().Version(&World);R->WorldSettingsVersion=Cache().Version(World.GetWorldSettings());
        if (!SurfaceMode.IsEmpty())
        {
            // Use the very same projected rows as context, before narrowing either
            // projection. Only changed rows and actual nearby providers are copied.
            auto Report=MakeShared<FRecord,ESPMode::ThreadSafe>();
            Report->Ref=R->Ref; Report->WorldPath=R->WorldPath; Report->WorkspaceRoot=R->WorkspaceRoot;
            Report->RegionMode=SurfaceMode; Report->bContours=R->bContours; Report->TriangleBudget=R->TriangleBudget;
            Report->HighlightSeconds=R->HighlightSeconds;Report->Near=R->Near;Report->Margin=R->Margin;
            Report->bScopeUnknown=R->bScopeUnknown;Report->Limitations=R->Limitations;
            for (const auto& S:R->Shapes) if (S.bChanged) Report->Shapes.Add(S);
            TArray<FBox> Requested;
            if (!ReadRegions(Input,Requested,Error)) return false;
            SelectDraftRegions(*Report,*Index,Requested);
            for (const auto& S:R->Shapes)
                if (!S.bChanged && S.Component.IsValid() && S.Component->IsA<UPrimitiveComponent>() && InRegions(S,Report->Regions,0)) Report->Shapes.Add(S);
            Contract::FDiagnostic AuxiliaryError;
            Report->bPending=CaptureRegionSources(*Report,*Index,false,AuxiliaryError);
            if (!Report->bPending)
            {
                Report->Failure=AuxiliaryError.Code;
                Report->bRegionCoverageComplete=false;
            }
            Report->CaptureMs=(FPlatformTime::Seconds()-Started)*1000;
            R->SurfaceOverlap=MoveTemp(Report);
        }
        if (!R->WorkspaceRoot.IsEmpty() && !R->RegionMode.IsEmpty())
        {
            TArray<FBox> Requested;
            if (!ReadRegions(Input,Requested,Error)) return false;
            SelectDraftRegions(*R,*Index,Requested);
        }
        else if (!ReadRegions(Input,R->Regions,Error)) return false;
        const auto Targets=Array(Input,TEXT("targets"));
        for (const auto& Target:Targets)
        {
            bool Found=false;
            for (auto& S:R->Shapes) if (S.Id==Target->AsString() || S.ActorId==Target->AsString()) { Found=true; Change(*R,S); }
            if (!Found) return Fail(Error,TEXT("scene_target_not_found"),Target->AsString());
        }
        if (R->WorkspaceRoot.IsEmpty() && Targets.IsEmpty() && R->Regions.IsEmpty())
            return Fail(Error,TEXT("scene_scope_required"),TEXT("Supply workspace_root, exact targets, regions, or an existing analysis_ref."));
        if (R->WorkspaceRoot.IsEmpty() && Targets.IsEmpty()) for (auto& S:R->Shapes) if (InRegions(S,R->Regions,0)) { S.bChanged=true; ++R->Changed; }
        const auto Nearby=Neighbors(*Index,R->Regions,R->Margin+R->Near);
        R->Shapes.RemoveAll([&](const FShape& S){return !S.bChanged && !Nearby.Contains(S.Id);});
        if(R->RegionMode.IsEmpty() && R->Shapes.Num()>MaxSnapshotObjects)return Fail(Error,TEXT("scene_snapshot_budget_exceeded"),TEXT("Affected neighborhood exceeds the snapshot memory budget; split the edit or narrow the requested region."));
        if (!R->RegionMode.IsEmpty())
        {
            if (!CaptureRegionSources(*R,*Index,true,Error)) return false;
        }
        else if(R->bMainPassGeometryOnly)
        {
            TArray<FShape> Consumers;
            R->Changed=0;
            for(auto& Shape:R->Shapes)
            {
                if(IsMainPassGeometryConsumer(Shape))
                {if(Shape.bChanged)++R->Changed;Consumers.Add(MoveTemp(Shape));}
                else R->ScopedOutShapes.Add(MoveTemp(Shape));
            }
            R->Shapes=MoveTemp(Consumers);
        }
        if (R->RegionMode.IsEmpty()) for(auto& S:R->Shapes)
        {
            CaptureMutableFingerprint(S);
            if(!S.ContentFingerprint.IsEmpty())
            {
                // Bind the old live geometry, even when its proposed transform differs.
                if(FShape* Live=OriginalMutable.Find(S.Id))
                {Live->ContentFingerprint=S.ContentFingerprint;R->Baseline.Add(S.Id,BindingSignature(*Live));}
            }
        }
        // An unpredictable property can make the version dependency wider
        // than the requested geometry. Bind the remaining mutable sources
        // to the same live state that CheckCurrent compares. Do not add
        // them to the reported region, mesh snapshots or pair traversal.
        if (R->bScopeUnknown && R->RegionMode.IsEmpty())
        {
            for (auto& Entry : OriginalMutable)
            {
                FShape& Live=Entry.Value;
                if (!Live.ContentFingerprint.IsEmpty()) continue;
                if (!CaptureMutableFingerprint(Live) || Live.ContentFingerprint.IsEmpty())
                    return Fail(Error,TEXT("scene_analysis_version_unverifiable"),TEXT("Cannot certify mutable geometry: ")+Entry.Key);
                R->Baseline.Add(Entry.Key,BindingSignature(Live));
            }
        }
        int64 Vertices=0;
        if (Geometry && R->RegionMode.IsEmpty()) for (auto& S:R->Shapes) if (!S.bDeleted) S.Geometry=CaptureMesh(S,Vertices);
        R->bPending=Geometry || (R->SurfaceOverlap && R->SurfaceOverlap->bPending);
        R->bComplete=!R->bPending; R->CaptureMs=(FPlatformTime::Seconds()-Started)*1000;
        Out=R; return true;
    }

    bool CheckCurrent(FRecord& R, UWorld& CurrentWorld, Contract::FDiagnostic& Error)
    {
        UWorld* World=&CurrentWorld;
        if(World->GetPathName()!=R.WorldPath)return Fail(Error,TEXT("scene_analysis_stale"),TEXT("The current World identity differs from the analyzed World."));
        if(R.bScopeUnknown && (Cache().Version(World)!=R.WorldVersion || Cache().Version(World->GetWorldSettings())!=R.WorldSettingsVersion))
            return Fail(Error,TEXT("scene_analysis_stale"),TEXT("World state changed while the proposed effect has no predictable local scope."));
        TArray<FShape> Current;auto* Index=RefreshIndex(*World,Current);
        if(!Index)return Fail(Error,TEXT("scene_analysis_version_unverifiable"),TEXT("Live component/instance inventory exceeded the bounded snapshot budget."));
        if (!R.VolumeRef.IsEmpty() || !R.RegionMode.IsEmpty())
        {
            const bool bVolume = !R.VolumeRef.IsEmpty();
            if (bVolume)
            {
                for (const FShape& S : Current)
                    if (MatchesVolumeSource(S,R.VolumeRef) && S.Id != R.VolumeSourceId && IsVolumeMeshRow(S))
                        return Fail(Error,TEXT("scene_analysis_stale"),TEXT("The selected actor now has a different set of source meshes."));
                SelectVolumeRows(Current,R);
            }
            int32 Observed=0;
            for (const auto& S:Current)
            {
                if (!bVolume && (!IsRegionConsumer(S) || !InRegions(S,R.Regions,0))) continue;
                const FString* Prior=R.Baseline.Find(S.Id);
                if (!Prior || *Prior!=(bVolume ? VolumeBinding(S) : RegionBinding(S)))
                    return Fail(Error,TEXT("scene_analysis_stale"),TEXT("A regional component, instance or terrain source changed: ")+S.Id);
                ++Observed;
            }
            if (Observed!=R.Baseline.Num())return Fail(Error,TEXT("scene_analysis_stale"),TEXT("Regional scene membership changed."));
            for (const auto& Pair:R.RegionMutableGeometry)
            {
                const FShape* Original=Index->Shapes.Find(Pair.Key);
                if (!Original) return Fail(Error,TEXT("scene_analysis_stale"),TEXT("A captured dynamic component disappeared: ")+Pair.Key);
                FShape Live=*Original;
                if (!CaptureMutableFingerprint(Live)) return Fail(Error,TEXT("scene_analysis_version_unverifiable"),TEXT("Cannot certify mutable geometry: ")+Pair.Key);
                if (Live.ContentFingerprint!=Pair.Value) return Fail(Error,TEXT("scene_analysis_stale"),TEXT("Dynamic source triangles changed: ")+Pair.Key);
            }
            if (!R.WorkspaceRoot.IsEmpty())
                for (const auto& S:R.Shapes)
                    if (S.bChanged && !S.bDeleted && !S.MeshPath.IsEmpty()
                        && (!S.StaticMesh.IsValid() || Cache().Version(S.StaticMesh.Get())!=S.MeshVersion))
                        return Fail(Error,TEXT("scene_analysis_stale"),TEXT("A proposed source mesh changed after the draft was inspected: ")+S.MeshPath);
            return true;
        }
        const auto Nearby=Neighbors(*Index,R.Regions,R.Margin+R.Near);
        TSet<FString> Seen;
        for (const auto& S:Current)
        {
            if(R.bMainPassGeometryOnly && !IsMainPassGeometryConsumer(S))continue;
            const FShape* CapturedShape=R.Shapes.FindByPredicate([&](const FShape& P){return P.Id==S.Id;});
            const bool Captured=CapturedShape!=nullptr;
            const bool Relevant=R.bScopeUnknown || Nearby.Contains(S.Id) || Captured;
            if (!Relevant) continue;
            // An uncovered candidate contributed no triangles or full metadata
            // promise. Its coverage stays unknown at capture; qualification loss
            // still fails the missing-member check, and new qualified members
            // still fail the original baseline membership check below.
            if(R.bMainPassGeometryOnly && CapturedShape && !HasGeometrySnapshot(*CapturedShape))
            {Seen.Add(S.Id);continue;}
            FShape Live=S;
            if(!CaptureMutableFingerprint(Live))return Fail(Error,TEXT("scene_analysis_version_unverifiable"),TEXT("Cannot certify mutable geometry: ")+S.Id);
            Seen.Add(S.Id); const FString* Expected=R.Baseline.Find(S.Id);
            if (!Expected || *Expected!=BindingSignature(Live)) return Fail(Error,TEXT("scene_analysis_stale"),TEXT("Related live object or neighborhood membership changed: ")+S.Id);
            // Preserve proposed state while rebinding only its native providers.
            for(auto& Proposed:R.Shapes)if(Proposed.Id==S.Id)
            {Proposed.Component=Live.Component;Proposed.StaticMesh=Live.StaticMesh;}
        }
        for (const auto& S:R.Shapes) if (R.Baseline.Contains(S.Id) && !Seen.Contains(S.Id)) return Fail(Error,TEXT("scene_analysis_stale"),TEXT("Related live object disappeared: ")+S.Id);
        if(R.bScopeUnknown)for(const auto& Entry:R.Baseline)if(!Seen.Contains(Entry.Key))
            return Fail(Error,TEXT("scene_analysis_stale"),TEXT("World membership changed while the proposed effect has no predictable local scope."));
        R.World=World;
        return true;
    }
    FJson ShapeJson(const FShape& S)
    {
        auto O=MakeShared<FJsonObject>(); O->SetStringField(TEXT("object_ref"),S.Id); O->SetStringField(TEXT("actor_ref"),S.ActorId);
        O->SetStringField(TEXT("label"),S.Label); O->SetStringField(TEXT("folder"),S.Folder); O->SetStringField(TEXT("class"),S.Class);
        O->SetStringField(TEXT("mesh"),S.MeshPath); O->SetStringField(TEXT("parent_ref"),S.Parent); O->SetBoolField(TEXT("visible"),S.bVisible);
        O->SetStringField(TEXT("change"),S.bDeleted?TEXT("removed"):S.bChanged?TEXT("changed"):TEXT("neighbor"));
        O->SetObjectField(TEXT("bounds_cm"),Box(S.Bounds));
        TArray<FValue> Matrix; for(int32 I=0;I<4;++I) for(int32 J=0;J<4;++J) Matrix.Add(MakeShared<FJsonValueNumber>(S.Matrix.M[I][J]));
        O->SetArrayField(TEXT("world_matrix_row_major"),Matrix);
        O->SetStringField(TEXT("representation"),S.Representation); O->SetStringField(TEXT("unsupported"),S.Unsupported);
        if(S.Instance!=INDEX_NONE) O->SetNumberField(TEXT("instance_index"),S.Instance);
        return O;
    }
    FJson Project(const FRecord& R,const FJson& Input,bool Geometry)
    {
        int32 ScopedUnknown=0,GeometrySnapshots=0;
        for(const auto& Shape:R.ScopedOutShapes)
            if(Shape.bMainPassEligible && Shape.bGeometry && !HasSourceGeometryProvider(Shape))++ScopedUnknown;
        for(const auto& Shape:R.Shapes)if(HasGeometrySnapshot(Shape))++GeometrySnapshots;
        auto O=MakeShared<FJsonObject>(); O->SetStringField(TEXT("analysis_ref"),R.Ref);
        O->SetStringField(TEXT("status"),R.bCancelled?TEXT("cancelled"):!R.Failure.IsEmpty()?TEXT("failed"):R.bPending?TEXT("pending"):TEXT("complete"));
        O->SetStringField(TEXT("world"),R.WorldPath); O->SetStringField(TEXT("state"),R.WorkspaceRoot.IsEmpty()?TEXT("current"):TEXT("proposed"));
        O->SetStringField(TEXT("interpretation"),TEXT("geometry_facts_not_design_validity_or_rendered_z_fighting"));
        O->SetBoolField(TEXT("affected_scope_unknown"),R.bScopeUnknown);
        O->SetNumberField(TEXT("changed_count"),R.Changed); O->SetNumberField(TEXT("object_count"),R.bMainPassGeometryOnly?GeometrySnapshots:R.Shapes.Num());
        if(R.bMainPassGeometryOnly)
        {
            O->SetStringField(TEXT("geometry_scope"),TEXT("main_pass_eligible"));
            O->SetNumberField(TEXT("geometry_candidate_count"),R.Shapes.Num());
            O->SetNumberField(TEXT("scope_filtered_count"),R.ScopedOutShapes.Num());
            O->SetNumberField(TEXT("scope_uncovered_count"),ScopedUnknown+R.Shapes.Num()-GeometrySnapshots);
            O->SetBoolField(TEXT("coverage_omissions_at_capture"),true);
        }
        O->SetNumberField(TEXT("candidate_pairs"),R.CandidatePairs); O->SetNumberField(TEXT("analyzed_pairs"),R.AnalyzedPairs);
        O->SetNumberField(TEXT("capture_ms"),R.CaptureMs); O->SetNumberField(TEXT("compute_ms"),R.ComputeMs);
        TArray<FValue> Limitations; for(const FString& L:R.Limitations) Limitations.Add(MakeShared<FJsonValueString>(L));
        O->SetArrayField(TEXT("limitations"),Limitations); if(!R.Failure.IsEmpty()) O->SetStringField(TEXT("failure"),R.Failure);
        if (!R.RegionMode.IsEmpty())
        {
            O->SetStringField(TEXT("region_mode"),R.RegionMode);
            O->SetStringField(TEXT("representation_scope"),TEXT("loaded_registered_editor_visible_main_pass_static_dynamic_mesh_and_landscape_sources"));
            O->SetNumberField(TEXT("region_source_count"),R.Shapes.Num());
            O->SetNumberField(TEXT("region_geometry_snapshot_count"),GeometrySnapshots);
            O->SetNumberField(TEXT("region_excluded_component_count"),R.ScopedOutShapes.Num());
            O->SetStringField(TEXT("region_source_status"),R.Shapes.IsEmpty()?TEXT("no_eligible_placements"):
                R.bPending?TEXT("pending"):GeometrySnapshots?TEXT("source_geometry_examined"):TEXT("no_source_triangles_examined"));
            const bool OnlyExcluded=R.Shapes.IsEmpty() && !R.ScopedOutShapes.IsEmpty();
            const bool Complete=R.bComplete && R.bRegionScanComplete && R.bRegionCoverageComplete && !R.bScopeUnknown && !OnlyExcluded;
            if (!R.WorkspaceRoot.IsEmpty())
            {
                O->SetStringField(TEXT("region_source"),TEXT("live_and_proposed_changed_placement_bounds"));
                TArray<FValue> Bounds;
                for (const auto& B:R.DraftPlacementBounds) Bounds.Add(MakeShared<FJsonValueObject>(Box(B)));
                O->SetArrayField(TEXT("affected_placement_bounds_cm"),MoveTemp(Bounds));
            }
            O->SetBoolField(TEXT("region_scan_complete"),R.bComplete && R.bRegionScanComplete);
            O->SetBoolField(TEXT("region_coverage_complete"),Complete);
            O->SetStringField(TEXT("presence"),R.ConfirmedFragments?TEXT("present"):R.bPending?TEXT("pending"):
                !Complete?TEXT("undetermined"):R.NearFragments?TEXT("near_candidates_only"):TEXT("absent_in_examined_source"));
            O->SetNumberField(TEXT("candidate_triangles"),R.CandidateTriangles);
            O->SetNumberField(TEXT("visited_triangles_a"),R.VisitedTriangles);
            O->SetNumberField(TEXT("precise_pairs"),R.ClipPairs);
            O->SetNumberField(TEXT("source_capture_ms"),R.RegionCaptureMs);
            O->SetNumberField(TEXT("index_build_ms"),R.RegionIndexMs);
            O->SetNumberField(TEXT("built_indices"),R.RegionBuiltIndices);
            O->SetNumberField(TEXT("unique_source_geometries"),R.RegionUniqueSources);
            O->SetNumberField(TEXT("unique_source_triangles"),R.RegionSourceTriangles);
            O->SetNumberField(TEXT("source_array_bytes"),R.RegionSourceArrayBytes);
            O->SetNumberField(TEXT("triangle_budget"),R.TriangleBudget);
            if (R.HighlightSeconds>0) O->SetNumberField(TEXT("highlighted_contours"),R.DrawnContours);
            const int32 BoxCount=R.bReplacement?FMath::Min(128,R.Regions.Num()):R.Regions.Num();
            TArray<FValue> Boxes;
            for (int32 I=0;I<BoxCount;++I) Boxes.Add(MakeShared<FJsonValueObject>(Box(R.Regions[I])));
            if (R.bReplacement)
            {
                O->SetNumberField(TEXT("region_count"),R.Regions.Num());
                O->SetBoolField(TEXT("regions_truncated"),BoxCount<R.Regions.Num());
            }
            O->SetArrayField(TEXT("examined_regions_cm"),Boxes);
        }
        int32 Offset=0,Limit=40; Input->TryGetNumberField(TEXT("offset"),Offset); Input->TryGetNumberField(TEXT("limit"),Limit);
        Offset=FMath::Max(0,Offset); Limit=FMath::Clamp(Limit,1,200);
        TArray<FValue> Rows;
        const FString Exact=String(Input,TEXT("object_ref"));
        if(R.AppliedSummary)
        {
            O->SetObjectField(TEXT("applied_verification"),R.AppliedSummary);
            TArray<FValue> All;for(const auto& Row:R.AppliedRecheck)
                if(Exact.IsEmpty() || String(Row->AsObject(),TEXT("object_ref"))==Exact)All.Add(Row);
            TArray<FValue> Recheck;for(int32 I=Offset;I<FMath::Min(Offset+Limit,All.Num());++I)Recheck.Add(All[I]);
            O->SetNumberField(TEXT("recheck_total"),All.Num());O->SetArrayField(TEXT("recheck_objects"),Recheck);
            O->SetBoolField(TEXT("recheck_has_more"),Offset+Recheck.Num()<All.Num());
            O->SetBoolField(TEXT("historical_analyzed_snapshot"),true);
        }
        if(Geometry) { for(const FValue& Fact:R.Facts) if(Exact.IsEmpty() || String(Fact->AsObject(),TEXT("a"))==Exact || String(Fact->AsObject(),TEXT("b"))==Exact) Rows.Add(Fact); }
        else if (!R.VolumeRef.IsEmpty())
        {
            auto Scope=MakeShared<FJsonObject>();
            Scope->SetStringField(TEXT("requested_ref"),R.VolumeRef);
            Scope->SetStringField(TEXT("object_ref"),R.VolumeSourceId);
            Scope->SetObjectField(TEXT("bounds_cm"),Box(R.Regions[0]));
            Scope->SetStringField(TEXT("boundary"),TEXT("inclusive"));
            int32 UnknownCount=0;
            TArray<FValue> UnknownPage;
            for (const FShape& S : R.Shapes)
            {
                if (S.Id == R.VolumeSourceId)
                {
                    Scope->SetStringField(TEXT("representation"),S.Representation);
                    Scope->SetStringField(TEXT("actor_ref"),S.ActorId);
                    continue;
                }
                if (!Exact.IsEmpty() && S.Id != Exact) continue;
                if (S.VolumeRelation == TEXT("unresolved"))
                {
                    if (UnknownCount >= Offset && UnknownPage.Num() < Limit)
                        UnknownPage.Add(MakeShared<FJsonValueObject>(ShapeJson(S)));
                    ++UnknownCount;
                    continue;
                }
                if (S.VolumeRelation.IsEmpty()) continue;
                auto Object=ShapeJson(S);
                Object->SetStringField(TEXT("volume_match"),S.VolumeRelation);
                Rows.Add(MakeShared<FJsonValueObject>(Object));
            }
            Scope->SetNumberField(TEXT("broad_candidate_count"),R.Shapes.Num()-1);
            Scope->SetNumberField(TEXT("comparison_tests"),R.VisitedTriangles);
            Scope->SetNumberField(TEXT("triangle_budget"),R.TriangleBudget);
            Scope->SetBoolField(TEXT("coverage_complete"),R.bComplete && R.bRegionCoverageComplete);
            Scope->SetNumberField(TEXT("unresolved_total"),UnknownCount);
            Scope->SetArrayField(TEXT("unresolved_objects"),MoveTemp(UnknownPage));
            O->SetObjectField(TEXT("volume"),Scope);
            O->SetNumberField(TEXT("object_count"),R.VolumeMatches);
            O->SetStringField(TEXT("interpretation"),TEXT("intersection_with_closed_source_volume"));
        }
        else for(const FShape& S:R.Shapes) if((!R.bMainPassGeometryOnly || HasGeometrySnapshot(S)) && (Exact.IsEmpty() || S.Id==Exact)) Rows.Add(MakeShared<FJsonValueObject>(ShapeJson(S)));
        TArray<FValue> Page; for(int32 I=Offset;I<FMath::Min(Offset+Limit,Rows.Num());++I) Page.Add(Rows[I]);
        O->SetNumberField(TEXT("total"),Rows.Num()); O->SetNumberField(TEXT("offset"),Offset); O->SetNumberField(TEXT("returned"),Page.Num());
        O->SetBoolField(TEXT("has_more"),Offset+Page.Num()<Rows.Num()); O->SetArrayField(Geometry?TEXT("facts"):TEXT("objects"),Page);
        if(Geometry)
        {
            TArray<FValue> Totals;for(const auto& Total:R.SurfaceTotals)
                if(Exact.IsEmpty() || String(Total->AsObject(),TEXT("object_ref"))==Exact) Totals.Add(Total);
            TArray<FValue> TotalPage;for(int32 I=Offset;I<FMath::Min(Offset+Limit,Totals.Num());++I)TotalPage.Add(Totals[I]);
            O->SetNumberField(TEXT("surface_total_count"),Totals.Num());O->SetArrayField(TEXT("surface_totals"),TotalPage);
            O->SetBoolField(TEXT("surface_totals_has_more"),Offset+TotalPage.Num()<Totals.Num());
            TArray<FValue> Coverage;
            int32 CoverageCount=0;
            auto OnCoveragePage=[&](){const int32 I=CoverageCount++;return I>=Offset && I-Offset<Limit;};
            for(const auto& S:R.Shapes)
            {
                if(!Exact.IsEmpty() && S.Id!=Exact)continue;
                if(!OnCoveragePage()) continue;
                auto Row=MakeShared<FJsonObject>();Row->SetStringField(TEXT("object_ref"),S.Id);
                Row->SetStringField(TEXT("state"),S.bDeleted?TEXT("removed_from_proposed_state"):
                    !S.Unsupported.IsEmpty()?TEXT("unsupported"):!S.bVisible?TEXT("not_editor_visible"):
                    !S.bGeometry?TEXT("no_geometry"):R.bPending?TEXT("pending"):
                    R.bCancelled?TEXT("cancelled"):!R.Failure.IsEmpty()?TEXT("incomplete"):
                    !S.Geometry && !S.bMaterializedGeometryAvailable?TEXT("geometry_unavailable"):TEXT("source_geometry_analyzed"));
                Row->SetStringField(TEXT("reason"),S.Unsupported);Row->SetStringField(TEXT("representation"),S.Representation);
                if (!R.RegionMode.IsEmpty()) {
                    Row->SetStringField(TEXT("component_class"),S.Class);
                    if (S.bDeleted) Row->SetStringField(TEXT("state"),TEXT("removed_in_draft"));
                    else if (!S.bHasRegionPartner && S.Unsupported.IsEmpty()) Row->SetStringField(TEXT("state"),TEXT("no_other_candidate_placement"));
                    Row->SetStringField(TEXT("actor_ref"),S.ActorId); Row->SetStringField(TEXT("mesh"),S.MeshPath);
                    if (S.Instance!=INDEX_NONE) Row->SetNumberField(TEXT("instance_index"),S.Instance);
                }
                Coverage.Add(MakeShared<FJsonValueObject>(Row));
            }
            for(const auto& S:R.ScopedOutShapes)
            {
                if(!Exact.IsEmpty() && S.Id!=Exact)continue;
                if(!OnCoveragePage()) continue;
                const bool Unknown=S.bMainPassEligible && S.bGeometry && !HasSourceGeometryProvider(S);
                auto Row=MakeShared<FJsonObject>();Row->SetStringField(TEXT("object_ref"),S.Id);
                Row->SetStringField(TEXT("state"),Unknown?TEXT("unsupported"):TEXT("outside_geometry_scope"));
                Row->SetStringField(TEXT("reason"),Unknown?S.Unsupported:TEXT("not_main_pass_geometry_eligible"));
                if (!R.RegionMode.IsEmpty())
                {
                    Row->SetStringField(TEXT("component_class"),S.Class);
                    Row->SetStringField(TEXT("reason"),S.bTerrainProxy?TEXT("landscape_render_proxy_excluded"):
                        !S.bMainPassEligible?TEXT("not_main_pass_geometry_eligible"):TEXT("outside_supported_surface_types"));
                }
                Row->SetStringField(TEXT("representation"),S.Representation);
                Coverage.Add(MakeShared<FJsonValueObject>(Row));
            }
            O->SetNumberField(TEXT("coverage_total"),CoverageCount);
            O->SetBoolField(TEXT("coverage_has_more"),Offset+Coverage.Num()<CoverageCount);
            O->SetArrayField(TEXT("coverage"),MoveTemp(Coverage));
        }
        int32 Unsupported=ScopedUnknown; for(const auto& S:R.Shapes) if(!S.Unsupported.IsEmpty() && !S.bDeleted) ++Unsupported;
        O->SetNumberField(TEXT("unsupported_objects"),Unsupported);
        O->SetBoolField(TEXT("geometry_coverage_complete"),Geometry && R.bComplete && !R.bPending && !R.bCancelled && R.Failure.IsEmpty() && Unsupported==0 && R.Limitations.IsEmpty());
        if (!Geometry && R.SurfaceOverlap)
        {
            FScopeLock ReportLock(&R.SurfaceOverlap->Mutex);
            O->SetObjectField(TEXT("surface_overlap"),Project(*R.SurfaceOverlap,Input,true));
        }
        return O;
    }
}

FViewportGeometrySnapshot CaptureViewportGeometry(UWorld& World, const FVector3d& Eye, const FMatrix44d& ViewProjection, bool bGameView)
{
    check(IsInGameThread());
    const double Started=FPlatformTime::Seconds();
    FViewportGeometrySnapshot Out;Out.Eye=Eye;Out.WorldPath=World.GetPathName();
    TArray<FShape> Inventory;
    if (!CaptureShapes(World,Inventory)) {Out.bScopeComplete=false;Out.Limitations.Add(TEXT("loaded_inventory_budget_exceeded"));}
    Out.InventoryCount=Inventory.Num();
    FConvexVolume Frustum;GetViewFrustumBounds(Frustum,ViewProjection,true);
    Inventory.RemoveAll([&](const FShape& S)
    {
        const auto* P=Cast<UPrimitiveComponent>(S.Component.Get());
        return !IsMainPassPrimitiveEligible(S,P,bGameView)
            || !Frustum.IntersectBox(S.Bounds.GetCenter(),S.Bounds.GetExtent())
            || S.Bounds.ComputeSquaredDistanceToPoint(Eye)>FMath::Square(5000.0);
    });
    Out.InScopeCount=Inventory.Num();
    Inventory.Sort([&](const FShape& A,const FShape& B)
    {return A.Bounds.ComputeSquaredDistanceToPoint(Eye)<B.Bounds.ComputeSquaredDistanceToPoint(Eye);});
    // Inventory is metadata-only. No triangle is read outside this bounded view/near scope.
    constexpr int32 ShapeBudget=128;constexpr int64 TriangleBudget=100000;
    TMap<FString,TSharedPtr<FGeometry,ESPMode::ThreadSafe>> Meshes;
    TMap<FString,FString> Representations;
    for (const FShape& S:Inventory)
    {
        if (Out.Shapes.Num()>=ShapeBudget)
        {
            Out.bScopeComplete=false;Out.Limitations.AddUnique(TEXT("viewport_shape_budget_exceeded"));
            Out.UncapturedBounds.Emplace(S.Id,S.Bounds);continue;
        }
        FViewportGeometryShape Row;Row.Id=S.Id;Row.Actor=S.ActorId;Row.Label=S.Label;Row.Mesh=S.MeshPath;
        Row.Matrix=S.Matrix;Row.Bounds=S.Bounds;Row.Instance=S.Instance;
        auto* Component=Cast<UPrimitiveComponent>(S.Component.Get());
        auto* Static=Cast<UStaticMeshComponent>(Component);
        UStaticMesh* Mesh=Static?Static->GetStaticMesh():nullptr;
        if (Mesh && Mesh->IsCompiling())
        {
            Row.Limitations.Add(TEXT("static_mesh_compilation_pending"));Out.bScopeComplete=false;Out.Shapes.Add(MoveTemp(Row));continue;
        }
        const FString Key=Mesh?Mesh->GetPathName()+FString::FromInt(Static->GetForcedLodModel())+S.SplineKey:S.Id;
        Row.bReliableRenderSurface=true;
        TArray<UMaterialInterface*> Materials;
        Component->GetUsedMaterials(Materials);
        if (Materials.IsEmpty()) Row.Limitations.Add(TEXT("material_unavailable"));
        for (const auto* Material:Materials)
        {
            if (!Material) {Row.Limitations.AddUnique(TEXT("material_unavailable"));continue;}
            const FMaterialRelevance R=Material->GetRelevance_Concurrent(World.GetFeatureLevel());
            if (!R.bOpaque || R.bMasked || R.bDisableDepthTest ||
#if UE_VERSION_OLDER_THAN(5, 9, 0)
				R.bUsesComplexSpecialRenderPath ||
#else
				UsesSubstrateTileType(R.SubstrateTileTypeMask, ESubstrateTileType::EComplexSpecial) ||
#endif
				 R.bUsesSingleLayerWaterMaterial || R.bHasVolumeMaterialDomain)
                Row.Limitations.AddUnique(TEXT("nonopaque_masked_special_pass_or_depth_override"));
            if (R.bUsesWorldPositionOffset || R.bUsesDisplacement || R.bUsesPixelDepthOffset) Row.Limitations.AddUnique(TEXT("material_position_or_depth_deformation"));
            if (R.bTwoSided) Row.Limitations.AddUnique(TEXT("two_sided_facing_unresolved"));
        }
        if (auto* MaterialMesh=Cast<UMeshComponent>(Component))
        {
            TArray<TObjectPtr<UMaterialInterface>> Overlays;MaterialMesh->GetMaterialSlotsOverlayMaterial(Overlays);
            if (MaterialMesh->GetOverlayMaterial() || Overlays.ContainsByPredicate([](const auto& M){return M!=nullptr;}))
                Row.Limitations.Add(TEXT("overlay_material_multiple_passes"));
        }
        const auto* Spline=Cast<USplineMeshComponent>(Static);
        if (Static && (Static->IsReverseCulling() != (Spline && ReverseSplineFacing(*Spline))))
            Row.Limitations.Add(TEXT("reverse_culling_facing_unresolved"));
        if (Mesh && Static->HasValidNaniteData()) Row.Limitations.Add(TEXT("nanite_fallback_not_actual_nanite_triangles"));
        if (Mesh && Mesh->GetRenderData() && Static->GetForcedLodModel()==0
            && (Mesh->GetRenderData()->LODResources.Num()>1 || Static->GetMinLOD()>0))
            Row.Limitations.Add(TEXT("automatic_render_lod_selection_unobserved"));
        if (auto* Existing=Meshes.Find(Key)) {Row.Geometry=*Existing;Row.Representation=Representations[Key];}
        else if (Mesh)
        {
            auto G=MakeShared<FGeometry,ESPMode::ThreadSafe>();
            const auto* Data=Mesh->GetRenderData();
            const int32 LOD=Static->GetForcedLodModel()>0?Static->GetForcedLodModel()-1:0;
            bool bRender=false;
            if (Data && Data->LODResources.IsValidIndex(LOD) && LOD>=Data->GetCurrentFirstLODIdx(0))
            {
                const auto& R=Data->LODResources[LOD];
                const auto& Positions=R.VertexBuffers.PositionVertexBuffer;
                if (R.IndexBuffer.GetAllowCPUAccess() && Positions.GetAllowCPUAccess()
                    && R.IndexBuffer.GetAllocatedSize()>=SIZE_T(R.IndexBuffer.GetNumIndices())*2 && Positions.GetNumVertices()>0 && Positions.GetNumVertices()<=200000)
                {
                    const int64 Count=R.IndexBuffer.GetNumIndices()/3;
                    if (Out.Triangles+Count<=TriangleBudget)
                    {
                        for (uint32 V=0;V<Positions.GetNumVertices();++V) G->Mesh.Vertices.Add(FVector3d(Positions.VertexPosition(V)));
                        for (const auto& Section:R.Sections) for (uint32 T=0;T<Section.NumTriangles;++T)
                        {
                            const uint32 I=Section.FirstIndex+T*3;
                            if (I+2>=uint32(R.IndexBuffer.GetNumIndices())) continue;
                            G->Mesh.Triangles.Add({int32(R.IndexBuffer.GetIndex(I)),int32(R.IndexBuffer.GetIndex(I+1)),int32(R.IndexBuffer.GetIndex(I+2))});
                        }
                        bRender=true;Row.Representation=FString::Printf(TEXT("render_lod_%d_cpu_triangles"),LOD);
                    }
                }
            }
            if (!bRender)
            {
                const auto* D=Mesh->GetMeshDescription(0);
                if (D && D->Vertices().Num()<=200000 && Out.Triangles+D->Triangles().Num()<=TriangleBudget) CopySourceTriangles(*D,*G);
                Row.Representation=TEXT("source_lod0_triangles");Row.Limitations.Add(TEXT("render_cpu_triangles_unavailable_source_only"));
            }
            if (Spline && !G->Mesh.Triangles.IsEmpty())
            {
                if (ApplySplineSlices(*Spline, *G, bRender ? FVector::OneVector : MeshBuildScale(*Mesh)))
                    Row.Representation += TEXT("_spline_deformed");
                else
                {
                    Row.Limitations.Add(TEXT("spline_deformation_unavailable"));
                    G->Mesh.Triangles.Reset();
                }
            }
            if (!G->Mesh.Triangles.IsEmpty()) {Row.Geometry=G;Meshes.Add(Key,G);Representations.Add(Key,Row.Representation);Out.Triangles+=G->Mesh.Triangles.Num();}
        }
        else if (auto* Dynamic=Cast<UDynamicMeshComponent>(Component))
        {
            auto G=MakeShared<FGeometry,ESPMode::ThreadSafe>();
            Dynamic->GetDynamicMesh()->ProcessMesh([&](const UE::Geometry::FDynamicMesh3& M)
            {
                if (Out.Triangles+M.TriangleCount()>TriangleBudget) return;
                TMap<int32,int32> Map;for(int32 V:M.VertexIndicesItr())Map.Add(V,G->Mesh.Vertices.Add(M.GetVertex(V)));
                for(int32 T:M.TriangleIndicesItr()){const auto V=M.GetTriangle(T);G->Mesh.Triangles.Add({Map[V.A],Map[V.B],Map[V.C]});}
            });
            Row.Representation=TEXT("dynamic_mesh_snapshot");
            if(!G->Mesh.Triangles.IsEmpty()){Row.Geometry=G;Out.Triangles+=G->Mesh.Triangles.Num();}
        }
        if (Row.Representation.StartsWith(TEXT("source_"))) Row.Limitations.AddUnique(TEXT("render_cpu_triangles_unavailable_source_only"));
        if (!Row.Geometry) {Row.Limitations.Add(TEXT("triangle_provider_or_budget_unavailable"));Out.bScopeComplete=false;}
        else ++Out.CapturedCount;
        Row.bReliableRenderSurface=Row.Geometry && Row.Limitations.IsEmpty();
        if (!Row.bReliableRenderSurface) Out.bScopeComplete=false;
        Out.Shapes.Add(MoveTemp(Row));
    }
    TSet<const FGeometry*> Counted;
    for(const auto& S:Out.Shapes)if(S.Geometry && !Counted.Contains(S.Geometry.Get()))
    {Counted.Add(S.Geometry.Get());Out.EstimatedBytes+=S.Geometry->Mesh.Vertices.GetAllocatedSize()+S.Geometry->Mesh.Triangles.GetAllocatedSize();}
    Out.CaptureSeconds=FPlatformTime::Seconds()-Started;
    return Out;
}

bool IsAnalysisCommand(const FString& Command) {return Command==TEXT("world.scene_context") || Command==TEXT("world.geometry_overlap");}

void Shutdown()
{
    if(!GCache)return;
    auto& C=*GCache;C.bShuttingDown.Store(true);
    FCoreUObjectDelegates::OnObjectModified.Remove(C.ModifiedHandle);
    FCoreUObjectDelegates::OnObjectPropertyChanged.Remove(C.PropertyHandle);
    FCoreUObjectDelegates::OnObjectTransacted.Remove(C.TransactionHandle);
    if(C.WorkerFuture.IsValid())C.WorkerFuture.Wait();
    delete GCache;GCache=nullptr;
}

bool Query(UWorld& World,const FString& Command,const FString& RequestId,const FJson& Input,FJson& Output,Contract::FDiagnostic& Error)
{
    check(IsInGameThread()); const bool Geometry=Command.EndsWith(TEXT("geometry_overlap")); auto& C=Cache();
    FString Ref=String(Input,TEXT("analysis_ref")); if(Ref.IsEmpty()) Ref=C.Requests.FindRef(RequestId);
    if(!String(Input,TEXT("analysis_ref")).IsEmpty())
        for(const TCHAR* Field:{TEXT("workspace_root"),TEXT("targets"),TEXT("regions"),TEXT("volume_ref"),TEXT("margin_cm"),TEXT("near_distance_cm"),TEXT("geometry_scope"),TEXT("region_mode"),TEXT("surface_overlap"),TEXT("include_contours"),TEXT("triangle_budget"),TEXT("highlight_seconds")})
            if(Input->HasField(Field))return Fail(Error,TEXT("scene_analysis_ref_scope_conflict"),TEXT("An analysis_ref fixes its source, scope and tolerance; only paging and object_ref may change."));
    TSharedPtr<FRecord,ESPMode::ThreadSafe> R;
    { FScopeLock Lock(&C.Mutex); R=C.Records.FindRef(Ref); }
    if(!Ref.IsEmpty() && !R) return Fail(Error,TEXT("scene_analysis_expired"),TEXT("Analysis reference expired; prepare from the current source again."));
    if(!R)
    {
        if(!Prepare(World,RequestId,Input,Geometry,R,Error)) return false;
        FScopeLock Lock(&C.Mutex);
        if(!R->WorkspaceRoot.IsEmpty())for(const auto& Entry:C.Records)
        {
            const auto& Previous=Entry.Value;
            if(Previous->World==R->World && Previous->WorkspaceRoot==R->WorkspaceRoot &&
                (Previous->WorkspaceFingerprint!=R->WorkspaceFingerprint || Previous->PreparedBundleFingerprint!=R->PreparedBundleFingerprint))
                Previous->bSuperseded.Store(true);
        }
        while(C.Order.Num()>=MaxRecords)
        {
            const FString Old=C.Order[0]; const auto Existing=C.Records.FindRef(Old);
            if(Existing && Existing->bPending) return Fail(Error,TEXT("scene_analysis_busy"),TEXT("Analysis snapshot capacity is occupied; finish/cancel outstanding operations."));
            C.Records.Remove(Old); C.Order.RemoveAt(0);
            for(auto It=C.Requests.CreateIterator();It;++It)if(It.Value()==Old)It.RemoveCurrent();
        }
        C.Records.Add(R->Ref,R); C.Order.Add(R->Ref);
    }
    else
    {
        FScopeLock RecordLock(&R->Mutex);
        if (Geometry && !R->VolumeRef.IsEmpty())
            return Fail(Error,TEXT("scene_volume_context_only"),TEXT("This modeled-volume reference pages world.scene_context objects."));
        if(R->bSuperseded.Load())return Fail(Error,TEXT("scene_analysis_superseded"),TEXT("A newer edit replaced this analysis; retrieve the newer operation."));
        if(!R->AppliedSummary && !CheckCurrent(*R,World,Error)) return false;
        if(Geometry && !R->bGeometryRequested)
        {
            if(R->AppliedSummary)return Fail(Error,TEXT("scene_analysis_already_applied"),TEXT("Analyze the current scene for geometry; this reference records an applied context-only snapshot."));
            int64 Vertices=0; for(auto& S:R->Shapes) if(!S.bDeleted) S.Geometry=CaptureMesh(S,Vertices);
            R->bGeometryRequested=true; R->bPending=true; R->bComplete=false;
        }
    }
    C.Requests.Add(RequestId,R->Ref); FScopeLock Lock(&R->Mutex);
    auto& Drawn=R->SurfaceOverlap?*R->SurfaceOverlap:*R;
    if (R->bComplete && !Drawn.Highlights.IsEmpty())
    {
        for (const auto& Loop:Drawn.Highlights) for(int32 I=0;I<Loop.Points.Num();++I)
            DrawDebugLine(&World,Loop.Points[I],Loop.Points[(I+1)%Loop.Points.Num()],
                Loop.bCoplanar?FColor::Red:FColor::Yellow,false,Drawn.HighlightSeconds,0,1.0f);
        Drawn.DrawnContours=Drawn.Highlights.Num();Drawn.Highlights.Reset();
    }
    Output=Project(*R,Input,Geometry); return true;
}

bool HasPending(const FString& RequestId)
{
    auto& C=Cache(); TSharedPtr<FRecord,ESPMode::ThreadSafe> R;
    {FScopeLock Lock(&C.Mutex);R=C.Records.FindRef(C.Requests.FindRef(RequestId));}
    if(!R)return false;FScopeLock Lock(&R->Mutex);return R->bPending;
}

void DeferPending(const FString& RequestId,TFunction<bool()> IsCancelled,TFunction<void()> Complete)
{
    auto& C=Cache();
    {
        FScopeLock Lock(&C.Mutex);C.Jobs.Add({RequestId,MoveTemp(IsCancelled),MoveTemp(Complete)});
        if(C.bWorkerActive)return;C.bWorkerActive=true;
    }
    C.WorkerFuture=Async(EAsyncExecution::ThreadPool,[]()
    {
        auto& C=Cache();
        for(;;)
        {
            FCache::FJob Job;
            {FScopeLock Lock(&C.Mutex);if(C.Jobs.IsEmpty()){C.bWorkerActive=false;return;}Job=MoveTemp(C.Jobs[0]);C.Jobs.RemoveAt(0);}
            RunPending(Job.RequestId,Job.IsCancelled);
            if(C.bShuttingDown.Load())return;
            AsyncTask(ENamedThreads::GameThread,[Complete=MoveTemp(Job.Complete)]() mutable {Complete();});
        }
    });
}

static void InspectRegions(FRecord& R,const TFunction<bool()>& Cancelled)
{
    TArray<int32> Order;
    TSet<const FGeometry*> Observed;
    for (int32 I=0;I<R.Shapes.Num();++I)
    {
        auto& S=R.Shapes[I];
        if (Cancelled()) {R.bCancelled=true;return;}
        if (!S.bHasRegionPartner) continue;
        if (S.Geometry)
        {
            for (const auto& L:S.Geometry->Limitations)
            {
                R.Limitations.AddUnique(L);
                if (L==TEXT("landscape_mixed_visibility_cells_unexamined")) R.bRegionCoverageComplete=false;
            }
            if (S.bEmptyRegion) continue;
            const bool BuildIndex=!S.Geometry->Tree;
            const double IndexStart=BuildIndex?FPlatformTime::Seconds():0;
            if (!PrepareRegionIndex(*S.Geometry,Cancelled,S.Unsupported)) S.Geometry.Reset();
            if (BuildIndex) {++R.RegionBuiltIndices;R.RegionIndexMs+=(FPlatformTime::Seconds()-IndexStart)*1000;}
            if (S.Geometry && !Observed.Contains(S.Geometry.Get()))
            {
                Observed.Add(S.Geometry.Get());++R.RegionUniqueSources;
                const auto& M=S.Geometry->Mesh;
                R.RegionSourceTriangles+=M.Triangles.Num();
                R.RegionSourceArrayBytes+=M.Vertices.GetAllocatedSize()+M.Triangles.GetAllocatedSize()
                    +M.TriangleIds.GetAllocatedSize()+M.SourceFaces.GetAllocatedSize();
            }
        }
        if (!S.Geometry) {R.bRegionCoverageComplete=false;continue;}
        Order.Add(I);
    }
    Order.Sort([&](int32 A,int32 B){const auto& L=R.Shapes[A];const auto& H=R.Shapes[B];
        return L.Bounds.Min.X==H.Bounds.Min.X?L.Id<H.Id:L.Bounds.Min.X<H.Bounds.Min.X;});
    const bool First=R.RegionMode==TEXT("exists");
    auto Check=[&](const FShape& A,const FShape& B,int32 Region)
    {
        if (!A.Bounds.Intersect(R.Regions[Region]) || !B.Bounds.Intersect(R.Regions[Region])) return;
        ++R.CandidatePairs;
        TArray<FValue> Samples;
        bool ShownConfirmed=false, ShownNear=false;
        double CoplanarArea=0, NearArea=0;
        const auto Stats=QueryRegionPair(*A.Geometry,A.RegionToWorld(),*B.Geometry,B.RegionToWorld(),R.Regions[Region],R.Near,
            R.TriangleBudget-R.CandidateTriangles,First,Cancelled,[&](const FRegionOverlapFragment& H)
        {
            (H.bCoplanar?CoplanarArea:NearArea)+=H.AreaCm2;
            bool& Shown=H.bCoplanar?ShownConfirmed:ShownNear;
            if (Shown && Samples.Num()>=(R.bContours?8:2)) return;
            Shown=true;
            if (R.HighlightSeconds>0 && R.Highlights.Num()<32)
            {
                auto& Outline=R.Highlights.AddDefaulted_GetRef();
                Outline.bCoplanar=H.bCoplanar; for(const auto& P:H.WorldPolygon) Outline.Points.Add(P);
            }
            const auto Face=[](const FShape& S,int32 Triangle) {
                return S.Geometry->Mesh.SourceFaces.IsValidIndex(Triangle)?S.Geometry->Mesh.SourceFaces[Triangle]:FIntPoint(Triangle,INDEX_NONE);};
            const auto FA=Face(A,H.TriangleA),FB=Face(B,H.TriangleB);
            auto O=MakeShared<FJsonObject>(); O->SetNumberField(TEXT("triangle_a"),FA.X);O->SetNumberField(TEXT("triangle_b"),FB.X);
            O->SetNumberField(TEXT("section_a"),FA.Y);O->SetNumberField(TEXT("section_b"),FB.Y);
            O->SetStringField(TEXT("kind"),H.bCoplanar?TEXT("source_coplanar"):TEXT("near_coplanar_candidate"));
            O->SetBoolField(TEXT("same_facing"),true);O->SetNumberField(TEXT("area_cm2"),H.AreaCm2);
            O->SetNumberField(TEXT("min_distance_cm"),H.MinDistanceCm);O->SetNumberField(TEXT("max_distance_cm"),H.MaxDistanceCm);
            FVector3d Point=FVector3d::ZeroVector;for (const auto& V:H.WorldPolygon) Point+=V;
            O->SetField(TEXT("world_cm"),Vec(Point/H.WorldPolygon.Num()));
            if (R.bContours) {TArray<FValue> Verts;for(const auto& P:H.WorldPolygon) Verts.Add(Vec(P));O->SetArrayField(TEXT("world_polygon_cm"),Verts);}
            Samples.Add(MakeShared<FJsonValueObject>(O));
        }, A.bRegionReverseWinding != B.bRegionReverseWinding);
        R.VisitedTriangles+=Stats.VisitedA; R.CandidateTriangles+=Stats.CandidateTriangles; R.ClipPairs+=Stats.ClippedPairs;
        R.ConfirmedFragments+=Stats.Coplanar; R.NearFragments+=Stats.Near;
        if (Stats.bComplete) ++R.AnalyzedPairs;
        else {
            R.bRegionScanComplete=false;R.bCancelled=Stats.bCancelled;
            R.Limitations.AddUnique(Stats.bCancelled?TEXT("cancelled"):First && Stats.Coplanar?TEXT("first_confirmation_returned"):
                R.CandidateTriangles>=R.TriangleBudget?TEXT("triangle_budget_reached"):TEXT("unavailable_or_singular_geometry"));
        }
        if (Samples.IsEmpty())return;
        auto O=MakeShared<FJsonObject>();
        O->SetStringField(TEXT("a"),A.Id);O->SetStringField(TEXT("b"),B.Id);
        O->SetStringField(TEXT("actor_a"),A.ActorId);O->SetStringField(TEXT("actor_b"),B.ActorId);
        O->SetNumberField(TEXT("region_index"),Region);O->SetStringField(TEXT("kind"),TEXT("region_surface_overlap"));
        O->SetNumberField(TEXT("coplanar_fragments"),Stats.Coplanar);O->SetNumberField(TEXT("near_fragments"),Stats.Near);
        O->SetNumberField(TEXT("coplanar_fragment_area_cm2"),CoplanarArea);
        O->SetNumberField(TEXT("near_fragment_area_cm2"),NearArea);
        O->SetBoolField(TEXT("pair_complete"),Stats.bComplete);
        O->SetBoolField(TEXT("samples_truncated"),Stats.Coplanar+Stats.Near>Samples.Num());O->SetArrayField(TEXT("samples"),Samples);
        R.Facts.Add(MakeShared<FJsonValueObject>(O));
        if (R.Facts.Num()>=MaxFacts) {R.bRegionScanComplete=false;R.Limitations.AddUnique(TEXT("result_group_budget_reached"));}
    };
    if (R.bReplacement)
    {
        TArray<double> MaxX;
        for (const int32 I:Order)
            MaxX.Add(FMath::Max(MaxX.IsEmpty()?-TNumericLimits<double>::Max():MaxX.Last(),R.Shapes[I].Bounds.Max.X));
        for (const int32 I:Order)
        {
            const auto& A=R.Shapes[I];
            if (!R.bRegionScanComplete) break;
            if (A.ReplacementRegion==INDEX_NONE) continue;
            const FBox Search=A.Bounds.ExpandBy(FMath::Max(R.Near,1.e-7));
            for (int32 J=Algo::LowerBound(MaxX,Search.Min.X); J<Order.Num() && R.bRegionScanComplete; ++J)
            {
                const auto& B=R.Shapes[Order[J]];
                if (B.Bounds.Min.X>Search.Max.X) break;
                if ((B.ReplacementRegion==INDEX_NONE || B.ReplacementRegion>A.ReplacementRegion) && Search.Intersect(B.Bounds))
                    Check(A,B,A.ReplacementRegion);
            }
        }
        return;
    }
    for(int32 K=0;K<R.Regions.Num() && R.bRegionScanComplete;++K)
    {
        for(int32 I=0;I<Order.Num() && R.bRegionScanComplete;++I)
        {
            const auto& A=R.Shapes[Order[I]];
            for(int32 J=I+1;J<Order.Num() && R.bRegionScanComplete;++J)
            {
                const auto& B=R.Shapes[Order[J]];
                if(B.Bounds.Min.X>A.Bounds.Max.X+FMath::Max(R.Near,1.e-7)) break;
                if(A.Bounds.ExpandBy(FMath::Max(R.Near,1.e-7)).Intersect(B.Bounds))Check(A,B,K);
            }
        }
    }
}

TSharedPtr<FJsonObject> InspectStaticMeshReplacement(UWorld& World, UStaticMesh& Target,
    const FMeshDescription& Candidate, const FString& Mode, int32 TriangleBudget)
{
    check(IsInGameThread());
    const double Start=FPlatformTime::Seconds();
    FRecord R;
    R.bReplacement=true;
    R.RegionMode=Mode;
    R.TriangleBudget=TriangleBudget;
    R.World=&World;
    R.WorldPath=World.GetPathName();
    R.Limitations.Add(TEXT("loaded_editor_world_source_lod0_only"));
    if (World.IsPartitionedWorld()) R.Limitations.Add(TEXT("loaded_world_partition_cells_only"));
    auto Incomplete=[&](const FString& Reason) {
        auto Result=MakeShared<FJsonObject>();
        Result->SetStringField(TEXT("presence"),TEXT("undetermined"));
        Result->SetStringField(TEXT("reason"),Reason);
        Result->SetBoolField(TEXT("region_coverage_complete"),false);
        return Result;
    };
    if (Candidate.Vertices().Num()>MaxCapturedVertices
        || int64(Candidate.Vertices().Num())*32+int64(Candidate.Triangles().Num())*192>MaxGeometryBytes)
        return Incomplete(TEXT("candidate_geometry_memory_budget"));
    TArray<FShape> Inventory;
    auto* Index=RefreshIndex(World,Inventory);
    if (!Index) return Incomplete(TEXT("scene_inventory_budget_exceeded"));
    const FVector BuildScale=Target.IsSourceModelValid(0)?Target.GetSourceModel(0).BuildSettings.BuildScale3D:FVector::OneVector;
    FBox LocalBox(ForceInit);
    const auto Positions=FStaticMeshConstAttributes(Candidate).GetVertexPositions();
    for (const FVertexID Vertex:Candidate.Vertices().GetElementIDs()) LocalBox+=FVector(Positions[Vertex])*BuildScale;
    if (!LocalBox.IsValid) return Incomplete(TEXT("empty_candidate_lod0"));
    FSharedGeometry NewGeometry=MakeShared<FGeometry,ESPMode::ThreadSafe>();
    TArray<FValue> Affected;
    int32 ReferenceCount=0;
    for (auto& S:Inventory)
    {
        if (S.StaticMesh.Get()!=&Target || !IsRegionConsumer(S)) continue;
        if (S.bSplineMesh) return Incomplete(TEXT("replacement_spline_domain_unpredicted"));
        ++ReferenceCount;
        if (ReferenceCount>MaxSnapshotObjects) return Incomplete(TEXT("replacement_placement_budget"));
        const FBox Original=S.Bounds;
        S.Bounds=LocalBox.TransformBy(S.Matrix);
        S.bChanged=true;
        S.ReplacementRegion=R.Regions.Add(S.Bounds.ExpandBy(FMath::Max(R.Near,1.e-7)));
        S.Geometry=NewGeometry;
        if (Affected.Num()<128)
        {
            auto Row=MakeShared<FJsonObject>();
            Row->SetStringField(TEXT("object_ref"),S.Id);
            Row->SetObjectField(TEXT("previous_bounds_cm"),Box(Original));
            Row->SetObjectField(TEXT("proposed_bounds_cm"),Box(S.Bounds));
            Affected.Add(MakeShared<FJsonValueObject>(Row));
        }
    }
    R.Changed=ReferenceCount;
    const auto Nearby=Neighbors(*Index,R.Regions,0);
    for (auto& S:Inventory)
        if (S.ReplacementRegion!=INDEX_NONE || Nearby.Contains(S.Id)) R.Shapes.Add(MoveTemp(S));
    Contract::FDiagnostic Error;
    if (!CaptureRegionSources(R,*Index,false,Error,&Candidate)) return Incomplete(Error.Code);
    if (R.Shapes.ContainsByPredicate([](const FShape& S){return S.ReplacementRegion!=INDEX_NONE && S.bHasRegionPartner;}))
    {
        CopySourceTriangles(Candidate,*NewGeometry);
        // The BVH is a pure function of positions, indices and source-face IDs.
        // Hash the actual detached data so same-name or unchanged-bounds edits cannot hit it.
        FSHA1 HashState;
        const auto AddArray=[&](const auto& Values)
        {
            const int32 Count=Values.Num();
            HashState.Update(reinterpret_cast<const uint8*>(&Count),sizeof(Count));
            if (Count) HashState.Update(reinterpret_cast<const uint8*>(Values.GetData()),Count*Values.GetTypeSize());
        };
        AddArray(NewGeometry->Mesh.Vertices); AddArray(NewGeometry->Mesh.Triangles); AddArray(NewGeometry->Mesh.SourceFaces);
        HashState.Final(); uint8 Bytes[20]; HashState.GetHash(Bytes);
        const FString Digest=BytesToHex(Bytes,UE_ARRAY_COUNT(Bytes));
        auto& C=Cache();
        if (C.LastReplacement && C.LastReplacementDigest==Digest)
            for (auto& S:R.Shapes) {if (S.Geometry==NewGeometry) S.Geometry=C.LastReplacement;}
        else
        {
            C.LastReplacement=NewGeometry;
            C.LastReplacementDigest=Digest;
        }
    }
    for (auto& S:R.Shapes) if (!S.Unsupported.IsEmpty()) S.Geometry.Reset();
    R.CaptureMs=(FPlatformTime::Seconds()-Start)*1000;
    const double ComputeStart=FPlatformTime::Seconds();
    {
        FScopeTryLock Worker(&Cache().Worker);
        if (!Worker.IsLocked()) return Incomplete(TEXT("scene_geometry_worker_occupied"));
        InspectRegions(R,[]{return false;});
    }
    R.ComputeMs=(FPlatformTime::Seconds()-ComputeStart)*1000;
    R.bComplete=true;
    auto Result=Project(R,MakeShared<FJsonObject>(),true);
    Result->RemoveField(TEXT("analysis_ref"));
    Result->SetStringField(TEXT("state"),TEXT("proposed"));
    Result->SetNumberField(TEXT("affected_placement_count"),ReferenceCount);
    Result->SetBoolField(TEXT("affected_placements_truncated"),ReferenceCount>Affected.Num());
    Result->SetArrayField(TEXT("affected_placements"),MoveTemp(Affected));
    Result->SetNumberField(TEXT("candidate_source_triangles"),Candidate.Triangles().Num());
    return Result;
}

static void InspectVolume(FRecord& R, const TFunction<bool()>& IsCancelled)
{
    FShape* Source = R.Shapes.FindByPredicate([&](const FShape& S){return S.Id == R.VolumeSourceId;});
    if (!Source || !Source->Geometry) { R.Failure=TEXT("scene_volume_source_unavailable"); return; }
    FGeometry& Volume=*Source->Geometry;
    if (!BuildVolumeTopology(Volume,IsCancelled,R.Failure) || !Volume.bClosedOriented || !Volume.bNonzeroShells)
    {
        if (R.Failure.IsEmpty()) R.Failure=TEXT("scene_volume_source_not_verified_closed");
        for (const FString& Limitation : Volume.Limitations) R.Limitations.AddUnique(Limitation);
        R.bCancelled=IsCancelled();
        return;
    }
    const FMatrix44d ToWorld=Source->RegionToWorld(), ToLocal=ToWorld.Inverse();
    int64 Remaining=R.TriangleBudget;
    for (FShape& S : R.Shapes)
    {
        if (IsCancelled()) {R.bCancelled=true;break;}
        if (S.Id==Source->Id) continue;
        EVolumeMatch Match=EVolumeMatch::Unresolved;
        if (S.Representation==TEXT("actor_location"))
            Match=ClassifyVolumePoint(Volume,FVector3d(ToLocal.TransformPosition(S.ComponentWorld.GetLocation())));
        else if (S.bEmptyRegion)
            Match=EVolumeMatch::Outside;
        else if (S.Geometry)
            Match=ClassifyVolumeMesh(Volume,ToWorld,*S.Geometry,S.RegionToWorld(),S.bTerrain,Remaining,IsCancelled,S.Unsupported);
        switch (Match)
        {
            case EVolumeMatch::Outside: continue;
            case EVolumeMatch::Unresolved: S.VolumeRelation=TEXT("unresolved"); R.bRegionCoverageComplete=false; continue;
            case EVolumeMatch::SurfaceContact: S.VolumeRelation=TEXT("surface_contact"); break;
            case EVolumeMatch::Inside: S.VolumeRelation=TEXT("candidate_surface_inside"); break;
            case EVolumeMatch::Encloses: S.VolumeRelation=TEXT("candidate_encloses_volume_component"); break;
            case EVolumeMatch::PointInside: S.VolumeRelation=TEXT("actor_location_inside"); break;
            case EVolumeMatch::PointOnBoundary: S.VolumeRelation=TEXT("actor_location_on_boundary"); break;
        }
        ++R.VolumeMatches;
    }
    R.VisitedTriangles=R.TriangleBudget-Remaining;
}

void RunPending(const FString& RequestId,const TFunction<bool()>& IsCancelled)
{
    auto& C=Cache(); TSharedPtr<FRecord,ESPMode::ThreadSafe> R;
    { FScopeLock Lock(&C.Mutex); R=C.Records.FindRef(C.Requests.FindRef(RequestId)); }
    if(!R) return;
    // One mathematics worker per Editor. Cancellation is checked before and inside expensive loops.
    FScopeLock Worker(&C.Worker);
    const auto Owner=R;
    const auto Destination=Owner->SurfaceOverlap && Owner->SurfaceOverlap->bPending?Owner->SurfaceOverlap:Owner;
    const auto Cancelled=[&](){return C.bShuttingDown.Load() || Owner->bSuperseded.Load() || (IsCancelled && IsCancelled());};
    {
        FScopeLock Lock(&Destination->Mutex);if(!Destination->bPending)return;
        R=MakeShared<FRecord,ESPMode::ThreadSafe>();R->Shapes=Destination->Shapes;R->Near=Destination->Near;R->Limitations=Destination->Limitations;
        R->RegionMode=Destination->RegionMode;R->Regions=Destination->Regions;R->bContours=Destination->bContours;R->TriangleBudget=Destination->TriangleBudget;
        R->HighlightSeconds=Destination->HighlightSeconds;
        R->VolumeSourceId=Destination->VolumeSourceId;
    }
    const double Started=FPlatformTime::Seconds();
    if (!R->VolumeSourceId.IsEmpty()) InspectVolume(*R,Cancelled);
    else if (!R->RegionMode.IsEmpty()) InspectRegions(*R,Cancelled);
    else
    {
    struct FAggregate {FString Object;int32 Surface=INDEX_NONE;double Area=0;FSurfaceFrame Frame;TArray<UE::Geometry::FGeneralPolygon2d> Regions;};
    TMap<FString,FAggregate> Aggregates;
    auto Aggregate=[&](const FString& Id,int32 Surface,double Area,const FGeometryFact& F)
    {
        auto& Total=Aggregates.FindOrAdd(Id+TEXT("|")+FString::FromInt(Surface));
        if(Total.Object.IsEmpty()){Total.Object=Id;Total.Surface=Surface;Total.Area=Area;Total.Frame=F.Frame;}
        auto Convert=[&](const UE::Geometry::FPolygon2d& P)
        {TArray<FVector2d> Vertices;for(const auto& V:P.GetVertices())Vertices.Add(Total.Frame.Project(F.Frame.Lift(V)));return UE::Geometry::FPolygon2d(Vertices);};
        for(const auto& Region:F.Regions)
        {
            auto Outer=Convert(Region.GetOuter());if(Outer.IsClockwise())Outer.Reverse();
            UE::Geometry::FGeneralPolygon2d Out(Outer);
            for(const auto& Hole:Region.GetHoles()){auto H=Convert(Hole);if(!H.IsClockwise())H.Reverse();Out.AddHole(H,false,false);}
            Total.Regions.Add(MoveTemp(Out));
        }
    };
    for(auto& S:R->Shapes)
    {
        if(Cancelled()) {R->bCancelled=true;break;}
        if(S.Geometry && !S.Geometry->bPrepared)
        {
            FString Error; if(!BuildGeometry(*S.Geometry,Cancelled,Error)) {S.Unsupported=Error;S.Geometry.Reset();}
        }
        if(S.Geometry) for(const auto& L:S.Geometry->Limitations) R->Limitations.AddUnique(L);
        if(S.Geometry && (S.Geometry->InternalDuplicateTriangles>0 || S.Geometry->InternalIntersectionSegments>0 || S.Geometry->InternalCoplanarRegions>0))
        {
            auto O=MakeShared<FJsonObject>();O->SetStringField(TEXT("a"),S.Id);O->SetStringField(TEXT("b"),S.Id);
            O->SetStringField(TEXT("kind"),TEXT("asset_internal_geometry"));O->SetStringField(TEXT("mesh"),S.MeshPath);
            O->SetNumberField(TEXT("duplicate_triangles"),S.Geometry->InternalDuplicateTriangles);
            O->SetNumberField(TEXT("intersection_segments"),S.Geometry->InternalIntersectionSegments);
            O->SetNumberField(TEXT("coplanar_regions"),S.Geometry->InternalCoplanarRegions);
            TArray<FValue> Points;for(const auto& P:S.Geometry->InternalWitnesses)Points.Add(Vec(FVector(S.Matrix.TransformPosition(P))));
            O->SetArrayField(TEXT("witnesses_cm"),Points);R->Facts.Add(MakeShared<FJsonValueObject>(O));
        }
    }
    // Sweep by minimum X; component/instance boxes narrow pairs without collision filtering.
    TArray<int32> Ordered; for(int32 I=0;I<R->Shapes.Num();++I) if(!R->Shapes[I].bDeleted && R->Shapes[I].bVisible && R->Shapes[I].bGeometry) Ordered.Add(I);
    Ordered.Sort([&](int32 A,int32 B){return R->Shapes[A].Bounds.Min.X<R->Shapes[B].Bounds.Min.X;});
    for(int32 I=0;I<Ordered.Num() && !R->bCancelled && R->Failure.IsEmpty();++I)
    {
        const auto& A=R->Shapes[Ordered[I]];
        for(int32 J=I+1;J<Ordered.Num();++J)
        {
            if(Cancelled()){R->bCancelled=true;break;}
            const auto& B=R->Shapes[Ordered[J]];
            if(B.Bounds.Min.X>A.Bounds.Max.X+R->Near) break;
            if((!A.bChanged&&!B.bChanged) || !A.Bounds.ExpandBy(R->Near).Intersect(B.Bounds)) continue;
            ++R->CandidatePairs;
            if(!A.Geometry || !B.Geometry) continue;
            const FString PairKey=ShapeSignature(A)+TEXT("|")+ShapeSignature(B)+FString::Printf(TEXT("|%.17g|%llu|%llu"),R->Near,A.Geometry->Mesh.Revision,B.Geometry->Mesh.Revision);
            FGeometryPairResult Pair;
            if(const auto* Cached=C.PairResults.Find(PairKey))Pair=*Cached;
            else
            {
                Pair=CompareGeometry(*A.Geometry,A.Matrix,*B.Geometry,B.Matrix,R->Near,Cancelled);
                if(Pair.bComplete && A.Representation!=TEXT("dynamic_mesh_snapshot") && B.Representation!=TEXT("dynamic_mesh_snapshot"))
                {
                    int64 Bytes=Pair.Facts.Num()*512;
                    for(const auto& F:Pair.Facts){Bytes+=F.Witnesses.Num()*24;for(const auto& P:F.Regions)Bytes+=P.GetOuter().GetVertices().Num()*32;}
                    if(Bytes<1024*1024)
                    {
                        if(C.PairResults.Num()>=256 || C.PairBytes+Bytes>16*1024*1024){C.PairResults.Empty();C.PairBytes=0;}
                        C.PairResults.Add(PairKey,Pair);C.PairBytes+=Bytes;
                    }
                }
            }
            if(Pair.bCancelled){R->bCancelled=true;break;}
            if(Pair.bComplete) ++R->AnalyzedPairs;
            for(const FString& L:Pair.Limitations) R->Limitations.AddUnique(L);
            for(const auto& F:Pair.Facts)
            {
                auto O=MakeShared<FJsonObject>(); O->SetStringField(TEXT("a"),A.Id);O->SetStringField(TEXT("b"),B.Id);O->SetStringField(TEXT("kind"),F.Kind);
                O->SetNumberField(TEXT("surface_a"),F.SurfaceA);O->SetNumberField(TEXT("surface_b"),F.SurfaceB);O->SetStringField(TEXT("certainty"),F.Certainty);
                O->SetBoolField(TEXT("same_facing"),F.bSameFacing);
                if(F.AreaCm2.IsSet())
                {
                    O->SetNumberField(TEXT("area_cm2"),F.AreaCm2.GetValue());
                    if(F.SurfaceAreaACm2.IsSet()) {O->SetNumberField(TEXT("surface_a_cm2"),F.SurfaceAreaACm2.GetValue());O->SetNumberField(TEXT("fraction_a"),F.AreaCm2.GetValue()/F.SurfaceAreaACm2.GetValue());}
                    if(F.SurfaceAreaBCm2.IsSet()) {O->SetNumberField(TEXT("surface_b_cm2"),F.SurfaceAreaBCm2.GetValue());O->SetNumberField(TEXT("fraction_b"),F.AreaCm2.GetValue()/F.SurfaceAreaBCm2.GetValue());}
                    if(F.Kind==TEXT("coplanar_overlap") || F.Kind==TEXT("duplicate_surface"))
                    {
                        Aggregate(A.Id,F.SurfaceA,F.SurfaceAreaACm2.GetValue(),F);
                        Aggregate(B.Id,F.SurfaceB,F.SurfaceAreaBCm2.GetValue(),F);
                    }
                }
                O->SetNumberField(TEXT("min_distance_cm"),F.MinDistanceCm);O->SetNumberField(TEXT("max_distance_cm"),F.MaxDistanceCm);
                TArray<FValue> Witnesses;for(const auto& P:F.Witnesses)Witnesses.Add(Vec(P));O->SetArrayField(TEXT("witnesses_cm"),Witnesses);
                if(F.TriangleHitCount>0)O->SetNumberField(TEXT("triangle_hit_count"),F.TriangleHitCount);
                if(F.bWitnessesTruncated)O->SetBoolField(TEXT("witnesses_truncated"),true);
                R->Facts.Add(MakeShared<FJsonValueObject>(O));
                if(R->Facts.Num()>=MaxFacts){R->Failure=TEXT("analysis_result_memory_budget_exceeded");break;}
            }
            if(!R->Failure.IsEmpty())break;
        }
    }
    for(auto& Entry:Aggregates)
    {
        auto& T=Entry.Value;TArray<UE::Geometry::FGeneralPolygon2d> Union;double Area=0;
        if(!UnionRegions(T.Regions,Union,Area)){R->Limitations.AddUnique(TEXT("multi_object_surface_union_failed"));continue;}
        auto O=MakeShared<FJsonObject>();O->SetStringField(TEXT("object_ref"),T.Object);O->SetNumberField(TEXT("surface"),T.Surface);
        O->SetNumberField(TEXT("union_area_cm2"),Area);O->SetNumberField(TEXT("surface_area_cm2"),T.Area);O->SetNumberField(TEXT("fraction"),Area/T.Area);
        R->SurfaceTotals.Add(MakeShared<FJsonValueObject>(O));
    }
    }
    // Facts, surface totals and coverage are the retained snapshot. No later
    // paging, stale check or apply consumer needs these raw mesh/BVH references.
    // Keep their availability as a fact so releasing them cannot change coverage.
    int32 ReleasedShapeGeometryRefs=0;
    for(auto& S:R->Shapes)
    {
        S.bMaterializedGeometryAvailable=S.Geometry.IsValid();
        if(S.Geometry) {++ReleasedShapeGeometryRefs;S.Geometry.Reset();}
    }
    R->ComputeMs=(FPlatformTime::Seconds()-Started)*1000;R->bPending=false;R->bComplete=!R->bCancelled&&R->Failure.IsEmpty();
    {
        FScopeLock Lock(&Destination->Mutex);
        Destination->Shapes=MoveTemp(R->Shapes);Destination->Facts=MoveTemp(R->Facts);
        Destination->SurfaceTotals=MoveTemp(R->SurfaceTotals);Destination->Limitations=MoveTemp(R->Limitations);
        Destination->CandidatePairs=R->CandidatePairs;Destination->AnalyzedPairs=R->AnalyzedPairs;
        Destination->bRegionScanComplete=R->bRegionScanComplete;Destination->bRegionCoverageComplete=R->bRegionCoverageComplete;
        Destination->VolumeMatches=R->VolumeMatches;
        Destination->CandidateTriangles=R->CandidateTriangles;Destination->ClipPairs=R->ClipPairs;Destination->VisitedTriangles=R->VisitedTriangles;
        Destination->ConfirmedFragments=R->ConfirmedFragments;Destination->NearFragments=R->NearFragments;
        Destination->RegionUniqueSources=R->RegionUniqueSources;Destination->RegionBuiltIndices=R->RegionBuiltIndices;
        Destination->RegionSourceTriangles=R->RegionSourceTriangles;Destination->RegionSourceArrayBytes=R->RegionSourceArrayBytes;
        Destination->RegionIndexMs=R->RegionIndexMs;
        Destination->Highlights=MoveTemp(R->Highlights);
        Destination->ComputeMs=R->ComputeMs;Destination->bCancelled=R->bCancelled;
        Destination->bComplete=R->bComplete;Destination->bPending=false;Destination->Failure=MoveTemp(R->Failure);
        int32 RetainedShapeGeometryRefs=0;
        for(const auto& S:Destination->Shapes)if(S.Geometry)++RetainedShapeGeometryRefs;
        UE_LOG(LogUaiSceneAnalysis, Display,
            TEXT("[UAI][SceneAnalysis] snapshot_geometry_materialized request=%s released_shape_refs=%d retained_shape_refs=%d shapes=%d cancelled=%s complete=%s"),
            *RequestId,ReleasedShapeGeometryRefs,RetainedShapeGeometryRefs,Destination->Shapes.Num(),
            Destination->bCancelled?TEXT("true"):TEXT("false"),Destination->bComplete?TEXT("true"):TEXT("false"));
    }
    if (Destination!=Owner)
    {
        // Optional facts cannot invalidate a context or acquire import custody.
        FScopeLock Lock(&Owner->Mutex);
        Owner->bPending=false; Owner->bComplete=true;
    }
}

bool ValidateForApply(UWorld& World,const FString& WorkspaceRoot,const FString& AnalysisRef,
    const Composition::HjsonImport::FPreparedAuthoringImport& Prepared,const TSharedRef<FJsonObject>& PreparedBundle,Contract::FDiagnostic& Error)
{
    check(IsInGameThread());auto& C=Cache();TSharedPtr<FRecord,ESPMode::ThreadSafe> R;
    {FScopeLock Lock(&C.Mutex);R=C.Records.FindRef(AnalysisRef);}
    if(!R)return Fail(Error,TEXT("scene_analysis_binding_invalid"),TEXT("Analysis reference is unavailable or expired."));
    if(R->WorldPath!=World.GetPathName())return Fail(Error,TEXT("scene_analysis_binding_invalid"),TEXT("The analyzed World identity differs from the World being applied."));
    if(!FPaths::IsSamePath(R->WorkspaceRoot,WorkspaceRoot))
        return Fail(Error,TEXT("scene_analysis_binding_invalid"),TEXT("The analyzed workspace directory differs from the directory being applied."));
    FScopeLock RecordLock(&R->Mutex);
    if(R->AppliedSummary)return Fail(Error,TEXT("scene_analysis_already_applied"),TEXT("Recover the original import operation, or analyze a new edit before applying again."));
    if(R->bSuperseded.Load())return Fail(Error,TEXT("scene_analysis_superseded"),TEXT("The analyzed edit has been superseded."));
    if(R->bPending || R->bCancelled || !R->Failure.IsEmpty()) return Fail(Error,TEXT("scene_analysis_not_ready"),TEXT("Selected analysis is pending, cancelled or failed."));
    if(!CheckCurrent(*R,World,Error))return false;
    if(Prepared.GetWorkspace()->GetWorkspaceFingerprint()!=R->WorkspaceFingerprint) return Fail(Error,TEXT("scene_analysis_stale"),TEXT("Edited workspace changed after analysis."));
    FString CanonicalBundle;
    if(!Contract::Json::TryCanonicalize(PreparedBundle,CanonicalBundle,Error))return false;
    if(Hash(CanonicalBundle)!=R->PreparedBundleFingerprint)
        return Fail(Error,TEXT("scene_analysis_stale"),TEXT("Prepared native changes, including structural edits, differ from the analyzed operation."));
    return true;
}

TSharedPtr<FJsonObject> ReadApplied(UWorld& World,const FString& AnalysisRef)
{
    check(IsInGameThread());auto& C=Cache();TSharedPtr<FRecord,ESPMode::ThreadSafe> R;
    {FScopeLock Lock(&C.Mutex);R=C.Records.FindRef(AnalysisRef);}
    auto Summary=MakeShared<FJsonObject>();Summary->SetStringField(TEXT("analysis_ref"),AnalysisRef);
    if(!R){Summary->SetStringField(TEXT("status"),TEXT("analysis_expired"));return Summary;}
    FScopeLock Lock(&R->Mutex);
    TArray<FShape> Actual;
    if(!CaptureShapes(World,Actual))
    {
        Summary->SetStringField(TEXT("status"),TEXT("verification_inventory_budget_exceeded"));
        Summary->SetBoolField(TEXT("geometry_recheck_required"),true);R->AppliedSummary=Summary;return Summary;
    }
    TSet<FString> Matched;
    int32 Verified=0;R->AppliedRecheck.Reset();
    auto Recheck=[&](const FString& Id,const FString& Reason)
    {auto O=MakeShared<FJsonObject>();O->SetStringField(TEXT("object_ref"),Id);O->SetStringField(TEXT("reason"),Reason);R->AppliedRecheck.Add(MakeShared<FJsonValueObject>(O));};
    if(R->bScopeUnknown)Recheck(World.GetPathName(),TEXT("world_or_construction_effect_requires_actual_scope_review"));
    for(const FShape& Expected:R->Shapes)
    {
        const FShape* Live=Actual.FindByPredicate([&](const FShape& S)
        {
            const bool Identity=(!Expected.ManagedId.IsEmpty() && S.ManagedId==Expected.ManagedId)
                || (!Expected.ActorGuid.IsEmpty() && S.ActorGuid==Expected.ActorGuid) || S.ActorId==Expected.ActorId;
            return Identity && S.ComponentName==Expected.ComponentName && S.Instance==Expected.Instance;
        });
        if(Live)Matched.Add(Live->Id);
        if(Expected.bDeleted){if(Live)Recheck(Live->Id,TEXT("expected_removal_still_present"));else ++Verified;continue;}
        if(!Live){Recheck(Expected.Id,TEXT("expected_component_missing_or_reconstructed"));continue;}
        if(!Expected.Unsupported.IsEmpty()){Recheck(Live->Id,Expected.Unsupported);continue;}
        if(Expected.MeshPath!=Live->MeshPath || Expected.Class!=Live->Class || Expected.bVisible!=Live->bVisible
            || !Expected.Matrix.Equals(Live->Matrix,1e-6) || Expected.MeshVersion!=Live->MeshVersion)
        {Recheck(Live->Id,TEXT("applied_geometry_or_transform_differs_from_prediction"));continue;}
        FShape Mutable=*Live;
        if((R->RegionMode.IsEmpty() || !Expected.ContentFingerprint.IsEmpty()) &&
            (!CaptureMutableFingerprint(Mutable) || Mutable.ContentFingerprint!=Expected.ContentFingerprint))
        {Recheck(Live->Id,TEXT("mutable_geometry_changed_or_unverifiable"));continue;}
        ++Verified;
    }
    for(const auto& Live:Actual)if((R->RegionMode.IsEmpty() || IsRegionConsumer(Live))
        && !Matched.Contains(Live.Id) && InRegions(Live,R->Regions,R->RegionMode.IsEmpty()?R->Margin+R->Near:0.0))
        Recheck(Live.Id,TEXT("native_created_or_changed_neighborhood_member"));
    Summary->SetStringField(TEXT("status"),R->AppliedRecheck.IsEmpty()?TEXT("predicted_source_state_matches"):TEXT("geometry_recheck_required"));
    Summary->SetBoolField(TEXT("geometry_was_analyzed"),R->bGeometryRequested && R->bComplete);
    Summary->SetNumberField(TEXT("verified_objects"),Verified);Summary->SetNumberField(TEXT("recheck_count"),R->AppliedRecheck.Num());
    Summary->SetStringField(TEXT("detail"),TEXT("Reuse scene_context with this analysis_ref to page the applied verification; it is a historical snapshot, not a new current-scene analysis."));
    R->AppliedSummary=Summary;return Summary;
}
}
