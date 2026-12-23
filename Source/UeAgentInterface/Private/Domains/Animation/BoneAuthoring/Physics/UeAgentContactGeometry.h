#pragma once

#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSkinMotion.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentPairClock.h"

class FJsonObject;
namespace UE::UAI::AnimationSurface { class FReferenceFoldShapes; }
namespace UE::UAI::BoneAuthoring::Collision { struct FMeshLOD; }
namespace UE::UAI::BoneAuthoring::Dynamics
{
struct FScene;
struct FSurfaceLayers;
class FMeshContacts;
struct FSweepHistory;

// Indices refer to the immutable, SI, pre-scaled mass catalog. Shape poses are
// local. Apply the actual bone scale outside their local rotation (possible shear).
struct FProxy
{
	int32 Body=INDEX_NONE, Id=INDEX_NONE, Node=INDEX_NONE, Site=INDEX_NONE;
	double Radius=0.;
	bool Plane=false;
	int32 Skin=INDEX_NONE;
	int32 Layer=INDEX_NONE;
	FString SurfaceName(const FScene& Scene) const;
	bool FixedFrame(const FScene& Scene) const;
};

struct FTouchPoint
{
	// World material points on A and B. N points from A into B. Gap is positive outside.
	FVector A=FVector::ZeroVector, B=FVector::ZeroVector, N=FVector::ZeroVector;
	double Gap=0.;
};

struct FWeightedPoint
{
	int32 Node=INDEX_NONE;
	FVector Local=FVector::ZeroVector;
	double Weight=0.;
	bool operator==(const FWeightedPoint&) const = default;
};
struct FMaterialSample
{
	int32 Triangle=INDEX_NONE;
	FVector Bary=FVector::ZeroVector;
	TArray<FWeightedPoint,TInlineAllocator<4>> Bones;
	bool operator==(const FMaterialSample&) const = default;
	FVector Position(TConstArrayView<FTransform> World) const
	{
		FVector Result=FVector::ZeroVector;
		for (const auto& B:Bones) Result+=World[B.Node].TransformPosition(B.Local)*B.Weight;
		return Result;
	}
};
struct FTouch
{
	int32 A=0, B=0;
	FTouchPoint Point;
	FMaterialSample On[2];
	double PatchWidth=0.,Crossing=0.;
	FIntPoint Face{INDEX_NONE,INDEX_NONE};
	double Area=0.,AreaSlope=0.,CoveredArea=0.,IntegrationError=0.,Stored=0.;
	FVector Edge=FVector::ZeroVector;
};
bool IntegrateFace(const FPressureLaw& Law,const FVector (&V)[3],double Radius,FTouch& Contact);
bool IntegrateFaces(const FPressureLaw& Law,const FVector (&U)[3],const FVector (&V)[3],
	int SignA,int SignB,const FVector* Incident,FTouch& Contact,bool Measure=true);

struct FCrossing
{
	double Fraction=1.;
	int32 A=INDEX_NONE, B=INDEX_NONE;
	bool Uncertain=false;
	double Advance=0.,Initial=0.,Offset=0.;
	int32 FaceA=INDEX_NONE,FaceB=INDEX_NONE;
	FVector Direction=FVector::ZeroVector,OnSecond=FVector::ZeroVector;
	// Additional compression beyond a real material stop. Detect accumulated
	// error as well as one large inward step. A pre-existing error that is
	// settling, or numerical noise at that error, must not cut time.
	double AdditionalEntry=0.;
	void RecordCompression(double BeginGap,double EndGap,double Stroke)
	{
		const double Extra=-Stroke-EndGap;
		const double Growth=Extra-FMath::Max(0.,-Stroke-BeginGap);
		if (Growth>0.) AdditionalEntry=FMath::Max(AdditionalEntry,Growth>FRow::RefitDistance ? Extra : Growth);
	}
	double Trial(double H) const;
};

struct FSurfaceStats
{
	int64 Candidates=0, DistanceCalls=0, SweepTests=0, Hits=0, InitialContacts=0;
	int32 MaxPatch=0;
	FIntPoint Largest{INDEX_NONE,INDEX_NONE},Deepest{INDEX_NONE,INDEX_NONE};
	double Depth=0.;
	double FirstCross=1.;
	// Counts are for the geometry BEFORE the first accepted increment,
	// independent of whether a normal carries load in the first solve.
	bool SampledInitial=false;
	int32 InitialWitnesses=0,InitialSegments=0;
	double LongestInitial=0.;
	int64 MaterialContours=0,OrientedWitnesses=0;
	FIntPoint InitialPair{INDEX_NONE,INDEX_NONE};
	bool operator==(const FSurfaceStats&) const = default;
};
class FContactGeometry : public FSurfaceStats
{
public:
	// Spatial event band in metres, independent of representation
	// epsilons. Retain the signed gap in the pressure and impulse rows.
	static constexpr double DistanceEpsilon=.5*FRow::RefitDistance; // 0.01 mm
	TArray<FProxy> Proxies;
	FTrialMotion Path;
	int64 RotatingPaths=0,ArcProbes=0;
	double MaxSag=0.;
	TArray<FTransform> Start;
	TArray<FBox> SupportBounds;
	TArray<FTouch> Patches,Adjacent,Proximity;
	int SkinGap(const FScene& Scene,int Node,int Reference,FTouchPoint& Best) const;
	// Only a confirmed incident side may survive the crossing of two
	// zero-thickness surfaces. Rebuilt from the accepted contact state.
	TMap<FIntVector4,FVector> IncidentSides;
	// Optional objective only. Never insert a clearance witness in the load rows.
	TArray<double> Clearances;
	double Extra(int Site) const { return Clearances.IsValidIndex(Site)?Clearances[Site]:0.; }
	double Requested(const FProxy& A,const FProxy& B) const { return FMath::Max(Extra(A.Site),Extra(B.Site)); }
	// A normal through P must meet this actual bounded face, not just its infinite plane.
	bool Contiguous(int32 I,int32 U,int32 J,int32 V) const;
	bool EndGap(TConstArrayView<FTransform> Pose,const FTouch& T,double& Gap,bool Certify) const;
	bool FixedFace(const FScene& Scene,int32 I,const FBox& Swept,FVector& Point,FVector& Normal) const;
	bool FacesPoint(const FScene& Scene,int32 A,const FVector& P,const FVector& N) const;
	TArray<FIntPoint> SweptLinks;
	TMap<FIntPoint,int32> FirstEvents;
	bool Enabled=false;
	void Skin(const FScene& Scene,int Site,TSharedPtr<const Collision::FMeshLOD> Mesh,
		TSharedPtr<const AnimationSurface::FReferenceFoldShapes> Folds,const FSurfaceLayers* Layers=nullptr);
	void Prepare(const FScene& Scene);
	TSharedPtr<FMeshContacts> Skins;
	TSet<int32> Replaced,SharedSkin;
	TArray<FTransform> MaterialStart;
	TArray<FTwist> Incoming;
	double Horizon=0.,SupportBand=0.,Arrival=DBL_MAX;
	int64 DiscardedEarly=0;
	TSharedPtr<FSweepHistory> Reuse;
	TArray<int,TInlineAllocator<2>> ResolveSites;
	void OrientContours();
	void Gather(const FScene& Scene);
	FCrossing Sweep(const FScene& Scene,double H,TFunctionRef<bool(const FCrossing&)> CanCut);
	TSharedPtr<FJsonObject> Summary(const FScene& Scene) const;
	// Export the very support volumes visited by the accepted swept path.
	// Common world geometry is read-only and does not join two movers.
	FBox SweptHull(int Sites) const
	{
		FBox Out(ForceInit);
		for (int Id:Planes) if (Proxies[Id].Site<Sites) return Out;
		for (const auto& B:Bounds)
		{
			const auto& P=Proxies[B.Index];
			if (P.Site<Sites)
				Out+=FBox(B.Lo,B.Hi).ExpandBy(DistanceEpsilon+Extra(P.Site));
		}
		return Out;
	}
	bool FreshSearch=false;
private:
	using FBoxEntry = FSupportEntry;
	FPairClock Clock;
	TArray<FBoxEntry> Bounds;
	TArray<int32> Planes;
	int32 Partial=0;
	void PrepareBounds(const FScene& Scene,bool Swept);
	void Pairs(const FScene& Scene,bool Swept,TFunctionRef<void(int32,int32)> Visit);
};
}
