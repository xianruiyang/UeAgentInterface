#pragma once
#include "Engine/EngineTypes.h"
#include "Domains/Animation/Analysis/UeAgentAnimatedSurfaceGeometry.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentBoneConstraints.h"

class UPrimitiveComponent;
class USkeletalMesh;
class USkeletalMeshComponent;
class UBodySetup;
namespace UE::UAI::BoneAuthoring::Input
{
struct FFrozenBinding;
struct FFrozenPose;
} // namespace UE::UAI::BoneAuthoring::Input
namespace UE::UAI::BoneAuthoring::Collision
{
using Input::FRational;
enum class EFeature : uint8
{
	Nearest,
	Touch,
	Crossing,
	Coplanar,
	Containment
};
const TCHAR* FeatureName(EFeature Kind);
enum class ESurface : uint8
{
	Skin,
	RigidTriangles,
	Sphere,
	Capsule
};
struct FSurfaceId
{
	FString Instance, Asset, Shape;
	FName Region, BodyBone;
	int Lod = INDEX_NONE, PreviewLod = INDEX_NONE;
	bool operator==(const FSurfaceId &X) const
	{
		return Instance == X.Instance && Asset == X.Asset && Shape == X.Shape && Region == X.Region &&
		       BodyBone == X.BodyBone && Lod == X.Lod;
	}
};
struct FContactGap
{
	FSurfaceId Side[2];
	double GapCm = 0., ErrorCm = 0.;
};
struct FAnchor
{
	FName Bone;
	FVector Local = FVector::ZeroVector;
	double Weight = 0.;
};
struct FVertex
{
	FVector Reference = FVector::ZeroVector;
	int Id = INDEX_NONE, Weld = INDEX_NONE;
	uint32 SkinSum = 1;
	TArray<FAnchor, TInlineAllocator<4>> Anchors;
};
struct FRegion
{
	FSurfaceId Id;
	ESurface Kind = ESurface::Skin;
	TArray<FVertex> Vertices;
	TArray<AnimationSurface::FFace> Faces;
	TArray<int32> SpatialOrder;
	TSharedPtr<const AnimationSurface::FReferenceFolds> ReferenceFolds;
	TMap<FName, TArray<int>> VerticesByBone;
	TMap<FName, double> RadiusByBone;
	// Native sphere/capsule dimensions before BodySetup's actual shape scaling.
	FTransform Element = FTransform::Identity;
	double Radius = 0., Length = 0.;
	FVector BoxSize = FVector::ZeroVector;
	bool ExplicitDisabledContact = false, ClosedSolid = false;
};
using FRegionRef = TSharedPtr<const FRegion>;
struct FMeshLOD
{
	static TSharedPtr<const FMeshLOD> ReadDefault(USkeletalMesh& Mesh, int Lod, FString& Why);
    static TSharedPtr<const FMeshLOD> ReadObserved(const USkeletalMeshComponent& Component,int Lod,FString& Why,
        const USkeletalMeshComponent* BindSettings=nullptr);
	// Call at the actual external observation time, or when freezing candidate deformation inputs.
	static bool CheckComponent(const USkeletalMeshComponent &Component, int Lod, FString &Why);
	FString Asset, RenderVersion;
	int Lod = INDEX_NONE;
	TArray<FVector3f> Reference;
	TArray<AnimationSurface::FFace> Faces;
	TArray<AnimationSurface::FVertexSkin> Skin;
	TArray<int> Topology, Parents;
	// The imported smooth normals identify the outward side independently
	// of index-buffer winding. A value of zero means there was no witness.
	TArray<int8> Outward;
	int8 Orientation(FIntVector V, const FVector& Smooth) const;
	TArray<FName> Names;
	TArray<FMatrix44f> InverseBind;
	TArray<FVector> Origins;
	// Queries and collision regions must track the same material point.
	FAnchor Anchor(int Vertex, const AnimationSurface::FSkinInfluence& W) const
	{
		const FVector Local(FVector3f(InverseBind[W.Bone].TransformPosition(Reference[Vertex])));
		return {Names[W.Bone], Local, double(W.Weight) / Skin[Vertex].Sum};
	}
	FRegionRef Select(FSurfaceId Id, TConstArrayView<int> FaceIndices,
	                  TSharedPtr<const AnimationSurface::FReferenceFolds> ReferenceFolds={}) const;
	// Rule is the compiled hand_intersection declaration. Regions follow its hand, digits, thumb order.
	bool Hand(const FCompiledSkeletonDefinition &Tree, const FGeometryConstraint &Rule, const FString &Instance,
	          int PreviewLod, TArray<FRegionRef> &Out, FString &Why) const;
};
struct FNativeSurfaces
{
	TArray<FRegionRef> Shapes;
	TArray<FString> Uncovered;
};
// Capture the selected native component only; collision-disabled geometry is available to an explicit contact.
FNativeSurfaces ReadObstacle(UPrimitiveComponent &Component, bool ExplicitContact,
                             ECollisionChannel MoverChannel = ECC_Pawn);
struct FRegionPose
{
	// Optional immutable lookup for dense updates of one selected skin.
	// Contains no pose data and is shared between independent readers.
	struct FSkinLayout
	{
		const FRegion* Source=nullptr;
		TArray<FName> Names;
		TArray<int32> Slots;
		explicit FSkinLayout(const FRegion& Bound);
	};
	FRegionRef Region;
	TArray<FVector> Points;
	TMap<FName, FTransform> Bones;
	FTransform Component = FTransform::Identity;
	FBox Bounds{ForceInit};
	FVector Ends[2] = {FVector::ZeroVector, FVector::ZeroVector};
	double Radius = 0.;
	uint64 Revision = 0;
	int UpdatedVertices = 0;
	static uint64 NextRevision();
	template <typename TRead>
	static FVector SkinPoint(const FVertex& V,const FTransform& World,TRead&& ReadBone)
	{
		FVector CS=FVector::ZeroVector;
		for (const auto& A : V.Anchors)
			CS+=ReadBone(A.Bone).TransformPosition(A.Local)*A.Weight;
		return World.TransformPosition(CS);
	}
	bool Skin(FRegionRef Surface, const FTransform &World, TFunctionRef<bool(FName, FTransform &)> ComponentBone,
	          FString &Why,const FSkinLayout* Layout=nullptr);
	bool Candidate(FRegionRef Surface, const FCompiledSkeletonDefinition &Tree, FRuleCandidate &Q,
	               const FTransform &World, AssetEdit::FIssue &Issue, FString &Why);
	bool Frozen(FRegionRef Surface, const Input::FFrozenBinding &Binding, const Input::FFrozenPose &Pose, FString &Why);
	bool Rigid(FRegionRef Surface, const FTransform &World, FString &Why);
	bool ObserveObstacle(FRegionRef Surface, UPrimitiveComponent &Observed, FString &Why);
};
double ClosestRoundAxisToTriangle(const FRegionPose& Round, const FVector (&Triangle)[3],
                                  FVector& OnAxis, FVector& OnTriangle);
struct FSurfacePoint
{
	int Triangle = INDEX_NONE, Section = INDEX_NONE;
	int LocalFace = INDEX_NONE;
	FIntVector Vertices = FIntVector(INDEX_NONE);
	FVector Barycentric = FVector::ZeroVector, World = FVector::ZeroVector;
	TArray<FAnchor, TInlineAllocator<4>> Anchors;
};
struct FWitness
{
	EFeature Kind = EFeature::Nearest;
	FSurfacePoint Point[2];
	FVector Line[2] = {FVector::ZeroVector, FVector::ZeroVector};
	TOptional<FVector> SeparationNormal;
	TOptional<double> SignedGap;
	double Measure = 0.;
	bool Allowed = false;
};
// A footprint is bound to both real surfaces and selected features. Penetration requires an actual
// approved baseline on the same features; tangent allowance alone never exempts a crossing.
struct FContactFootprint
{
	FSurfaceId Id[2];
	TSet<int> Triangles[2];
	FVector Anchor = FVector::ZeroVector;
	double Radius = 0.;
	TOptional<EFeature> AcceptedKind;
	double AcceptedMeasure = 0.;
	bool SupportPlane = false;
	bool Allows(const FWitness &W, const FSurfaceId &A, const FSurfaceId &B) const;
};
struct FLocalReview
{
	AnimationSurface::ELocalPriority Priority = AnimationSurface::ELocalPriority::Unresolved;
	bool Measured = false;
	double LowerPercent[2] = {}, UpperPercent[2] = {}, VolumeUpperPercent[2] = {-1., -1.};
};
struct FPairSample
{
	FRational At;
	FSurfaceId Id[2];
	FBox Bounds[2] = {FBox(ForceInit), FBox(ForceInit)};
	TArray<FWitness> Witnesses;
	TArray<FLocalReview> LocalReview;
	TSharedPtr<const AnimationSurface::FFoldTotals> Folds;
	TOptional<double> DistanceLower;
	double ErrorCm = 0.;
	bool Complete = true, OutsideKnown = true;
	// A scheduling hint only. The next pose still needs an actual pair measurement.
	FIntPoint SingularFace{INDEX_NONE,INDEX_NONE};
	FString Coverage;
	bool Hit() const;
};
struct FPairCosts
{
	int Builds = 0, Refits = 0, Reuses = 0;
	int64 TestedPairs = 0, ClosestPairs = 0;
	int64 NearestPatches=0, ReusedPaths=0, IncompleteNearest=0;
	int Scans = 0, ExactScanReuses = 0, BoxClears = 0;
	int HandPlaneTests = 0, HandPlaneClears = 0;
	int64 Earlier = 0, HistoryBytes = 0;
	int64 PreparedFacesUsed = 0;
	int64 PreparedCoverageFaces = 0;
	int64 SharedOpen=0,SharedClears=0;
	double SharedSearchSeconds=0.;
	double BuildSeconds = 0., RefitSeconds = 0., HandPlaneSeconds = 0.;
	double NarrowSeconds=0., NearestSeconds=0., ClassifySeconds=0.;
	int64 ReusedSelfLists=0, ReusedSelfBlocks=0, ReusedMaterialBounds=0, PointChordChecks=0, SelfTests=0, OpenTests=0, ExteriorQueries=0;
	int64 ReusedFaceBounds=0,ReusedTreeNodes=0;
};
struct FPreparedHandRegion
{
	const FRegion* Source=nullptr;
	TArray<FVector3f> Positions;
	AnimationSurface::FFaceRefit Faces;
	uint64 Revision = 0;
	double Tolerance = 0., CenterError = 0.;
	bool Prepare(const FRegionPose& Pose, double Tol, TFunctionRef<bool()> Cancelled,double EdgeChange=0.);
};

class FScanMemo;
class FSurfacePair
{
  public:
	explicit FSurfacePair(bool SkipSharedVertices = false, bool ReviewLocalCrossings = false, bool QueryFoldExterior = false)
	    : SkipShared(SkipSharedVertices), Review(ReviewLocalCrossings), FoldExterior(QueryFoldExterior)
	{
	}
	// Nearest is optional. Same-candidate feature data can be reused with a different allowed footprint.
	bool Sample(const FRegionPose &A, const FRegionPose &B, FRational At, double GeometryTolerance, bool Nearest,
	            TConstArrayView<FContactFootprint> Contacts, FPairSample &Out, FString &Why,
	            const FPreparedHandRegion* PreparedLeft = nullptr);
	// The raw measurement is valid until this same pair is sampled again. No allowed footprint is applied.
	const FPairSample* Measure(const FRegionPose& A, const FRegionPose& B, FRational At, double GeometryTolerance,
	                          bool Nearest, FString& Why, TFunctionRef<bool()> Cancelled,
	                          const FPreparedHandRegion* PreparedLeft = nullptr, const FVector* HandPlane = nullptr,
	                          const FPreparedHandRegion* PreparedRight = nullptr,
	                          const AnimationSurface::FSelfTime* SharedTime = nullptr);
	AnimationSurface::FSurface* SharedSelf(const FRegionPose& Pose);
	bool CanBatchIntersection(const FRegionPose& A, const FRegionPose& B, double Tolerance) const;
	// Only the hard predicate may use an empty-pair certificate. It is
	// not a distance, a contact measurement or a reusable pair sample.
	bool ClearHandPair(const FRegionPose& A,const FRegionPose& B,double Tol,
	                   const FPreparedHandRegion& Left,const FPreparedHandRegion& Right,
	                   TFunctionRef<bool()> Cancelled) const;
	bool CanStageIntersection() const;
	int64 WindowLaneBytes() const;
	bool HasCrossingHint() const { return PriorFaces.X != INDEX_NONE; }
	void RememberCrossing(double Threshold);
	bool ProvesCrossing(const FRegionPose& A,const FRegionPose& B,double Tolerance,double AcceptedGap,bool& SameVertices) const;
	FPairCosts Costs;
	TSharedPtr<FScanMemo> Memo;
	FIntPoint MemoPair{INDEX_NONE,INDEX_NONE};
	bool UseMemo=false;
	bool CacheHandScans = false;
	int HandReaders = 1;

  private:
	bool Build(const FRegion &A, const FRegion &B, FString &Why, TFunctionRef<bool()> Cancelled);
	struct FHandScan
	{
		uint64 Hash;
		double Tolerance;
		TArray<FVector3f> Vertices;
		AnimationSurface::FPairFeatures Features;
		SIZE_T Bytes() const { return Vertices.GetAllocatedSize()+Features.Hits.GetAllocatedSize()+sizeof(FHandScan); }
	};
	TArray<FHandScan> HandScans;
	SIZE_T HandScanBytes = 0;
	FRegionRef Source[2];
	TArray<FIntPoint> VertexMap;
	TArray<FIntPoint> RightAliases;
	bool LeftVerticesInOrder = false;
	TArray<int> FaceMap;
	FIntPoint PriorFaces{INDEX_NONE,INDEX_NONE};
	FVector3f PriorTriangle[2][3];
	double PriorCrossing=0., PriorTolerance=-1.;
	// A speculative preservation read copies its mutable refit tree with the pair and commits both together.
	TOptional<AnimationSurface::FSurface> Geometry;

	uint64 Revision[2] = {0, 0};
	bool AskedNearest = false, SkipShared = false, Review = false, FoldExterior = false;
	double LastTolerance = -1.;
	FPairSample Cached;
	// The scan consumes these recentered float positions. World witnesses are rebuilt from the current double pose.
	TArray<FVector3f> ScanVertices;
	AnimationSurface::FPairFeatures ScanFeatures;
	TArray<FLocalReview> ScanLocalReview;
	double ScanTolerance = -1.;
	bool ScanMissing = false;
	// A rejected trial commonly returns to its preceding pose. Retain this pair's immediately displaced scan.
	struct FPreviousScan
	{
		TArray<FVector3f> Vertices;
		AnimationSurface::FPairFeatures Features;
		TArray<FLocalReview> LocalReview;
		double Tolerance=-1.;
		bool Missing=false;
	} Previous;
};
struct FHandResult
{
	bool Exceeded = false;
	int Count = 0;
	double LongestCm = 0.;
};
struct FHandReading : FHandResult
{
	bool Complete=false;
	FString Detail;
	double CrossingScore=0.;
};
struct FHandWitness
{
	int32 Id=INDEX_NONE;
	FHandReading Answer;
};
FHandResult HandPredicate(const FGeometryConstraint &Rule, TConstArrayView<FPairSample> Pairs);
} // namespace UE::UAI::BoneAuthoring::Collision
