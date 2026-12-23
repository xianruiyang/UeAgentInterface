#pragma once
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneGoalSystem.h"
namespace UE::UAI::BoneAuthoring::Collision
{
// One binding, immutable compiled definition and LOD. A focus limits the observed pair set;
// the avoidance survey always evaluates the complete declared hand.
class FHandSurface
{
  public:
	~FHandSurface();
	bool Prepare(TSharedPtr<const FMeshLOD> LOD, const FConstraintProgram &Program, int GeometryIndex, FString Instance,
	             int PreviewLOD, FString &Why);
	bool Observe(FRuleCandidate &Q, const FTransform &Component, FRational At, FName Focus, TArray<FPairSample> &Out,
	             FHandResult &Result, FString &Why);
	FHandReading Survey(int Index, const FGeometryConstraint &Rule, Solve::FGoalPose &Q,
	                                        const FTransform &Component, FRational At, bool ProbeInputs, bool Upgrade=false,
	                                        bool ProtectInitial=false);
	FPairCosts Costs() const;
	// Immutable region topology is shared. A lane owns only the skin,
	// refits, measurements and an apportioned predicate history.
	int64 ReaderBytes() const;
	TUniquePtr<FHandSurface> NewReader(int Width);
	int64 VertexUpdates = 0;
	TArray<FRegionPose> Poses;

  private:
	bool Skin(FRuleCandidate& Pose, const FTransform& World, FString& Why,bool UseLayout=false);
	struct FContribution
	{
		FIntPoint Sides;
		TUniquePtr<FSurfacePair> State;
		FSurfacePair& Pair();
		uint64 Revision[2] = {};
		FHandResult Result;
		FString Coverage;
		bool Complete = false;
		int Lanes = 1;
	};
	TArray<FContribution> Contributions;
	TArray<FPreparedHandRegion> PreparedRegions;
	int64 PreparedFaces = 0, OpenCoverageFaces=0, CertifiedClears=0, UncertainPairs=0;
	double PrepareSeconds = 0., PlaneSelectionSeconds = 0., SkinSeconds=0., ClearWorkSeconds=0.;
	TArray<uint64> AnswerRevisions;
	TOptional<FHandReading> LastAnswer;
	struct FRememberedHand
	{
		uint64 Serial;
		FRational Time;
		TArray<double> Transforms;
		FHandReading Answer;
	};
	struct FInfluenceFrame { int32 Region, Bone; FName Name; };
	TArray<FInfluenceFrame> InfluenceFrames;
	TArray<double> CurrentKey;
	TMultiMap<uint64, FRememberedHand> EarlierAnswers;
	struct FExpiry { uint64 Hash; int64 Bytes; };
	TArray<FExpiry> AnswerOrder;
	int32 FirstAnswer=0;
	uint64 RetiredAnswers=0;
	int64 EarlierBytes = 0;
	int64 Calls = 0, SameHand = 0, SamePair = 0;
	int64 Batches = 0, BatchedPairs = 0, BeforeSkinHits = 0;
	TOptional<FRational> UpgradeTime;
	int64 UpgradeCalls=0, UpgradeHits=0, UpgradeRuns=0, UpgradeRunHits=0, TailReplacements=0;
	const FConstraintProgram *Program = nullptr;
	int RuleId = INDEX_NONE;
	int Readers=1;
	TArray<FRegionRef> Regions;
	TArray<TSharedPtr<const FRegionPose::FSkinLayout>> Layouts;
};
} // namespace UE::UAI::BoneAuthoring::Collision
