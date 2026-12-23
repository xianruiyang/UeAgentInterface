#pragma once

#include "CoreMinimal.h"

class USkeletalMesh;
class UPhysicsAsset;

namespace UE::UAI::AnimationSurface
{
class FSurface;
struct FFoldLine
{
    int32 Face[2]={INDEX_NONE,INDEX_NONE}; // Original render identities, independent of region indexing.
    FVector3d End[2]={FVector3d::ZeroVector,FVector3d::ZeroVector};
    FVector3d Bary[2][2]={{FVector3d::ZeroVector,FVector3d::ZeroVector},
                          {FVector3d::ZeroVector,FVector3d::ZeroVector}}; // [surface][line endpoint]
};

enum class EReferenceFold : uint8 { Accepted, MissingFace, MissingShape, ShapeBoundary, Chord, NoPath, Precision, InvalidCoordinates };
const TCHAR* ReferenceFoldName(EReferenceFold Reason);

struct FReferenceFoldInterval
{
    double From=0., To=1.;
    EReferenceFold Reason=EReferenceFold::NoPath;
    int32 Shape[2]={INDEX_NONE,INDEX_NONE};
    double HalfThickness[2]={0.,0.};
    double PathUpper=0.;
};

// Native snapshot. Geometry queries only see copied reference-space values.
class FReferenceFoldShapes
{
public:
    static TSharedPtr<const FReferenceFoldShapes> Capture(USkeletalMesh& Mesh,const UPhysicsAsset* Physics,
        TConstArrayView<FTransform> ReferencePose,TFunctionRef<bool()> Cancelled);
    FString PhysicsAsset;
    double CaptureSeconds=0.;
    bool SameGeometry(const FReferenceFoldShapes& Other) const;
    // Local fold thresholds only. A scale never supplies a contact surface.
    bool MissingDirectScale(int32 Bone) const;
    void AddMaterialScale(int32 Bone,const FString& Name,const FVector& Center,double RadiusCm);
private:
    friend class FReferenceFolds;
    struct FShape
    {
        enum class EType : uint8 { Round, Box, Convex, Tapered };
        FString Name;
        EType Type=EType::Round;
        FTransform Pose=FTransform::Identity;
        FVector A=FVector::ZeroVector,B=FVector::ZeroVector,HalfBox=FVector::ZeroVector;
        double Radius=0., OtherRadius=0.;
        TArray<FVector> Points;
        TArray<int32> Indices;
        double Distance(const FVector& Point) const;
        double Thickness(const FVector& From,const FVector& To,double& Upper) const;
    };
    TArray<FShape> Shapes;
    TArray<TArray<int32>> ShapesByBone;
    TArray<int32> Owners;
    TSet<int32> UnresolvedBodies;
    bool Read(USkeletalMesh& Mesh,const UPhysicsAsset* Physics,TConstArrayView<FTransform> ReferencePose,TFunctionRef<bool()> Cancelled);
};

class FReferenceFolds
{
public:
    static TSharedPtr<const FReferenceFolds> Build(const FSurface& Surface, TConstArrayView<FVector3f> Reference,
        TSharedPtr<const FReferenceFoldShapes> Shapes,double GeometryTolerance,TFunctionRef<bool()> Cancelled);
    static constexpr double ReferenceToleranceCm=1.e-5;
    bool MayExempt(int32 RenderA,int32 RenderB) const;
    bool CoincidentNearest(int32 RenderA,int32 RenderB,const FVector (&PosedA)[3],const FVector (&PosedB)[3],
        const FVector& Crossing,double Tolerance,FVector& OnA,FVector& OnB) const;
    void ReferenceTriangle(int32 Render,FVector (&Vertices)[3]) const;
    bool Locate(int32 Render,const FVector& Bary,FVector& Point,int32& Shell) const;
    // Test the two pointwise exclusion reasons used by the exterior
    // closest-pair traversal. False does not establish an exemption.
    bool ChordOrMissingShape(const int32 (&Faces)[2],const FVector (&Points)[2]) const;
    EReferenceFold Bound(const int32 (&Faces)[2],const TConstArrayView<FVector> (&Points)[2],
        const FVector (&Centers)[2],const double (&Radii)[2],FReferenceFoldInterval& Result,TFunctionRef<bool()> Cancelled) const;
    // Scratch for one ordered cell pair per traversal. Never shared across workers.
    struct FNearestPaths
    {
        const FReferenceFolds* Mesh=nullptr;
        FIntPoint Pair{INDEX_NONE,INDEX_NONE};
        TArray<double,TInlineAllocator<64>> Lengths;
        double Limit=0.;
        int Requests=0,Reused=0;
        // Only for repeated classification of this exact ordered pair.
        // Shape choice and graph topology are immutable, witnesses are not.
        FIntPoint Face{INDEX_NONE,INDEX_NONE};
        int32 FixedShape[2]={INDEX_NONE,INDEX_NONE};
        bool Constant=false,HasFit=true;
        FVector Anchor[2]={FVector::ZeroVector,FVector::ZeroVector};
        double Route=-1.;
        int64 Bounded=0,Searches=0,NearThreshold=0,Intervals=0;
    };
    bool Classify(const FFoldLine& Line,double Tolerance,TArray<FReferenceFoldInterval>& Segments,TFunctionRef<bool()> Cancelled,FNearestPaths* Routes=nullptr) const;
    const FString& ShapeName(int32 Index) const { return Native->Shapes[Index].Name; }
    const FString& PhysicsAsset() const {return Native->PhysicsAsset;}
    double BuildSeconds=0.;

private:
    friend class FSurface;

    EReferenceFold BoundImpl(const int32 (&Faces)[2],const TConstArrayView<FVector> (&Points)[2],
        const FVector (&Centers)[2],const double (&Radii)[2],FReferenceFoldInterval& Result,TFunctionRef<bool()> Cancelled,
        FNearestPaths* Nearby,bool FullWitness=false) const;
    TSharedPtr<const FReferenceFoldShapes> Native;
    struct FCell
    {
        FIntVector Vertices;
        int32 Body=INDEX_NONE, Shell=INDEX_NONE;
        TArray<int32,TInlineAllocator<6>> Nodes;
    };
    struct FNode
    {
        FVector Position;
        TArray<int32,TInlineAllocator<6>> Faces;
        int32 Mate=INDEX_NONE;
    };
    TArray<FVector3f> Rest;
    TArray<FCell> Cells;
    TArray<int32> RenderToCell;
    TArray<FNode> Nodes;
    // Shared by all pose readers. Only complete adjacency lists are
    // indexed. Beyond this bounded prefix Path walks the original fan.
    struct FPathEdge { double Length; int32 Next; };
    TArray<int32> EdgeOffsets;
    TArray<FPathEdge> Edges;
    bool IndexPaths(TFunctionRef<bool()> Cancelled);
    TArray<double> MaximumScale;
    TSet<FIntPoint> FittedShells;
    struct FFittingPatch { TArray<int32,TInlineAllocator<8>> Nodes; };
    TMap<FIntPoint,FFittingPatch> FittingPatches;
    TOptional<double> CoincidentScale(int32 RenderA,int32 RenderB) const;
    struct FShapeBound { int Cells[2]; double MaxScale=MAX_dbl; bool Ambiguous=false; };
    TOptional<EReferenceFold> CheckShapes(const int32 (&Render)[2],const TConstArrayView<FVector> (&Points)[2],
        const FVector (&Center)[2],const double (&Motion)[2],FReferenceFoldInterval& R,FShapeBound& Domain) const;
    int32 AddNode(int32 Cell,const FVector& P);
    void Fit(int32 A,int32 B,double Gap);
    double FittedPath(int32 A,int32 B,const FVector& P,const FVector& Q) const;
    double Path(int32 A,int32 B,const FVector& P,const FVector& Q,double Limit,TFunctionRef<bool()> Cancelled,
        TArrayView<double> Row={}) const;
};
}
