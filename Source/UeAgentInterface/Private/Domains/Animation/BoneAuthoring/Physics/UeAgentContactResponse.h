#pragma once

#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactGeometry.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
struct FLoadPatch
{
	int32 A=0, B=0;
	FVector LocalA=FVector::ZeroVector, LocalB=FVector::ZeroVector;
	FMaterialSample Skin[2];
	FVector N=FVector::ZeroVector,Shear=FVector::ZeroVector,Relative=FVector::ZeroVector;
	double Dt=0.,Impulse=0.,Impact=0.,Travel=0.,EntryGap=0.,Separation=0.;
	// Local collision face indices are different from render triangles,
	// most notably at a skin ownership split or a welded seam.
	FIntPoint Feature{INDEX_NONE,INDEX_NONE};
	int64 Serial=0,IncidentGeneration=0;
	double Age=0.,NormalSpeed=0.,Reprojection=0.;
	double Area=0.,Elastic=0.,Stop=0.,Depth=0.,Stored=0.;
	FVector Interface=FVector::ZeroVector;
	double MuStatic=0.,Mu=0.;
	bool Kinetic=false;
	// Allocate a sustained *force* only after two consistent load
	// samples. A plastic impact has zero restitution but finite impulse.
	// Its short impact interval cannot identify a force to extrapolate.
	double Transmitted(double H) const
	{
		if (!(Dt>0.) || !(H>0.) || Impulse<=Impact) return 0.;
		const double Continuous=FMath::Max(0.,Impulse-Impact);
		const double F=Continuous/Dt;
		return FMath::Min(F,FMath::Max(ConfirmedForce,Continuous/H));
	}
	double ConfirmedForce=0.;
	bool operator==(const FLoadPatch&) const = default;
};

struct FLoadTransition
{
	FLoadPatch Patch;
	FVector Start[2];
	Input::FRational Time;
	bool Released=false;
};
struct FLoadSample
{
	FLoadPatch State;
	int32 Normal=0, Prior=INDEX_NONE;
	const FTouch* Feature=nullptr;
	double EndGap=0.,Restitution=0.,Compression=0.;
	FVector X=FVector::ZeroVector,Y=FVector::ZeroVector;
	double Incident=0., Gap=0.,Required=0.;
	bool Reentry=false,NewImpact=false,Persisted=false,Endpoint=false;
	double Warm=0.;
	FVector Traction=FVector::ZeroVector;
};

// Per-proxy integrals isolate true exchange with a particular object from
// e.g. internal self contact. The scalar norm sum is not a net impulse.
struct FPairLoads
{
	FVector NormalOnB=FVector::ZeroVector,ShearOnB=FVector::ZeroVector;
	double Normal=0.,Friction=0.,First=0.,Last=0.,Duration=0.,Longest=0.,Span=0.;
	double PeakShearResidual=0.,PeakSlip=0.,MinGap=DBL_MAX,MaxGap=-DBL_MAX,MuStatic=0.,Mu=0.;
	int64 Step=0,Sticking=0,Sliding=0,Unresisted=0,Rolling=0;
	double Compression=0.,Rebound=0.,PeakSeed=0.,PeakImpact=0.;
	double EndpointNormal=0.,FirstArrival=0.,LastArrival=0.;
	double Peak=0.,StepSeconds=0.,Mobility=0.,Before=0.,After=0.,Requested=0.,AtPeak=0.;
	// Same witness as Peak. An impact is not a measured material pressure.
	enum class ESupport : uint8 { Rigid, NoPatch, Pressure, Bottom };
	ESupport PeakSupport=ESupport::Rigid;
	FIntPoint PeakFaces=FIntPoint(INDEX_NONE,INDEX_NONE);
	double PeakGap=0.,PeakDepth=0.,PeakStroke=0.,PeakPressure=0.,PeakStop=0.;
	bool ArrivalPeak=false;
	bool operator==(const FPairLoads&) const = default;
};

// The last touching features determine whether restitution is due. Load
// history is deliberately separate: an unloaded point transfers no impulse.
struct FSurfaceEpisode
{
	FIntPoint Owner{INDEX_NONE,INDEX_NONE},Face{INDEX_NONE,INDEX_NONE};
	FVector A=FVector::ZeroVector,B=FVector::ZeroVector,N=FVector::ZeroVector;
	double Width=0.;
	int64 Generation=0;
	bool Closed=false;
	bool operator==(const FSurfaceEpisode&) const = default;
};
struct FContactState
{
	int64 Committed=0,Rolling=0;
	double EntryClearance=0.,ArrivalError=0.;
	TArray<FLoadPatch> History;
	TArray<FSurfaceEpisode> Episodes;
	int64 ContinuousLoads=0;
	int64 NextMaterialId=0,FaceChanges=0,NormalTransports=0,FreshAfterSeparation=0;
	int64 Generation=0,ColdStarts=0,Carried=0;
	int64 MemoryOnly=0,ClosedUnloaded=0,SoftSamples=0,MissingArea=0,HardStops=0,ThinTransfers=0;
	int64 WrenchTransfers=0;
	int64 BoundedTransfer=0;
	double PeakRaw=0.,PeakWarm=0.;
	double ReturnScale=1.,ExcessWork=0.;
	double MaxDepth=0.,ExcessDepth=0.,LargestAreaError=0.,ElasticEnergy=0.,LayerLoss=0.,PressureImpulse=0.;
	double PressureSlip=0.,MaxLayerDefect=0.;
	double InitialElastic=0.,Redistribution=0.,LayerWork=0.,StopWork=0.,IntegrationBalance=0.,PeakLayerGain=0.;
	int64 PairedSoftSamples=0;
	double LongestPressure=0.,LargestTransfer=0.,RestitutionSpeed=0.;
	double MaxComplementarity=0.,PeakTangentImpulse=0.;
	struct FSupportError
	{
		int A=-1,B=-1;
		double Time=0.,Step=0.,Gap=0.,Support=0.,Floor=0.,Rate=0.,Defect=0.,Seed=0.;
		bool Speculative=false,Compressed=false;
		bool operator==(const FSupportError&) const=default;
	} WorstSupport;
	int64 Fresh=0,Reused=0,Released=0,Impacts=0,CompressionEntries=0,Sliding=0,Static=0,Frictionless=0;
	double MaxGap=0.,MaxExcess=0.,PeakSlip=0.,Travel=0.,NormalTotal=0.,TangentTotal=0.,Work=0.,FirstTime=-1.;
	double MaxShearResidual=0.,PositiveShear=0.,NegativeShear=0.;
	double DynamicExcess=0.,WorstResidual=0.,Inward=0.,CollisionResponse=0.,PeakRecovery=0.;
	int32 PeakA=INDEX_NONE,PeakB=INDEX_NONE,MaxWeights=0;
	double CommonError=0.,SkinError=0.;
	bool operator==(const FContactState&) const = default;
};
struct FContactMemory : public FContactState
{
	TMap<FIntPoint,FPairLoads> Totals;
};
class FContactLaw : public FContactMemory
{
public:
	static TConstArrayView<int32> VisitMaterial(const FScene& S,const FProxy& A,const FProxy& B,
		const FVector& P,const FMaterialSample (&Skin)[2],TFunctionRef<void(int,FVector,double,int)> Apply);
	TArray<FLoadTransition> Transitions;
	struct FArrivalStats
	{
		int64 Total=0,Initial=0,Near=0,Slow=0,Same=0,Found=0,Withdrawn=0,Loaded=0;
	} Cuts[2];
	void Classify(const FScene& S,const FContactGeometry& G,const FCrossing& Hit,double H,double Resting,bool Retry);
	void Park(TArray<FRow>& Source);
	void Build(FScene& Scene,const FContactGeometry& Geometry,double H,double NominalStep);
	void PredictionLinks(const FScene& Scene,const FContactGeometry& Geometry,TArray<int32>& Out) const;
	int32 WitnessRow(int Index) const { return First+Points[Index].Normal; }
	TConstArrayView<FLoadSample> MaterialRows() const { return Points; }
	void MoveContacts(TArray<FRow>& From,TArray<FRow>& To);
	void Impact(FScene& S,double H,TFunctionRef<bool()> Cancelled);
	bool Refit(FScene& Scene,const FContactGeometry& Geometry,double H,int32 Round);
	int64 RefitPasses=0;
	int64 RefitPlane=0,RefitLanding=0,RefitWithdrawal=0,RefitMaterial=0;
	bool HasFiniteSupport=false;
	bool Update(const FScene& S,const FContactGeometry& G,double H,int32 Round,TConstArrayView<FTransform> Pose,
		TArray<double>& Velocity,TArray<FRow>& Rows,TConstArrayView<int32> Batch={});
	void Commit(const FScene& Scene,const FContactGeometry& Geometry,double H,Input::FRational At);
	TSharedPtr<FJsonObject> Describe(const FScene& Scene,const FContactGeometry& Geo) const;
private:
	TMap<FIntPoint,int> Outgoing,Incoming;
	TArray<double> Compression;
	TArray<int32> Slot;
	TArray<FLoadSample> Points;
	TArray<FRow> Parked;
	int64 RebuiltColumns=0,KeptColumns=0;
	int32 First=0;
};
}
