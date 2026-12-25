#include "DomainAdapters/WorldRead/SceneAnalysis/UeAgentLandscapeRegion.h"
#include "DomainAdapters/WorldRead/SceneAnalysis/UeAgentSceneGeometry.h"
#include "LandscapeComponent.h"
#include "LandscapeDataAccess.h"
#include "LandscapeProxy.h"
#include "Engine/Texture2D.h"

namespace UE::UAI::SceneAnalysis
{
namespace
{
template <typename T>
const UTexture2D* LegacyXYOffset(const T& Component)
{
	if constexpr (requires { Component.XYOffsetmapTexture; }) return Component.XYOffsetmapTexture;
	return nullptr;
}

template <typename T>
bool HasXYData(T& Data)
{
	if constexpr (requires { Data.GetRawXYOffsetData(); }) return Data.GetRawXYOffsetData() != nullptr;
	return false;
}
}

FString LandscapeRegionRevision(const ULandscapeComponent& C)
{
    FString Key=FString::Printf(TEXT("%d|%d|%d|"),C.GetSectionBase().X,C.GetSectionBase().Y,C.ComponentSizeQuads);
    auto Add=[&](const UTexture2D* Texture)
    {
        if (Texture) Key+=Texture->GetPathName()+TEXT("|")+Texture->Source.GetId().ToString(EGuidFormats::Digits)+TEXT("|");
    };
    Add(C.GetHeightmap(false)); Add(LegacyXYOffset(C));
    for (const auto& Layer:C.GetWeightmapLayerAllocations(false))
        if (Layer.LayerInfo==ALandscapeProxy::VisibilityLayer)
        {
            Key+=FString::Printf(TEXT("visibility:%d:%d|"),Layer.WeightmapTextureIndex,Layer.WeightmapTextureChannel);
            const auto& Maps=C.GetWeightmapTextures(false);
            if (Maps.IsValidIndex(Layer.WeightmapTextureIndex)) Add(Maps[Layer.WeightmapTextureIndex]);
        }
    return Key;
}

bool CaptureLandscapeRegion(ULandscapeComponent& C,const FMatrix44d& Matrix,const FBox& Bounds,const TArray<FBox>& Regions,FGeometry& G,
    TFunctionRef<bool(int64,int64)> Reserve,FString& Error)
{
    const int32 Q=C.ComponentSizeQuads;
    const auto* Height=C.GetHeightmap(false);
    if (!Height || !Height->Source.IsValid() || Height->Source.GetNumMips()<1 || Q<=0 || Q>1023)
    {Error=TEXT("landscape_height_source_unavailable");return false;}
    if (FMath::Abs(Matrix.Determinant())<UE_DOUBLE_SMALL_NUMBER) {Error=TEXT("landscape_singular_transform");return false;}
    const FMatrix44d Inverse=Matrix.Inverse();
    TSet<int32> Cells;
    for (const FBox& R:Regions)
    {
        if (!Bounds.Intersect(R)) continue;
        const FBox L=R.TransformBy(Inverse);
        FIntPoint Min(0,0),Max(Q-1,Q-1);
        if (!LegacyXYOffset(C))
        {
            if (L.Max.X<0 || L.Min.X>Q || L.Max.Y<0 || L.Min.Y>Q) continue;
            Min.X=FMath::Clamp(FMath::FloorToInt(FMath::Clamp(L.Min.X,0.,double(Q))),0,Q-1);
            Min.Y=FMath::Clamp(FMath::FloorToInt(FMath::Clamp(L.Min.Y,0.,double(Q))),0,Q-1);
            Max.X=FMath::Clamp(FMath::FloorToInt(FMath::Clamp(L.Max.X,0.,double(Q))),0,Q-1);
            Max.Y=FMath::Clamp(FMath::FloorToInt(FMath::Clamp(L.Max.Y,0.,double(Q))),0,Q-1);
        }
        for(int32 Y=Min.Y;Y<=Max.Y;++Y) for(int32 X=Min.X;X<=Max.X;++X) Cells.Add(Y*Q+X);
    }
    if (Cells.IsEmpty()) return true;
    if (!Reserve(FMath::Min<int64>(int64(Q+1)*(Q+1),int64(Cells.Num())*4),int64(Cells.Num())*2)) return false;
    FLandscapeComponentDataInterface Data(&C,0,false); // final composed height, no edit-layer override
    if (!Data.GetRawHeightData() || (LegacyXYOffset(C) && !HasXYData(Data)))
    {Error=TEXT("landscape_mip_unavailable");return false;}
    TArray<uint8> Visibility;
    for (const auto& Layer:C.GetWeightmapLayerAllocations(false))
    {
        if (Layer.LayerInfo!=ALandscapeProxy::VisibilityLayer) continue;
        const auto& Maps=C.GetWeightmapTextures(false);
        if (!Maps.IsValidIndex(Layer.WeightmapTextureIndex) || !Maps[Layer.WeightmapTextureIndex]
            || !Maps[Layer.WeightmapTextureIndex]->Source.IsValid() || Layer.WeightmapTextureChannel>=4
            || !Data.GetWeightmapTextureData(ALandscapeProxy::VisibilityLayer,Visibility,false,true) || Visibility.Num()!=(Q+1)*(Q+1))
        {Error=TEXT("landscape_visibility_source_unavailable");return false;}
        break;
    }
    TMap<int32,int32> Vertices;
    auto Vertex=[&](int32 Key)
    {
        if(const int32* V=Vertices.Find(Key)) return *V;
        const int32 Id=G.Mesh.Vertices.Add(Data.GetLocalVertex(Key%(Q+1),Key/(Q+1)));
        Vertices.Add(Key,Id); return Id;
    };
    auto Ordered=Cells.Array(); Ordered.Sort();
    for (int32 Cell:Ordered)
    {
        const int32 X=Cell%Q,Y=Cell/Q,I=Y*(Q+1)+X,J=I+Q+1;
        if (!Visibility.IsEmpty())
        {
            const uint8 A=Visibility[I],B=Visibility[I+1],D=Visibility[J],E=Visibility[J+1];
            if (A==255 && B==255 && D==255 && E==255) continue;
            if (A || B || D || E)
            { G.Limitations.AddUnique(TEXT("landscape_mixed_visibility_cells_unexamined")); continue; }
        }
        const int32 A=Vertex(I), B=Vertex(I+1), D=Vertex(J), E=Vertex(J+1);
        G.Mesh.Triangles.Emplace(A,E,B); G.Mesh.SourceFaces.Emplace(2*Cell,0);
        G.Mesh.Triangles.Emplace(A,D,E); G.Mesh.SourceFaces.Emplace(2*Cell+1,0);
    }
    G.Limitations.AddUnique(TEXT("landscape_final_height_mip0_not_render_lod_nanite_material_or_skirts"));
    return true;
}
}
