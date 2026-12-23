#pragma once
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionRecovery.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentHandSurface.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionInterval.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentVelocityTime.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"

class UPrimitiveComponent;
struct FSkelMeshRefPoseOverride;
namespace UE::UAI::BoneAuthoring::Collision
{
struct FBodySample
{
	FRegionRef Region;
	FTransform World;
	FString Alias;
};
struct FHandObservation
{
	FName Hand;
	int32 Lod=0, ThresholdCount=0, Measured=0, Missing=0, Exceeded=0, PeakCount=0;
	double SingleCm=0., EachCm=0., LongestCm=0.;
	FRational PeakTime;
};
struct FGeometryReadback
{
	FRational At;
	FRegionRef Side[2];
	bool Skinned[2] = {};
	FTransform World[2];
	TArray<FContactFootprint> Contacts;
	double Candidate = 0., Native = 0.;
	bool CandidateMeasured = false;
	bool Measured = false;
	FString Issue;
	TOptional<FRational> NativeAt;
	bool Left=false;
	double MaxSegmentCm=0., MaxCoplanarCm2=0., MaxNegativeGapCm=0.;
	bool Contained=false;
};
struct FSceneFrame
{
	uint64 Revision = 0;
	TArray<FBodySample> Dynamic;
	TMap<TPair<FString, int>, FString> MissingMesh;
	TMap<FString, FBox> RoleBounds;
	TArray<FString> Missing;
};
class FSceneObservation
{
  public:
	void Capture(FRational At, const FString &Alias, UObject &Selected, const Input::FFrozenPose &Pose,
	             UPrimitiveComponent *Original, TConstArrayView<int> MeshLods, bool SurveyWorld,
	             bool ObserveBody, bool ExplicitContact, bool NeedFolds=false);
	uint64 CaptureRevision = 0;
	TMap<FRational, FSceneFrame> Times;
	TMap<TPair<FString, int>, TSharedPtr<const FMeshLOD>> Meshes;
    TMap<TPair<FString,int>,TSharedPtr<const AnimationSurface::FReferenceFoldShapes>> FoldShapes;
    TMap<TPair<FString,int>,TWeakObjectPtr<UPhysicsAsset>> PhysicsSources;
    TMap<TPair<FString,int>,TSharedPtr<FSkelMeshRefPoseOverride>> RefPoseSources;
	TMap<FString, int> PreviewLods;
	TMap<FString, FBox> Surveyed;
	TArray<FBodySample> Static;
	TArray<FString> Missing;
	TMap<FString, int> QueriesByBinding;
	TMap<FString, double> PrepareByBinding;

  private:
	TMap<TWeakObjectPtr<UPrimitiveComponent>, FNativeSurfaces> Bodies;
	TSet<FRegionRef> SeenStatic;
	TMap<FString, TArray<FString>> SurveyMissing;
	TMap<TPair<FString, int>, const FSkinWeightVertexBuffer *> WeightSources;
};
int NormalRows(Solve::Hard::FPlan &Plan, Solve::FGoalPose &Pose, const Solve::Velocity::FDriving &Drive,
               FRational Neighbor, const FSceneObservation &Scene, TConstArrayView<FObservedPair> Pairs,
               Solve::Velocity::FObservation &Obs, TArray<FString> &Issues, AssetEdit::FIssue &Error);
void IncomingMotion(TArray<FObservedPair> &Pairs, const FCompiledSkeletonDefinition &Tree,
                    const FSceneObservation &Scene, FRational At, FRational Before, const FTransform &PreviousComponent,
                    const TMap<int, FTransform> &PreviousWorld);
struct FPatch
{
	FName Bone;
	TArray<int> Faces;
	TMap<FName, FBox> LocalBoxes;
	FRegionRef Shape;
	FRegionPose Pose;
	FBox Bounds = FBox(ForceInit);
	TMap<FName, FTransform> BoundBones;
	FTransform BoundComponent = FTransform::Identity;
};
struct FPreservationProbe
{
	explicit FPreservationProbe(TConstArrayView<FObservedPair> InAccepted);
	TConstArrayView<FObservedPair> Accepted;
	TMap<FIntPoint, int32> AcceptedOrder;
	int32 Batches = 0, Staged = 0, Consumed = 0;
	FIntPoint First{INDEX_NONE, INDEX_NONE};
	FIntPoint Rejected{INDEX_NONE, INDEX_NONE};
};

// A proposal can revisit a focused list of internal entries. External
// geometry is still checked at its actual time after the proposal changes.
struct FEntryProbe
{
	const TSet<FIntPoint>& Prior;
	bool Focused=false;
	TMap<FIntPoint,FVector> PlaneNormals;
};
// Raw internal pair reads from exactly this observation, before footprints
// and playback. Owned by one call to the window reader, never by the scene.
struct FWindowSelection
{
	TArray<FObservedPair> Pairs;
	int Reused=0, Incomplete=0;
};
struct FWindowObservation
{
	FRuleCandidate* Pose;
	FTransform World;
	FRational At;
	bool Left;
	TArray<FObservedPair>* Pairs;
	TArray<FGeometryReadback>* Playback;
	TFunction<void(TArray<FObservedPair>&)> Consume;
	FWindowSelection* Earlier=nullptr;
};
struct FWindowSlice;
struct FCharacterScene
{
	void Prepare(const FSceneObservation &Scene, const FConstraintProgram &In, const FString &Alias, bool Automatic,
	             FString &Coverage);
	FHandReading ObserveHand(const FSceneObservation& Scene,int Index,Solve::FGoalPose& Pose,
	                                        const FTransform& Component,FRational At);
	static constexpr int64 ReaderScratch=64ll<<20;
	int64 HandReaderBytes() const;
	int PrepareHandReaders(const FSceneObservation& Scene,TConstArrayView<int> Rules,int Requested,
	                       TArray<TUniquePtr<FCharacterScene>>& Extra,int64 Scratch=ReaderScratch);
	void Seed(const Input::FFrozenBinding &Binding, const Input::FFrozenPose &Base, TConstArrayView<int> Drivers,
	          const FTransform &ComponentWorld, FRational At, Solve::FInfluenceInputs &Influence);
	bool Observe(FRuleCandidate &Pose, const FTransform &World, FRational At, const FSceneObservation &Scene,
	             TConstArrayView<Solve::Hard::FContact> Contacts, TArray<FObservedPair> &Out, AssetEdit::FIssue &Issue,
	             TArray<FGeometryReadback> *Playback = nullptr, TConstArrayView<FIntPoint> Selected = {},
	             FPreservationProbe *Preservation = nullptr, FRejectMeasured* RejectSelected = nullptr,
	             TConstArrayView<int> NearestDrivers = {}, bool SelectedNearest = false, double RequestedGapCm = 0.,
	             bool LeftLimit=false, FEntryProbe* Entries=nullptr,FWindowSlice* Slice=nullptr,
	             FWindowSelection* Selection=nullptr);
	bool ObserveWindow(TConstArrayView<FWindowObservation> Samples,const FSceneObservation& Scene,
	                   TConstArrayView<Solve::Hard::FContact> Contacts,double GapCm,AssetEdit::FIssue& Issue,
	                   const bool* Dominated=nullptr);
	// A positive result proves that the ordinary full observation would
	// report missing coverage. A negative result says nothing about safety.
	bool SurveyMiss(FRuleCandidate& Pose,const FTransform& World,FRational At,
	                const FSceneObservation& Scene,FString& Reason) const;
	void CopyObservationInputs(FCharacterScene& Out);
	int SkinPatch(FName Bone, FBox& LocalBounds) const;
	void IncludeChanges(FRational At, const Solve::Hard::FPlan &Plan, TConstArrayView<FJointCoordinates> Previous,
	                    const Solve::FGoalPose &Pose);
	// Both registries only grow for this character observation. Equality within one Seal window preserves membership.
	FIntPoint ObservationScope(FRational At) const
	{
		const auto* Active=ActivePatches.Find(At);
		return {Active ? Active->Num() : 0, Pairs.Num()};
	}
	int64 VertexUpdates = 0;
	int PairQueries = 0, TriangleScans = 0, ExactScanReuses = 0, FocusedReads = 0;
	int32 FullReads = 0;
	int32 PairBuilds=0;
	double PairBuildSeconds=0.;
	double RefitSeconds=0., NarrowSeconds=0., NearestSeconds=0., ClassifySeconds=0.;
	int64 TestedPairs=0, ReusedSelfLists=0, ReusedSelfBlocks=0, ReusedMaterialBounds=0, PointChordChecks=0, NearestTests=0, SelfTests=0, OpenTests=0, ExteriorQueries=0;
	struct FIntersectionBatches
	{
		int32 Count = 0, Pairs = 0, ColdBuilds = 0;
		double ColdBatchSeconds = 0.;
		int32 TimeBlocks=0, TimeSamples=0, MaxSamples=0, OrderedReads=0;
		double SkinSeconds=0., PrefixSeconds=0., ScanSeconds=0., CollectSeconds=0.;
		int64 TimeTrees=0,TimeTreeFallbacks=0,TimeTreeNodes=0,TimeTreeCandidates=0,TimeTreeBytes=0;
		double TimeTreeSeconds=0.,TimeTreeWork=0.;
		int32 Forked=0, MaxLanes=0;
		int64 PeakLaneBytes=0;
		double RunSeconds=0., TailSeconds=0., Slowest=0., SlowestRefit=0., SlowestNarrow=0., SlowestNearest=0.;
		int64 NearestPatches=0, ReusedPaths=0, IncompleteNearest=0;
		int64 SlowPatches=0, SlowPaths=0, SlowIncomplete=0;
		FIntPoint SlowestPair{INDEX_NONE,INDEX_NONE};
	};
	FIntersectionBatches ControlBatches, WindowBatches;
	FIntersectionBatches* BatchIntersections = nullptr;
	bool ProbeHandInputs = false;
	bool UpgradingHandPage = false;
	bool ProtectInitialHands = false;
	int64 ReusedFaceBounds=0,ReusedTreeNodes=0;
	int64 SharedOpen=0,SharedClears=0;
	double SharedSearchSeconds=0.;
	TSharedPtr<FScanMemo> Memo;
	int RejectedTrials = 0, RejectedOnFirst = 0;
	int FocusedEarly = 0, FocusedFirst = 0;
	double PrepareMs = 0.;
	int HandSurfaceEvaluations = 0;
	double* TraceProbeHandSeconds = nullptr;

  private:
	void PrepareHand(const FSceneObservation& Scene,int Index);
	void CountMeasures(const FPairCosts& After,const FPairCosts& Before);
	FRegionRef Shape(FPatch& Patch);
	void PreparePatches(const FConstraintProgram &In);
	TSharedPtr<const FMeshLOD> LOD;
    TSharedPtr<const AnimationSurface::FReferenceFolds> ReferenceFolds;
	const FConstraintProgram *Program = nullptr;
	FString Owner;
	int PreviewLod = INDEX_NONE;
	TArray<FPatch> Patches;
	TMap<int, TArray<int>> MaterialByAncestor;
	TMap<FRational, TSet<int>> ActivePatches;
	struct FSeed
	{
		TArray<int> Drivers;
		TArray<TArray<int>> Links;
	};
	TMap<FRational, FSeed> Seeds;
	TMap<int, TUniquePtr<FHandSurface>> Hands;
	TMap<int, FString> MissingRules;
	TMap<FIntPoint, TUniquePtr<FSurfacePair>> Pairs;
	bool PreparedFoldPairs = false;
	TMap<FRegionRef, int> ObstacleKeys;
	TMap<FRegionRef, FRegionPose> Obstacles;
};
} // namespace UE::UAI::BoneAuthoring::Collision
