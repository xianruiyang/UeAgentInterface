#pragma once

#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneGoalRelation.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
struct FIntentPort;
struct FScene;
struct FIntent
{
	int32 Node = INDEX_NONE, Reference = INDEX_NONE;
	FTransform Anchor = FTransform::Identity, RelativeTo = FTransform::Identity;
	FTwist ReferenceVelocity;
	FVector Point = FVector::ZeroVector, Rate = FVector::ZeroVector;
	FQuat Direction = FQuat::Identity;
	Input::FGoalSpec Measure;
	FString Group;
	const FIntentPort* Port=nullptr;
	const FScene* Scene=nullptr;
	bool Check=false;
	uint8 Mask = 7;
	bool Angular = false;
	double Weight = 1.;
	TArray<TPair<int32,FVector>>* Sensitivity=nullptr;
};

struct FObserved
{
	FVector Error = FVector::ZeroVector, SpeedError = FVector::ZeroVector;
	double Lever=0., Net=0., DifferentialError=0., WorkError=0.;
	int32 Columns=0;
	bool Missing=false, SatisfiedBand=false;
	double SurfaceGap=0.,Force=0.;
	bool HasGap=false;
	bool HasReading=false;
	FVector4d Reading=FVector4d(0.,0.,0.,0.);
	FVector AppliedAt=FVector::ZeroVector;
};

// All motor variables are fractions of rated output. Columns of an
// equality basis are unit vectors in that space, not additional locks
// in the physical scene.
struct FAllocationStats
{
	double Kkt=0.,Leak=0.,RequestResidual=0.;
	int64 Calls=0,SubProblems=0,FullRank=0,RankLosses=0,Limited=0;
	int64 Iterative=0,Iterations=0,Approximate=0,FactorReuses=0;
	int64 ReducedBuilds=0,ReducedSolved=0,BoxSteps=0,BoxSolutions=0,WarmStarts=0;
};
namespace Allocation
{
	using FOperator=TFunctionRef<void(TConstArrayView<double>,TArray<double>&,bool)>;
	void Pseudo(TConstArrayView<double> Matrix,int R,int C,TArray<double>& Out);
	// Valid for one linearization only. One entry per free dimension
	// bounds storage even if the active set changes at every correction.
	struct FSmallResponse
	{
		struct FFactor
		{
			TArray<double> Q,R;
			TArray<int32> Order;
			uint32 Columns=0;
		};
		TArray<double> Matrix;
		FFactor Full;
		TArray<FFactor> Reduced;
		void Clear()
		{
			Matrix.Reset();
			Full.Q.Reset();
			for (auto& F:Reduced) F.Q.Reset();
		}
	};
	bool Protect(TArray<double>& Basis,TArray<double>& Candidate);
	bool Schur(TFunctionRef<bool(TConstArrayView<double>,TArray<double>&)> Product,const TArray<double>& B,TArray<double>& X,FAllocationStats& Stats,double Relative=.1);
	bool Feedback(FOperator Apply,const TArray<double>& B,TConstArrayView<double> Low,TConstArrayView<double> High,
		TArray<double>& X,TArray<double>& Observed,TArray<int8>& Side,FAllocationStats& Stats,FSmallResponse* Dense=nullptr);
	// Differential of one bounded allocation at its actual active set.
	// The target and the right hand side of an active motor bound are
	// independent inputs; secondary bounds move with primary actuation.
	struct FTangent
	{
		TArray<int32> Bounds,Order;
		TArray<double> Basis,Q,R,Pinv,Whitened;
		int N=0,Fixed=0;
		bool Ready=false;
		void Prepare(FOperator Apply,TConstArrayView<double> Guards,TConstArrayView<int8> Side,FAllocationStats& Stats);
		bool Product(FOperator Apply,TArray<double>& Source,TArray<double>& Bound,TArray<double>& Out,bool Adjoint) const;
		bool Box(TConstArrayView<double> B,TConstArrayView<double> Lo,TConstArrayView<double> Hi,
			TArray<double>& X,TArray<int8>& Side,TArray<double>& Lambda,FAllocationStats& Stats);
		bool FreeSolution(FOperator Apply,TConstArrayView<double> Guards,TArray<double>& B,
			TConstArrayView<double> Lo,TConstArrayView<double> Hi,TArray<double>& X,TArray<double>& Y,
			TArray<int8>& Side,FAllocationStats& Stats);
	};
	bool Bounded(FOperator Apply,TConstArrayView<double> B,TConstArrayView<double> Low,TConstArrayView<double> High,
		TConstArrayView<double> Preserve,TArray<double>& X,TArray<double>& Predicted,FAllocationStats& Stats,FSmallResponse* Dense=nullptr,TArray<int8>* Activity=nullptr,TArray<double>* Previous=nullptr);
}
struct FTransfer
{
	int Motor=INDEX_NONE;
	double Factor=0.;
};
struct FTransmission
{
	TArray<int32> Motors, Axes;
	TArray<double> Forward, Inverse, Capacity, Scale;
	void Prepare(const TArray<FActuator>& Source);
};

struct FPermission
{
	TArray<int32> GainSource, Direct;
	TArray<double> Request;
	TArray<FTransmission> Links;
	TArray<TArray<FTransfer,TInlineAllocator<1>>> Projection;
	void Prepare(TConstArrayView<int32> Indices,const TArray<FActuator>& Motors,int32 Size);
};

struct FResponseSample
{
	int Track=-1,Part=0,Source=INDEX_NONE;
	FQuat ObservationFrame=FQuat::Identity;
	double Time=0.,Beta=0.,Capacity=0.,FreeMass=0.,LoadedMass=0.,FreeCompliance=0.;
	int Rank=0,Blocked=0,Support=0;
	FVector P[3]={FVector::ZeroVector,FVector::ZeroVector,FVector::ZeroVector};
	FVector V[3]={FVector::ZeroVector,FVector::ZeroVector,FVector::ZeroVector};
	bool operator==(const FResponseSample&) const=default;
	static FVector Apply(const FVector* Matrix,const FVector& X)
	{
		return Matrix[0]*X.X+Matrix[1]*X.Y+Matrix[2]*X.Z;
	}
};

struct FDrive
{
	FTaskResponse TaskResponse;
	TArray<FActuator> Motors;
	TArray<double> Request, Actual, Output, Usage, Low, High;
	TArray<double> RequestedMotor,BeforeSurface;
	int64 Unscaled=0;
	struct FColumn
	{
		int Axis=-1;
		FVector J=FVector::ZeroVector,Numeric=FVector::ZeroVector;
		bool Authorized=true;
	};
	struct FSignal
	{
		int Port=0,First=0,Last=0;
		FVector Error=FVector::ZeroVector,Rate=FVector::ZeroVector,Speed=FVector::ZeroVector;
		double Weight=1.,Stiffness=0.,Damping=0.,Supply=0.;
		bool Angular=false,Log=false,RateOnly=false,Secondary=false,EffortOnly=false,Common=false;
		bool ProfileResponse=false;
		FAutomaticResponse Auto;
		int Track=-1,Part=0;
		FQuat ObservationFrame=FQuat::Identity;
		double Span=0.;
	};
	TArray<FSignal> Signals;
	TArray<FResponseSample> Accepted,Trial;
	void AcceptResponse();
	TArray<FColumn> Observations;
	TArray<double> Modulation;
	double Duration=0.;
	bool Project(int Port,const FModel& Model,const FStep& Frame,TConstArrayView<FColumn> Columns,
		double Weight,bool Angular,const FVector& Error,const FVector& Rate,FObserved* Check=nullptr,
		bool SpeedOnly=false,bool RotationLogError=false,FVector ActualSpeed=FVector::ZeroVector,bool EffortOnly=false,
		const FTaskResponse::FGains* Common=nullptr);
	FObserved Measure(const FIntent& Goal);
	struct FFraction { int Motor; double Intent; };
	TArray<FFraction> Fractions;
	void Posture(int Port,TConstArrayView<FColumn> Terms,double Position,double Rate,double K,double D,double Compensation=0.);
	TArray<FPermission> Ports;
	TMap<FString,int32> PortByGroup;
	TArray<int32> HoldPort;
	void Bind(const FDefinition& Def, TConstArrayView<int32> Map, int32 Size);
	void Begin(double H=0.);
	const FCapacity* HoldGains(int32 Axis) const;
	FObserved Observe(const FIntent& Goal, const FModel& Model, const FStep& Frame);
};

// One solve includes every participant that can affect the measurements.
// The response never integrates poses or writes constraint impulses.
struct FCoupledControl
{
	struct FMotor { FDrive* Owner; int Index; double Rating,Low,High; };
	struct FReturn { int Motor; FVector Stiffness,Damping; };
	struct FChannel
	{
		int First,Last;
		FDrive* Owner;
		const FDrive::FSignal* Signal;
		double Coefficient=0.;
	};
	TArray<FMotor> All;
	TArray<FReturn> Returns;
	TArray<FChannel> Channels;
	TArray<double> Input,Free,Base,Active,Hold,Achieved,Work,Delta,Feedback;
	// A local acceleration check limits only added effort. Prescribed forces
	// and the original, implicit drive are not replaced by fitted poses.
	struct FLocalControl
	{
		int Count=0;
		int Motor[3]{},Axis[3]{};
		FVector J[3]{},Response[3]{},Goal=FVector::ZeroVector;
		double Before[3]{},Unit=1.,Weight=0.;
		bool Ready=false;
	};
	TArray<FLocalControl> Local;
	// Additional actuation alone may not push a contacting pair
	// together. The original motors and explicit loads are unaffected.
	TArray<TArray<double>> SurfaceResponse;
	struct FRelief { int32 Motor; double Weight; };
	TArray<TArray<FRelief>> SurfaceDrive;
	TArray<double> Ordinary,Limited;
	void PrepareSurface(TConstArrayView<FRow> Rows,TConstArrayView<int32> ActiveRows,TConstArrayView<int32> Internal);
	void ProtectSurface(TArray<double>& Trial) const;
	void BalanceLocal();
	TArray<TArray<double>> Inverse;
	TArray<int> Index;
	// The step operator depends on dt. A rejected step can retain only
	// its protected subspace, and only with the same mass factor, gears,
	// admitted columns and measured directions in their original order.
	struct FGuardSource
	{
		TArray<int32> Map,GearAxes,GearEnds,Ends,Axes,Direct;
		TArray<double> Ratings,Ratios,Values;
		void Reset()
		{
			Map.Reset();GearAxes.Reset();GearEnds.Reset();Ratings.Reset();Ratios.Reset();
			Ends.Reset();Axes.Reset();Values.Reset();Direct.Reset();
		}
		void Observe(TConstArrayView<double> Row)
		{
			const int From=Values.Num();
			for (int32 I=0;I<Row.Num();++I) if (Row[I]!=0.) {Axes.Add(I);Values.Add(Row[I]);}
			const int Count=Values.Num()-From;
			if (!Count) return;
			// Extra feedback on the identical measured coordinate does not
			// add another protected direction or invalidate its QR factor.
			int Begin=0;
			for (const int End:Ends)
			{
				if (End-Begin==Count &&
					FMemory::Memcmp(Axes.GetData()+Begin,Axes.GetData()+From,sizeof(int32)*Count)==0 &&
					FMemory::Memcmp(Values.GetData()+Begin,Values.GetData()+From,sizeof(double)*Count)==0)
				{
					Axes.SetNum(From,EAllowShrinking::No);
					Values.SetNum(From,EAllowShrinking::No);
					return;
				}
				Begin=End;
			}
			Ends.Add(Values.Num());
		}
		bool operator==(const FGuardSource&) const=default;
	};
	FGuardSource Prior,NextSource;
	TArray<TArray<double>> GuardPanel;
	int64 GuardFactor=-1,ReusedGuards=0;
	bool InspectProtection=false;
	void RefreshProtection()
	{
		// Only extra primary channels were appended. A change of
		// protected rows invalidates the reduced second solve, not
		// the observation map or gear assembly.
		if (SecondaryMotion.Size<=32) SecondaryMotion.Clear();
		else
		{
			SecondaryMotion.Side.Reset();
			SecondaryMotion.Warm.Reset();
			InspectProtection=true;
		}
	}
	struct FFeedbackRow
	{
		const FChannel* Coupled;
		int Motor,Axis;
		double J,K,D;
	};
	struct FMappedGear
	{
		int Motor,Axis;
		double Ratio,Rating;
	};
	struct FLinearization
	{
		Allocation::FSmallResponse Small;
		Allocation::FTangent Tangent,Projected;
		TArray<int8> Side;
		TArray<int32> Mapping;
		TArray<double> Guards,Warm;
		TArray<FFeedbackRow> Rows;
		TArray<FMappedGear> Gears;
		int32 Size=0;
		bool Ready=false;
		void Clear() { Tangent.Ready=Projected.Ready=false;Side.Reset();Warm.Reset();Mapping.Reset();Small.Clear();Rows.Reset();Gears.Reset();Size=0;Ready=false; }
	};
	FLinearization Primary,SecondaryMotion;
	TArray<double> Reserve,Impulse;
	FAllocationStats Stats;
	int64 Measurements=0,Corrections=0,Protected=0,ZeroAuthority=0,ResponseCalls=0,MissingScale=0;
	double MaxCorrection=0.,MaxPowerError=0.,MaxDrift=0.,Drift=0.;
	double GuardSeconds=0.,PrimarySeconds=0.,SecondarySeconds=0.;
	int32 MaxPrimary=0,MaxSecondary=0;
	int32 MaxComplement=0;
	int64 ComplementFallbacks=0,ComplementWide=0;
	double H=0.;
	const FStep* Step=nullptr;
	const FModel* Model=nullptr;
	const FState* State=nullptr;
	struct FCalibration
	{
		struct FBasis { TArray<double> Normal,Impulse; };
		TArray<FBasis> Supports;
		const FStep* FreeMass=nullptr;
		TUniquePtr<FStep> Mass;
		TArray<FLoad> Zero;
		void Reset(const FModel& Model,const FState& State,const FStep& Step,TConstArrayView<FRow> Rows);
		void Project(TArray<double>& Column) const;
		bool Evaluate(FCoupledControl& Control,FDrive& Drive,const FDrive::FSignal& Task,int First,int Offset,int Source=INDEX_NONE);
	} Calibration;
	bool Prepare(const FModel& InModel,const FState& InState,const FStep& Frame,double Dt,
		TConstArrayView<FRow> Rows,TConstArrayView<FDrive*> Drives);
	bool Allocate(TConstArrayView<FRow> Rows,TArray<double>& Effort,bool Correct=false,TConstArrayView<double> Transfer={});
	void Response(TConstArrayView<double> Motors,TArray<double>& Velocity,const FLinearization* System=nullptr);
	void Transpose(const FLinearization& System,TConstArrayView<double> Velocities,TArray<double>& Motors);
	void Accumulate(FDrive& D,int Offset);
	bool Solve(bool Secondary,TArray<double>& Result);
	void FeedbackProduct(const FLinearization& System,TConstArrayView<double> X,TArray<double>& Y,bool Adjoint);
	void LinearProduct(const FLinearization& System,TConstArrayView<double> X,TArray<double>& Y,bool Adjoint,TArray<double>& Spatial,TArray<double>& Tmp);
	bool Differential(TConstArrayView<double> VelocityOrMotor,TArray<double>& Change,bool Adjoint=false,
		TConstArrayView<double> PrimaryInput={},TConstArrayView<double> HoldingInput={},TArray<double>* PrimaryAdjoint=nullptr);
	bool PredictReaction(TConstArrayView<FRow> Rows,TConstArrayView<double> Used,TArray<double>& Next);
	int64 JointPredictions=0,JointColumns=0;
};
}
