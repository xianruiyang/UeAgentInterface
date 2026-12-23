#pragma once

#include "Domains/Animation/BoneAuthoring/Drive/UeAgentMotionReference.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentMotionAssistance.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentPhysicalResponse.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactGeometry.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
struct FScene;
class FContactGeometry;
class FContactLaw;
namespace Guidance
{
constexpr double ResponseTime=.18;
constexpr double CarrierTime=.12;
constexpr double Horizon=ResponseTime*.5;
constexpr double Interval=Horizon*.25;
constexpr double Protection=ResponseTime*.25;
struct FSensor
{
	FTransform Anchor=FTransform::Identity,Frame=FTransform::Identity;
	FTwist FrameVelocity;
	double End=0.;
	uint8 Mask=7;
	bool Angular=false,Trackable=false;
	int Node=INDEX_NONE,Reference=INDEX_NONE;
	FVector4d Command=FVector4d(0.,0.,0.,1.);
	FVector Velocity=FVector::ZeroVector;
	bool Late=false;
	int Preceding=INDEX_NONE;
};

struct FGate
{
	FVector Forecast=FVector::ZeroVector;
	FVector Lifted=FVector::ZeroVector,LogVelocity=FVector::ZeroVector;
	double ForecastAt=-1.;
	FVector Excluded=FVector::ZeroVector,Slip=FVector::ZeroVector;
	bool Track=false;
	double On=0.,Off=0.,Level=0.;
	bool Active=false;
	bool operator==(const FGate&) const=default;
};

struct FProtection
{
	TArray<TPair<int,double>> Row;
	int64 Generation=0;
	double Until=0.;
	bool operator==(const FProtection&) const=default;
};

// Value type copied only at actual recording checkpoints. Speculative
// attempts own no phase, energy, permission or impact history.
struct FMemory
{
	TArray<FGate> Gates;
	TArray<FProtection> Protected;
	TArray<double> Motors;
	FVector AppliedLinear=FVector::ZeroVector,AppliedAngular=FVector::ZeroVector;
	FVector SlewLinear=FVector::ZeroVector,SlewAngular=FVector::ZeroVector;
	int32 SlewCarrier=INDEX_NONE;
	double SlewAt=-1.;
	FMaterialSample Anchor;
	FVector AnchorPlane=FVector::ZeroVector,AnchorNormal=FVector::ZeroVector;
	double AnchorAt=-1.;
	int AnchorRoot=INDEX_NONE,BrakeSteps=0;
	TArray<FVector> Shape; // activity, end time, bounded joint offset for composed reach
	TArray<double> AssistedAxes;
	TArray<double> DrivenAcceleration;
	double FieldPeak=0.;
	double FirstForecastAt=-1.,FirstSuccessorAt=-1.,LastError=0.;
	double FirstRateError=0.,MaxRateError=0.,PeakLoadSlope=0.;
	int Compared=0,Withdrawals=0;
	double LastLoad=-1.,PressureMean=0.,LastPower=0.,LastBalance=0.,MotorRatio=0.;
	FVector Acceleration=FVector::ZeroVector,Alpha=FVector::ZeroVector;
	FVector FeedLinear=FVector::ZeroVector,FeedTorque=FVector::ZeroVector;
	FVector BearingForce=FVector::ZeroVector,BearingMoment=FVector::ZeroVector;
	int Carrier=INDEX_NONE;
	double CarrierLimit=0.,AuthorityEnd=-1.;
	FVector LinearImpulse=FVector::ZeroVector,AngularImpulse=FVector::ZeroVector;
	double Last=-1.,Due=-1.,RiskAt=-1.,SupportedAt=-1.,ActiveAt=-1.;
	double Positive=0.,Negative=0.,PeakForce=0.,PeakTorque=0.,PeakPower=0.,MaxBalance=0.;
	double Used=0.,Charge=1.,Trust=1.,Support=0.,PeakSupport=0.,PressureSeconds=0.;
	double Predicted=0.,FirstError=0.,MaxPredictionError=0.,PeakOffset=0.,MotorWork=0.;
	int Plans=0,Transitions=0,ProtectedEvents=0,PressureLost=0,AssistedSteps=0,ShapeOnlySteps=0,InternalSteps=0;
	int Rank=0,Confirmed=0,Stable=0;
	bool Permitted=false;
	bool operator==(const FMemory&) const=default;
	int64 Bytes() const;
};

struct FSample
{
	int Goal=INDEX_NONE,Node=INDEX_NONE,Start=0,Count=0,Track=INDEX_NONE;
	bool Absolute=false,Angular=false,Uncertain=false,Duplicate=false,Allowed=false;
	FVector Lifted=FVector::ZeroVector,LogVelocity=FVector::ZeroVector;
	FVector Error=FVector::ZeroVector,Rate=FVector::ZeroVector,AuthorError=FVector::ZeroVector;

	FVector Use=FVector::ZeroVector,UseRate=FVector::ZeroVector;
	FVector Look[3]={FVector::ZeroVector,FVector::ZeroVector,FVector::ZeroVector};
	FVector FreeMotion=FVector::ZeroVector,Projection=FVector::ZeroVector,At=FVector::ZeroVector;
	FQuat Basis=FQuat::Identity;
	FVector BasePoint=FVector::ZeroVector,BaseRate=FVector::ZeroVector;
	FQuat BaseRotation=FQuat::Identity;
	// Task-space pullback of each final dual impulse, in scene units.
	FVector Blocked[6]{};
	FVector TrustClip=FVector::ZeroVector,Residual=FVector::ZeroVector;
	double RowWeight=0.;
	double Confidence=1.,Freedom=0.,Capacity=0.,SignedSpeed=0.;
	double Nominal=0.,BrakingScale=0.;
	double Band=0.,Weight=0.,Risk=0.,Level=0.,Cross=-1.,End=0.,Brake=0.;
};
struct FBarrier
{
	TArray<FEntry,TInlineAllocator<8>> J;
	enum EKind { Bound,Fixed,Normal,Hit,Slide,Force };
	EKind Kind=Bound;
	double Gap=0.,Den=0.,Reaction=0.,ProtectionWeight=1.,ContactSpeed=0.;
	double Dual=0.;
	bool Equal=false,Support=false,Internal=false;
};
struct FControl
{
	FMemory Committed;
	TArray<FSensor> Sensors;
	TArray<FSample> Samples;
	TArray<FBarrier> Barriers;
	TArray<int> Parts;
	TArray<double> Lengths,Scale,Direction,Rate,Projected,Forecast,Free,NextMotor;
	double MaxConstraintResidual=0.,MaxStationarity=0.;
	TArray<double> Mobility,BoxDual;
	TArray<int32> LiveRows;
	TArray<FGate> Next;
	TArray<TPair<int32,FVector>> Columns;
	double Mass=0.,Length=0.,SampleTime=-1.,Wake=-1.,Bearing=0.,LoadRatio=0.,MaxRisk=0.,BodyRisk=0.;
	double EntryLoad=0.,EntryBearing=0.;
	double Envelope=0.;
	bool EntryCounterpart=false;
	bool Braking=false;
	double BrakePower=0.,BrakeVertical=0.;
	double PredictionError=0.,NextCross=-1.,FirstControl=-1.,LastTrial=-1.,LargestReaction=0.;
	int Owner=INDEX_NONE,Root=INDEX_NONE,RootTree=INDEX_NONE,Degrees=0,Constraints=0,WholeRank=0,Deferred=0;
	int64 Plans=0,Applications=0,Products=0,BarrierCount=0;
	bool Authorized=false,Pending=false,Movable=false,NewForce=false,Loaded=false,ContactObject=false;
	FVector Center=FVector::ZeroVector,Placement=FVector::ZeroVector,Spin=FVector::ZeroVector;
	FVector AverageVelocity=FVector::ZeroVector,AverageOmega=FVector::ZeroVector;
	FVector CenterError=FVector::ZeroVector,CenterRate=FVector::ZeroVector;
	FVector PlanA=FVector::ZeroVector,PlanW=FVector::ZeroVector;
	FVector LeadLinear=FVector::ZeroVector,LeadTorque=FVector::ZeroVector;
	int NextCarrier=INDEX_NONE;
	double CarrierBudget=0.,NextAuthorityEnd=-1.;
	FVector Delivered=FVector::ZeroVector,DeliveredTorque=FVector::ZeroVector;
	TArray<TArray<double>> WholeBasis;
	TArray<int32> InScope;
	TArray<double> Weight,Probe;
	FState Temp,EndRate;
	bool UseGuideRate=false;
	TArray<FVector> Future[3];
	double Durations[3]={};
	TArray<TArray<double>> Response,ResponseRows;
	TArray<double> Reactions;
	TArray<int> Actuators;
	TArray<FVector> Effect;
	int PressureRows=0;
	TArray<double> BaseAcceleration,Lower,Upper,Range;
	int RankSignals=0;
	double LastPeak=0.;
	double MotorScore=0.,ExtraScore=0.,Power=0.,Work=0.,Balance=0.;
	int ImpactDirections=0;
	TArray<FLoad> Applied;
	FVector ActAcceleration=FVector::ZeroVector,ActAlpha=FVector::ZeroVector;
	TArray<FVector> NextShape;
	double FieldRms=0.;
	TArray<int32> UntrustedAxes;
	TArray<double> AppliedAxes,RequestedAxes;
	// Scratch at the left state, for the accepted-step explanation only.
	struct FRequestSample
	{
		double Position,Speed,Servo,BeforeProjection;
	};
	TArray<FRequestSample> RequestSamples;
	TArray<double> RateEffort;
	TArray<double> Generalized;
	TArray<double> UsedMotor;
	TArray<FDrive::FSignal> Impedance;
	void Bind(const FScene& Scene,int Site,int Num);
	void Plan(FScene& Scene,const FDrive& Drive,double H);
	bool Actuate(FScene& Scene,FDrive& Drive,FCoupledControl& Servo,const FMotionReference& Guide,FStep& Desired,double End);
	double Redistribute(const FScene& S,const FContactLaw& Contacts,const FContactGeometry& Geometry,double H,double Budget);
	void Load(FScene& Scene,const FContactLaw& Contacts,const FContactGeometry& Geometry,double H,const FMotionReference& Guide,FStep& Desired);
	void Begin(const FScene& Scene,const FContactLaw& Contacts,const FContactGeometry& Geometry,
		const Input::FAssistance& Permission,Input::FRational At,double H);
	void Analyze(FScene& Scene,const FMotionReference& Reference,FStep& Nominal,
		const FDrive& Drive,const FContactLaw& Contacts,const FContactGeometry& Geometry,TConstArrayView<Diagnostics::FGoalResponse> Observations,
		TConstArrayView<TPair<int32,FVector>> Sensitivity,int TargetOffset,double H);
	void Commit(FScene& Scene,const FContactLaw& Contacts,const FContactGeometry& Geometry,
		FStep& After,const FState& Left,const FDrive& Drive,double Time,double H);
	void Report(FJsonObject& Out) const;
	void Record(FJsonObject& Out,const FModel& Model,const FStep& Real,const FState& State,
		const FMotionReference& Reference,double Time,const FDrive& Drive,const TArray<FString>& Names) const;
	void Invalidate();
private:
	void BuildBarriers(FScene& Scene,const FContactLaw& Contacts,const FContactGeometry& Geometry,double H);
	void RecoverReach(const FScene& Scene,const FDrive& Drive,const FStep& Desired);
	void Classify(const FScene& Scene,double Time);
	void Project(TArray<double>& X,bool Speed,int Passes);
	void FilterDirection(const FScene& Scene);
	void Predict(FScene& Scene,const FDrive& Drive,double H);
	void Authority(const FScene& Scene,const FDrive& Drive);
	void Support(const FScene& Scene,const FContactLaw& Contacts,const FContactGeometry& Geometry);
};
}
}
