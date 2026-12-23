#include "Misc/AutomationTest.h"
#include "DomainAdapters/WorldRead/SceneAnalysis/UeAgentRegionOverlap.h"
#include "DomainAdapters/WorldRead/SceneAnalysis/UeAgentSceneGeometry.h"
#include "Math/TranslationMatrix.h"

namespace
{
    using namespace UE::UAI::SceneAnalysis;
    using FSourceGeometry = UE::UAI::SceneAnalysis::FGeometry;
    const FMatrix44d Identity=FMatrix44d::Identity;

    void Grid(FSourceGeometry& G, int32 Width, int32 HoleX = INDEX_NONE)
    {
        for (int32 Y=0;Y<=Width;++Y) for (int32 X=0;X<=Width;++X)
            G.Mesh.Vertices.Emplace(X,Y,0);
        for (int32 Y=0;Y<Width;++Y) for (int32 X=0;X<Width;++X)
        {
            if (X==HoleX && Y==HoleX) continue;
            const int32 Base=Y*(Width+1)+X, Upper=Base+Width+1;
            G.Mesh.Triangles.Emplace(Base,Upper+1,Base+1);
            G.Mesh.Triangles.Emplace(Base,Upper,Upper+1);
        }
    }
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FUaiRegionOverlapKernelTest,
    "UeAgentInterface.DomainAdapters.WorldRead.RegionOverlap.Kernel",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FUaiRegionOverlapKernelTest::RunTest(const FString&)
{
    FSourceGeometry G; Grid(G,256); // 131072 source triangles, shared by all placements.
    FString Error;
    double T=FPlatformTime::Seconds();
    if (!TestTrue(TEXT("cold index"),PrepareRegionIndex(G,{},Error))) return false;
    const double ColdMs=(FPlatformTime::Seconds()-T)*1000;
    T=FPlatformTime::Seconds();
    TestTrue(TEXT("hot index"),PrepareRegionIndex(G,{},Error));
    AddInfo(FString::Printf(TEXT("region_index triangles=%d vertices=%d cold_ms=%.3f hot_ms=%.3f"),
        G.Mesh.Triangles.Num(),G.Mesh.Vertices.Num(),ColdMs,(FPlatformTime::Seconds()-T)*1000));
    const FBox Local(FVector(120.25,120.25,-1),FVector(121.75,121.75,1));
    const FBox Whole(FVector(-1,-1,-1),FVector(259,259,1));
    auto Run=[&](const TCHAR* Label,const FSourceGeometry& Other,const FMatrix44d& Placement,const FBox& Region,
        bool First=false,int64 Budget=15000000,bool OppositeCullModes=false)
    {
        double Area=0; bool Inside=true;
        const double Start=FPlatformTime::Seconds();
        const auto S=QueryRegionPair(G,Identity,Other,Placement,Region,.02,Budget,First,{},
            [&](const FRegionOverlapFragment& H){
                Area+=H.AreaCm2;
                for (const auto& P:H.WorldPolygon) Inside &= Region.ExpandBy(1.e-8).IsInsideOrOn(P);
            },OppositeCullModes);
        TestTrue(FString::Printf(TEXT("%s: world fragments clipped"),Label),Inside);
        AddInfo(FString::Printf(TEXT("region_query sample=%s ms=%.3f visited_a=%lld candidate_triangles=%lld clipped_pairs=%lld coplanar=%lld near=%lld area=%.8f complete=%d"),
            Label,(FPlatformTime::Seconds()-Start)*1000,S.VisitedA,S.CandidateTriangles,S.ClippedPairs,S.Coplanar,S.Near,Area,S.bComplete));
        return TPair<FRegionOverlapStats,double>(S,Area);
    };
    auto LocalHit=Run(TEXT("local_shared_mesh"),G,Identity,Local);
    TestTrue(TEXT("local area"),LocalHit.Key.bComplete && FMath::IsNearlyEqual(LocalHit.Value,2.25,1.e-8));
    TestTrue(TEXT("large identical first proof"),Run(TEXT("dense_first"),G,Identity,Whole,true).Key.Coplanar==1);
    auto Dense=Run(TEXT("dense_bounded"),G,Identity,Whole,false,100000);
    TestTrue(TEXT("bounded coverage"),!Dense.Key.bComplete && Dense.Key.Coplanar>0 && Dense.Key.CandidateTriangles==100000);
    auto Full=Run(TEXT("dense_full"),G,Identity,Whole);
    TestTrue(TEXT("all 131072 triangle fragments"),Full.Key.bComplete && Full.Key.Coplanar==131072 && FMath::IsNearlyEqual(Full.Value,65536.0));
    auto Sparse=Run(TEXT("large_sparse"),G,FTranslationMatrix(FVector(255.5,255.5,0)),Whole);
    TestTrue(TEXT("large sparse measure and bounded leaf traversal"),Sparse.Key.bComplete && Sparse.Key.VisitedA<100 && FMath::IsNearlyEqual(Sparse.Value,.25,1.e-8));
    TestEqual(TEXT("outside actual overlap"),Run(TEXT("overlap_only_outside"),G,FTranslationMatrix(FVector(150,0,0)),Local).Value,0.0);
    TestEqual(TEXT("shared boundary"),Run(TEXT("boundary"),G,FTranslationMatrix(FVector(256,0,0)),Whole).Value,0.0);
    TestEqual(TEXT("different elevation"),Run(TEXT("separated"),G,FTranslationMatrix(FVector(0,0,.03)),Local).Value,0.0);
    auto Near=Run(TEXT("near"),G,FTranslationMatrix(FVector(0,0,.01)),Local);
    TestTrue(TEXT("near candidate distinct"),Near.Key.Coplanar==0 && Near.Key.Near>0);
    const FMatrix44d MirrorX=FTransform(FQuat::Identity,FVector(256,0,0),FVector(-1,1,1)).ToMatrixWithScale();
    const FMatrix44d MirrorZ=FScaleMatrix(FVector(1,1,-1));
    TestTrue(TEXT("mirrored component tangent retains front"),Run(TEXT("tangent_mirror"),G,MirrorX,Local,false,10000,true).Key.Coplanar>0);
    TestEqual(TEXT("mirrored component normal reverses front"),Run(TEXT("normal_mirror"),G,MirrorZ,Local,false,10000,true).Value,0.0);
    TestEqual(TEXT("explicit reverse culling rejects near surfaces"),
        Run(TEXT("reverse_near"),G,FTranslationMatrix(FVector(0,0,.01)),Local,false,10000,true).Key.Near,int64(0));
    TestEqual(TEXT("non-Nanite ISM tangent mirror shares component culling"),
        Run(TEXT("instance_tangent_mirror"),G,MirrorX,Local).Value,0.0);
    FSourceGeometry Tile; Grid(Tile,2,0);
    TestTrue(TEXT("index tile"),PrepareRegionIndex(Tile,{},Error));
    const FBox Hole(FVector(.1,.1,-1),FVector(.9,.9,1));
    TestEqual(TEXT("omitted hole"),Run(TEXT("terrain_hole"),Tile,Identity,Hole).Value,0.0);
    auto TilePresent=Run(TEXT("terrain_valid_cells"),Tile,Identity,FBox(FVector(0,0,-1),FVector(2,2,1)));
    TestTrue(TEXT("remaining cell area"),FMath::IsNearlyEqual(TilePresent.Value,3.0,1.e-8));
    FMatrix44d Sloped=FTransform(FRotator(45,20,90),FVector(2000,3000,4000),FVector(-2,3,1)).ToMatrixWithScale();
    double SlopeArea=0;
    QueryRegionPair(Tile,Sloped,Tile,Sloped,FBox(FVector(1900,2900,3900),FVector(2100,3100,4100)),0,10000,false,{},
        [&](const auto& H){SlopeArea+=H.AreaCm2;});
    TestTrue(TEXT("mirrored sloped true area"),FMath::IsNearlyEqual(SlopeArea,18.0,1.e-7));
    // Saved native cap polygons, expressed in world cm. Triangulations are
    // independent on the two sides, as they are for unrelated mesh components.
    auto ReplayCaps=[&](const TCHAR* Name,TArray<FVector2d> A,TArray<FVector2d> B,double Z,double Expected)
    {
        auto Fill=[&](FSourceGeometry& Shape,const TArray<FVector2d>& Polygon)
        {
            for (const auto& P:Polygon) Shape.Mesh.Vertices.Emplace(P.X,P.Y,Z);
            for (int32 I=2;I<Polygon.Num();++I) Shape.Mesh.Triangles.Emplace(0,I-1,I);
            return PrepareRegionIndex(Shape,{},Error);
        };
        FSourceGeometry Left,Right;
        if (!Fill(Left,A)||!Fill(Right,B)) {AddError(FString(Name)+TEXT(": source index failed"));return;}
        double Area=0;
        const auto Replay=QueryRegionPair(Left,Identity,Right,Identity,
            FBox(FVector(-10000,-10000,Z-1),FVector(10000,10000,Z+1)),0,10000,false,{},
            [&](const auto& H){Area+=H.AreaCm2;});
        TestTrue(Name,Replay.bComplete && FMath::IsNearlyEqual(Area,Expected,.001));
        AddInfo(FString::Printf(TEXT("region_saved_form %s area_cm2=%.8f expected_cm2=%.8f"),Name,Area,Expected));
    };
    ReplayCaps(TEXT("faculty_proofdeck"),{{-1600.0001100044492,-3900},{-1600.000001607064,-3900},
        {-940,-3499.999999026022},{-940,-2400},{-2900,-2400},{-2900,-3500.0000338475224}},
        {{-3850,-5825},{-1150,-5825},{-1150,-3425},{-3850,-3425}},0,509886.407199851);
    ReplayCaps(TEXT("plate_one_side"),{{4006,-3694},{4194,-3694},{4194,-3506},{4006,-3506}},
        {{4100,-3668},{4400,-3668},{4400,-3532},{4100,-3532}},-480,12784);
    ReplayCaps(TEXT("echo_gallery"),{{3000,-3525},{3445,-3525},{3445,-3150},{3000,-3150}},
        {{3200,-3355},{6130,-3355},{6130,-3140},{3200,-3140}},120,50225);
    ReplayCaps(TEXT("700_cm_shared_edge"),{{0,0},{700,0},{700,700},{0,700}},
        {{700,0},{1400,0},{1400,700},{700,700}},0,0);
    return true;
}
