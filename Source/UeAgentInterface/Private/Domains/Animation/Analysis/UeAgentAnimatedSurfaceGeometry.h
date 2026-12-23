#pragma once

#include "CoreMinimal.h"
#include "Domains/Animation/Analysis/UeAgentLocalOverlapEvidence.h"
#include "UeAgentReferenceFolds.h"

DECLARE_LOG_CATEGORY_EXTERN(LogUaiBoneCollisionWitness, Log, All);

class USkeletalMesh;
class FJsonObject;
class FSkinWeightVertexBuffer;
namespace UE::UAI::Contract {struct FDiagnostic;}

namespace UE::UAI::AnimationSurface
{
    struct FSkinInfluence { int32 Bone; uint32 Weight; };
    struct FVertexSkin
    {
        TArray<FSkinInfluence, TInlineAllocator<4>> Influences;
        uint32 Sum = 0;
    };
    struct FFace
    {
        FIntVector Vertices;
        int32 Bone;
        int32 RenderTriangle;
        int32 Section;
    };
    // Rest topology and skin are shared by the baked sequence inspector and the live local solver.
    bool ReadSurfaceLOD(USkeletalMesh& Mesh,int32 LODIndex,TArray<FVector3f>& Reference,TArray<FFace>& Faces,
        TArray<FVertexSkin>& Skin,TArray<int32>& Topology,Contract::FDiagnostic& Error,const FSkinWeightVertexBuffer* ObservedWeights=nullptr);
    struct FTriangleWitness {int32 A,B;FVector3d Point;double Measure;bool bCoplanar;bool bContainment=false;};
    // Optional detail for the candidate solver. The existing analysis result stays compact.
    struct FPairFeature
    {
        int32 A=INDEX_NONE,B=INDEX_NONE;
        FVector3d PointA=FVector3d::ZeroVector,PointB=FVector3d::ZeroVector;
        FVector3d End0=FVector3d::ZeroVector,End1=FVector3d::ZeroVector;
        double Measure=0;
        bool Coplanar=false,Contained=false,Touch=false;
    };
    struct FFoldEvidence
    {
        FFoldLine Line{};
        double RawCm=0., AllowedCm=0.;
        TArray<FReferenceFoldInterval> ReferenceIntervals;
        void WriteWitness(FJsonObject& Row,const FReferenceFolds& Index,const FVector& Origin=FVector::ZeroVector) const;
    };
    struct FFoldTotals
    {
        int64 RawPairs=0, AllowedPairs=0;
        double RawCm=0., AllowedCm=0.;
        double ReferenceBuildSeconds=0., ClassificationSeconds=0.;
        TSharedPtr<const FReferenceFolds> Index;
        bool SearchedBeyondFold=false,NearestComplete=true;
        int32 NearestPatchPairs=0;
        double NearestSeconds=0.;
        TOptional<double> OutsideNearestCm;
        FIntPoint NearestFaces{INDEX_NONE,INDEX_NONE};
        FFoldEvidence Accepted, Retained, Partial;
        // The longest single effective segment can differ from Retained's total.
        TSharedPtr<const FFoldEvidence> LongestEffectiveLine;
    };
    struct FPairFeatures
    {
        TArray<FPairFeature> Hits;
        TOptional<FPairFeature> Nearest;
        bool FindNearest=false,SkipSharedVertex=false,ReviewLocal=false;
        // An intersection-only caller still needs the nearest exterior witness
        // if all observed crossing intervals were exempted by the reference.
        bool FindOutsideIfFullyExempt=false;
        int32 ClosestPairs=0,ReusedMaterialBounds=0,PointChordChecks=0,ReusedPaths=0;
        bool NearestComplete=true;
        int32 NearestPatchPairs=0;
        TSharedPtr<const FFoldTotals> Folds;
    };

    enum class EHit : int32 { Crossing, Coplanar };

    struct FGroup
    {
        double Sum = 0;
        int64 Pairs = 0;
        double Largest = 0;
        int32 A = INDEX_NONE, B = INDEX_NONE;
        FVector3d Witness = FVector3d::ZeroVector;
        FBoneScores BonesA, BonesB;
    };

    struct FVolumeSample
    {
        int32 Eligible = 0, DegenerateShells = 0, SeparatedSeams = 0, Refinements = 0, SaturatedFaces = 0;
        int32 CutFaces = 0, FailedCenterFaces = 0, PartitionLimitFaces = 0, PartitionRegions = 0, UnclassifiedRegions = 0;
        int64 SharedVertexOppositeRays = 0;
        double Lower = 0, Upper = 0, UnresolvedArea = 0;
        double OccupiedLower = 0, OccupiedUpper = 0;
        TMap<int32, FBoneScores> BoundaryBones;
        TSet<int32> OccupyingShells;
    };

    struct FSample
    {
        // Sorted dominant bone pair and EHit. Only positive-measure hits form events.
        TMap<FIntVector, FGroup> Groups;
        int64 CandidatePairs = 0, TouchingPairs = 0, DegenerateFaces = 0;
        int32 FirstDegenerate = INDEX_NONE;
        int64 Crossings = 0, CoplanarPairs = 0;
        FFoldTotals Folds;
        TMap<FIntPoint,FFoldTotals> FoldsByBone;
        int32 ReusedSelfLists=0;
        int32 ReusedSelfBlocks=0;
        int32 SharedOpen=0,SharedClears=0;
        double SharedSearchSeconds=0.;
        double FoldSeconds=0.;
        double RefitSeconds = 0, TraversalSeconds = 0;
        int32 ReusedFaceBounds=0,ReusedTreeNodes=0;
        int32 PreparedCoverageFaces = 0;
        double VolumeSeconds = 0;
        FVolumeSample Volume;
        TArray<FLocalPoseEvent> LocalEvents;
        TArray<FTriangleWitness> Witnesses;
        double LocalSeconds=0;
    };

    TArray<int32> SpatialFaceOrder(TConstArrayView<FFace> Faces,const TArray<FVector3f>& Reference,bool TwoRegions=false);
    // Face-local data in the same centered float coordinates used by a surface scan.
    struct FFaceRefit
    {
        static constexpr int32 LeafSize = 8;
        TArray<FBox> Boxes;
        TArray<FVector3d> Normals;
        // Local to a single measured region. Topology is owned by the
        // frozen mesh, these boxes only by the current bounded time slice.
        TConstArrayView<int32> Order;
        TArray<FBox> Nodes;
        double EdgeAllowance=0.;
        int32 PositionCount = 0, DegenerateFaces = 0;
        bool Prepare(TConstArrayView<FFace> Faces, const TArray<FVector3f>& Positions, double Tolerance,
            TFunctionRef<bool()> Cancelled,TConstArrayView<int32> SpatialOrder={});
        // Hard predicates on open skins can certify coverage and store
        // only the leaf hierarchy. Other queries keep full face data.
        TConstArrayView<FFace> OpenFaces;
        bool PrepareOpen(TConstArrayView<FFace> Faces,const TArray<FVector3f>& Positions,double Tolerance,
                         TFunctionRef<bool()> Cancelled,TConstArrayView<int32> SpatialOrder,double EdgeChange);
    };
    struct FSecondRegion
    {
        const FFaceRefit& Faces;
        TConstArrayView<FVector3f> Positions;
        TConstArrayView<FIntPoint> Aliases;
        FVector CenterShift;
        double CenterError;
    };
    // Lives for a single measured block. Source arrays are immutable
    // until the window's pair readers join.
    struct FSelfTime
    {
        const FFaceRefit* Refit=nullptr;
        const TArray<FVector3f>* Positions=nullptr;
        double Tolerance=0.;
        int64 Candidates=0;
        TArray<FIntPoint> Directed;
        bool Ready=false;
    };

    class FSurface
    {
    public:
        FSurface(TArray<FFace>&& InFaces, const TArray<FVector3f>& Reference, TArray<FVertexSkin>&& Skin,
            TArray<int32>&& TopologyVertices,bool bTwoRegions=false,TSharedPtr<const FReferenceFolds> Index={});
        bool Scan(const TArray<FVector3f>& Positions, double ToleranceCm,
            double VolumeErrorCm3, int32 MaxRefinements, TFunctionRef<bool()> Cancelled, FSample& Out,bool bRegionPairsOnly=false,
            FPairFeatures* Features=nullptr, const FFaceRefit* PreparedPrefix=nullptr,const FSecondRegion* PreparedOther=nullptr,
            const FSelfTime* SharedTime=nullptr);
        bool PrepareSelfTimes(FSelfTime (&Times)[4],TFunctionRef<bool()> Cancelled,int64& NodesVisited);
        bool SeparatedOpenRegionBoxes(const TArray<FVector3f>& Positions, double Tolerance,
            const FVector3d& Axis, const FFaceRefit* PreparedPrefix, TFunctionRef<bool()> Cancelled) const;
        bool SeparatedOpenPredicate(const TArray<FVector3f>& Left,const FFaceRefit& A,const FSecondRegion& B,
                                    double Tolerance,TFunctionRef<bool()> Cancelled) const;
        // Strict crossings depend only on both observed triangles. Edge, coplanar and incomplete cases use Scan.
        static double InteriorCrossing(const FVector3f (&Points)[2][3], double Tolerance);
        static FVector3d Barycentric(const FVector3d& A,const FVector3d& B,const FVector3d& C,const FVector3d& P);
        static bool ClosestPair(const FVector3d (&A)[3], const FVector3d (&B)[3], FVector3d& OnA, FVector3d& OnB);
        const FFace& Face(int32 I) const { return Faces[I]; }
        void AddBoneScores(int32 Face, const FVector3d& Bary, double Measure, FBoneScores& Scores) const;
        int32 NumFaces() const { return Faces.Num(); }
        int32 ShellCount = 0, ClosedCount = 0;
        int32 BoundaryShells = 0, NonmanifoldShells = 0, InconsistentShells = 0;
        bool MayFilter(int32 A,int32 B) const
        { return ReferenceFolds && ReferenceFolds->MayExempt(Faces[A].RenderTriangle,Faces[B].RenderTriangle); }
        void SetReferenceFolds(TSharedPtr<const FReferenceFolds> Index)
        {
            if (ReferenceFolds!=Index) MaterialBounds.Reset();
            ReferenceFolds=MoveTemp(Index);
        }

    private:
        friend class FReferenceFolds;
        TSharedPtr<const FReferenceFolds> ReferenceFolds;
        static constexpr int32 FacesPerLeaf = 4;
        static constexpr int32 MaxVolumeCutsPerFace = 128;
        TArray<FFace> Faces;
        TArray<FVertexSkin> Skin;
        TArray<int32> Topology;
        struct FFaceTopology
        {
            FIntVector Vertices;
            uint64 VertexBits;
        };
        TArray<FFaceTopology> RegionTopology;
        TArray<int32> Order, Shell;
        TArray<uint8> RegionMasks;
        TArray<FIntVector> Neighbor;
        TArray<int32> FaceLeaves,Ordinal;
        bool OpenCandidates(const TArray<FVector3f>& P,const FFaceRefit& A,const FSecondRegion& B,
                            double Tol,bool SkipShared,TArray<FIntPoint>* Pairs,TFunctionRef<bool()> Cancelled) const;
        static void OrderPairs(TArray<FIntPoint>& Pairs);
        int32 OpenLeftPrefixFaces = INDEX_NONE, LastOpenPrefixLeaf = 0;
        TArray<FVector3f> RefitPositions;
        TBitArray<> ChangedVertices,ChangedNodes;
        double RefitTolerance=-1.;
        struct FSelfCache
        {
            bool Mirrored=false;
            double Tolerance=-1., Padding=0., Guard=0.;
            TArray<FVector3f> Base;
            TArray<FIntPoint> Pairs;
            // Packets are overwritten from this scan's tolerance-expanded
            // boxes. Adjacency is immutable. Base and Pairs certify exclusions only.
            struct FPacket { double Low[3][4],High[3][4]; };
            TArray<FPacket> Packets;
            TArray<uint64> Adjacent;
            bool TriedEnvelope=false;
        } SelfCache;
        bool CanReuseSelf(const TArray<FVector3f>& P,double Tol,TFunctionRef<bool()> Cancelled) const;
        bool PrepareAdjacency(int32 Half,TFunctionRef<bool()> Cancelled);
        void TestSelf(int32 I,int32 J,const TArray<FVector3f>& Points,const TArray<FBox>& Boxes,
                      const TArray<FVector3d>& Planes,double Tol,int64& Candidates,TArray<FIntPoint>& Directed) const;
        bool SelfCandidates(const TArray<FVector3f>& P,double Tol,TFunctionRef<bool()> Cancelled,
            FSample& Out,TArray<FIntPoint>& Directed,bool Reuse,bool Packets);
        TBitArray<> Closed;
        TArray<int32> ShellRoots;
        int32 LeafBase = 1;
        double ReferenceSurfaceSeconds=0.;
        TArray<FBox> NodeBoxes, FaceBoxes;
        TArray<FVector3d> Normals;
        void BuildShells();
        bool Neighbors(int32 A,int32 B,bool SkipSharedVertex) const;
        struct FMaterialBound
        {
            FIntPoint Faces;
            FVector Rest[2][3];
            EReferenceFold Reason;
        };
        TMap<uint32,FMaterialBound> MaterialBounds;
        FIntPoint NearestHint{INDEX_NONE,INDEX_NONE};
        void ClosestRegions(const TArray<FVector3f>& Positions,FPairFeatures& Features,
            const TMap<FIntPoint,FVector>& Accepted,double Tolerance,TFunctionRef<bool()> Cancelled);
        bool MeasureVolume(const TArray<FVector3f>& Positions, const TBitArray<>& Eligible,
            const TArray<TArray<int32>>& Cuts, double ErrorCm3, int32 MaxRefinements,
            TFunctionRef<bool()> Cancelled, FVolumeSample& Out, FLocalGeometry& Local) const;
        bool LocalFootprints(const TArray<FVector3f>& Positions,const TBitArray<>& Eligible,
            const FLocalGeometry& Geometry,double Tolerance,TFunctionRef<bool()> Cancelled,TArray<FLocalPoseEvent>& Out) const;
    };
}
