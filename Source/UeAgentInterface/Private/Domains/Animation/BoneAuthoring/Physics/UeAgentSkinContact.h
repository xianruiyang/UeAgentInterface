#pragma once
#include "Domains/Animation/Analysis/UeAgentReferenceFolds.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactGeometry.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentSurfaceLayers.h"
#include <atomic>

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Each bone changes at most once per candidate. Don't rebuild a
// quaternion-to-matrix product per visited cell and per skin weight.
struct FSkinMap
{
	FVector X,Y,Z,P,AbsX,AbsY,AbsZ;
	void Set(const FTransform& T)
	{
		X=T.TransformVector(FVector::XAxisVector);
		Y=T.TransformVector(FVector::YAxisVector);
		Z=T.TransformVector(FVector::ZAxisVector);
		AbsX=X.GetAbs(); AbsY=Y.GetAbs(); AbsZ=Z.GetAbs();
		P=T.GetTranslation();
	}
	FVector Point(FVector U) const { return P+U.X*X+U.Y*Y+U.Z*Z; }
	FBox Box(const FBox& B) const
	{
		const FVector C=Point(B.GetCenter()),V=B.GetExtent();
		const FVector H=V.X*AbsX+V.Y*AbsY+V.Z*AbsZ;
		return FBox(C-H,C+H);
	}
};

// Single-sided material coordinates carry all skin weights, including those on
// common ancestors. The nearest-body association only chooses the material.
struct FSkinPatch
{
	Collision::FRegionRef Region;
	TArray<FMaterialTriangle> Source;
	int ApplyCover(const FSurfaceLayers& Layer);
	FVector OnOriginal(int I,FVector B) const {return Source.IsEmpty()?B:Source[I].Point(B);}
	struct FFoldIndex;
	TSharedPtr<FFoldIndex> Folds;
	struct FSpan
	{
		FBox Local{ForceInit};
		int Node=INDEX_NONE;
		double Weight=0.;
	};
	struct FNode
	{
		FBox Begin{ForceInit},Finish{ForceInit};
		int32 Face=INDEX_NONE,Left=INDEX_NONE,Right=INDEX_NONE;
		int32 Offset=0,Count=0;
		uint32 Stamp=0,FromStamp=0,FinishStamp=0;
	};
	struct FFrame
	{
		FQuat Q=FQuat::Identity;
		FVector P=FVector::ZeroVector;
		FVector Center=FVector::ZeroVector,Extent=FVector::ZeroVector;
		double Travel=0.;
		uint64 Sample=0;
	};
	int Pivot=INDEX_NONE;
	TArray<int8> Outward;
	double Handedness=1.;
	FFrame Start,End;
	TArray<FSpan> Spans;
	TArray<int32> Cluster;
	TArray<FTransform> Relative,TrialRelative;
	TArray<FNode> BVH;
	TArray<TArray<FWeightedPoint,TInlineAllocator<4>>> Skin;
	TArray<FVector> Prev,Next;
	TArray<uint32> From,To;
	TConstArrayView<FSkinMap> Prior,Now;
	uint32 Tick=0,VertexTick=0;
	bool Sweep=false;
	void Build();
	void Update(const FScene& Scene,bool Swept,TConstArrayView<FSkinMap> Map,bool Carry);
	const FNode& PublishBounds(FNode& N);
	FORCEINLINE const FNode& Bound(int Id)
	{
		// Node indices are produced by the immutable hierarchy. The fast
		// read must pair with Publish's release even in an ordered sweep.
		checkSlow(BVH.IsValidIndex(Id));
		auto& N=BVH.GetData()[Id];
		if (std::atomic_ref<uint32>(N.Stamp).load(std::memory_order_acquire)==Tick) return N;
		return PublishBounds(N);
	}
	void Position(int Id);
	void Triangle(int Face,double T,FVector (&P)[3]) const;
	void Material(int Face,const FVector& Bary,FMaterialSample& Out) const;
	TSharedPtr<FJsonObject> InspectFold(const FSkinPatch& Other,const FMaterialSample& A,const FMaterialSample& B) const;
};

// Each entry covers a disjoint part of the BVH product. Its expiration is a
// distance budget, not a frame number. Distant branches need no vertex work.
struct FSkinFront
{
	struct FBin
	{
		double Until=0.,WrittenAt=-1.;
		TArray<FIntPoint> Pairs;
	};
	TArray<FBin> Bins;
	// Each bucket holds the earliest certified expiration of its pairs.
	// Only buckets written in a proposal need a return trip on rollback.
	TArray<int32,TInlineAllocator<8>> Occupied;
	double Earliest=DBL_MAX;
	int64 FastReturns=0;
	FVector Offset=FVector::ZeroVector;
	FQuat Rotation=FQuat::Identity;
	double Motion=0.,LeftMotion=0.,OriginTravel=0.,TrialExcursion=0.;
	uint64 SampleA=0,SampleB=0,LeftA=0,LeftB=0;
	int Count=0,RebuildAt=0;
	int64 Restarts=0,Expired=0;
	int Begin(const FSkinPatch& A,const FSkinPatch& B,TArray<FIntPoint>& Pending,bool Sweep,double Band);
	int BeginRigid(const FTransform& First,const FTransform& Last,const FSkinPatch& B,
		TArray<FIntPoint>& Pending,bool Sweep,double Band,double Arc,uint64 Epoch,bool Invariant);
	void Retain(FIntPoint Pair,double Lower);
private:
	void Advance(const FSkinPatch::FFrame& A,const FSkinPatch::FFrame& B,bool Trial);
	int Restore(TArray<FIntPoint>& Pending,double Band,bool InspectAll,int Root);
	FVector Scale=FVector::ZeroVector;
};

// One cache and one result per ordered proxy pair. Different jobs
// never modify the same front, contact history or fold proof.
struct FSkinPair
{
	int64 PlaneTriangles=0,NewCorners=0,CubicClear=0,CubicHit=0,CubicOther=0,Whole=0;
	int64 ConvexClear=0,RigidLeaves=0,ExactQueries=0;
	double FoldSeconds=0.,JobSeconds=0.;
	int64 ArcProbes=0,CurvePairs=0,Resumed=0,ContinuousCuts=0;
	int64 RigidCommon=0,RelativePlanes=0;
	int64 CachedNodes=0,LocalEvaluations=0,LongArcs=0,PeakArcProbes=0;
	int64 Transfers=0,PartitionTransfers=0,Rotating=0,PriorFeatures=0,Pruned=0,NormalPairs=0,MissingNormals=0,TerminalBands=0,Retained=0,Visited=0,Tested=0,Folded=0,Shared=0,Partial=0;
	int64 ReusedRoutes=0,RouteBounds=0,LastCost[2]={};
	int64 FoldSearches=0,FoldSensitive=0,FoldIntervals=0;
	uint64 LeftTime=0;
	// Only ordered face pairs that survive broad phase allocate this tiny table.
	// Epoch identifies the frozen start of the candidate, not the time of impact.
	struct FStartPoint { uint64 Epoch=0; int32 A=INDEX_NONE,B=INDEX_NONE; FTouchPoint Point; };
	TArray<FStartPoint> StartPoints;
	int64 StartHits=0;
	FString Reason;
	// Immutable for this ordered pair and its skin topology. An empty
	// optional means the common chart has not yet been queried.
	TOptional<int32> CommonChart;
	FSkinFront Cut;
	TSet<FIntPoint> Active;
	TSet<FIntPoint> CoveredEdges;
	TMap<int32,FVector> Expansion;
	int64 Emerging=0,Expanded=0;
	double Arrival=DBL_MAX;
	int64 EdgeTransfers=0;
	int64 StableCharts=0,ClosedCharts=0;
	double QuadratureNs=0.;
	TArray<FTouch> Witnesses,Adjacent;
	TOptional<FTouch> Nearest;
	void Run(const FScene& S,const FContactGeometry& G,TArrayView<FSkinPatch> Patches,int I,int J,FCrossing* Crossing,uint64 Epoch);
private:
	friend class FContactGeometry;
	struct FMaterialDomain
	{
		int8 State=0;
		TUniquePtr<AnimationSurface::FReferenceFolds::FNearestPaths> Paths;
	};
	TMap<FIntPoint,FMaterialDomain> Coverage;
	TArray<FIntPoint> Stack,Leaves;
	bool KeepMaterial(const FSkinPatch& L,const FSkinPatch& R,int F,int T,
		const FVector (&A)[3],const FVector (&B)[3],const FVector& P,const FVector& Q,TArray<FVector,TInlineAllocator<4>>& Crossings,bool& WholePair,double* Segment=nullptr,bool NeedContour=false);
};

class FMeshContacts
{
public:
	TArray<FSkinPatch> Patches;
	int32 Faces=0,Mixed=0,Unassigned=0,Absent=0,NoReference=0,MaterialScales=0;
	int32 VisibleFaces=0,RemovedFaces=0;
	int64 Comparable=0,KeptSeparate=0;
	double MergedCM2=0.,SharedCM2=0.;
	TMap<FIntPoint,TUniquePtr<FSkinPair>> Queries;
	void Bind(const FScene& Scene,int Site,TSharedPtr<const Collision::FMeshLOD> Mesh,
		TSharedPtr<const AnimationSurface::FReferenceFoldShapes> Shapes,FContactGeometry& G,const FSurfaceLayers* Layers=nullptr);
	void Update(const FScene& Scene,bool Swept,TConstArrayView<FTransform> First);
	void Narrow(const FScene& S,FContactGeometry& G,int I,int J,FCrossing* Crossing);
	void Queue(int I,int J,int RigidBefore=0);
	void Collect(const FScene& Scene,FContactGeometry& G);
	void Sweeps(const FScene& Scene,FContactGeometry& G,FCrossing& Earliest);
	void Describe(FJsonObject& O) const;
private:
	TArray<FSkinMap> AtStart,AtEnd;
	bool HasEnd=false;
	int64 Carried=0;
	struct FSweep
	{
		FSkinPair* Query;
		int A,B,RigidBefore;
		FCrossing Candidate;
		double Span=0.;
	};
	TArray<FSweep> Work;
	TArray<int32> Schedule;
	TArray<FTouch> Rigid;
	void Dispatch(const FScene& Scene,const FContactGeometry& G,const FCrossing* Limit);
	FSkinPair& Query(int I,int J);
	uint64 Epoch=0;
	int64 Dispatches=0,Jobs=0,StaticDispatches=0;
	double SweepWork=0.,StaticWork=0.,SetupTime=0.,Critical=0.;
};

// Convex support and scaling share the rigid narrow phase, with one face supplied
// in world space. No extra proxy carries load when the mesh supplies the contact.
double FaceAdvance(const FScene& S,const FProxy& Rigid,const FTransform& First,const FTransform& From,const FTransform& To,
	const FVector (&A)[3],const FVector (&B)[3],FVector N,double Remaining);
FTouchPoint FaceContact(const FScene& Scene,const FProxy& Rigid,const FTransform& World,const FVector (&Triangle)[3]);
double SupportDistance(const FScene& S,const FProxy& P,const FTransform& World,FVector X,FVector N);
}
