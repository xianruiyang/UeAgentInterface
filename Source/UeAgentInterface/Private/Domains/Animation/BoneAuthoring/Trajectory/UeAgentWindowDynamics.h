#pragma once
#include "Domains/Animation/BoneAuthoring/Drive/UeAgentJointEffort.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentIntervalResponse.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Independent coefficients live in the persistent motor ordering. At a
// sample the projection is rebuilt in the CURRENT measured subspace.
struct FObservationRow;
struct FCommandMap
{
	struct FColumn { int32 Motor; double A,B; TArray<double> Direction; };
	int32 Left=0,Right=0;
	double SupportSpan=0.;
	TArray<FColumn> Columns;
	int32 Rank=0;
	bool Approach(FCoupledControl& S,TConstArrayView<FRow> Rows,TConstArrayView<FObservationRow> Aim,
		TArray<double>& Torque,bool Correct=false,TConstArrayView<double> Transfer={}) const;
};

struct FCommandWindow
{
	double LookAhead=0.,GuideStart=0.;
	TMap<FIntVector,double> ArrivalCorrection;
	double Begin=0.,End=0.;
	bool Restricted=false;
	TArray<int32> Axes;
	TArray<double> Nodes,Values;
	int32 Width=0;
	void Partition(TArray<double> Events,int32 Motors);
	void Extend(double Earlier,const TArray<double>& Events);
	void Allocate(FCoupledControl& Control,double Time,FCommandMap& Map) const;
	double Penalty(TConstArrayView<double> U,TArrayView<double> Gradient) const;
};

struct FObservationRow
{
	double Value=0.;
	double Weight=0.;
	TArray<FEntry,TInlineAllocator<6>> J;
	double Dot(TConstArrayView<double> X) const
	{
		double V=0.;
		for (const auto& E:J) V+=E.Value*X[E.Column];
		return V;
	}
};

// A search model only. Directions are taken from the actual linkage and
// authorized instantaneous actuation. The physical forward step still
// advances every coordinate, material point and reaction.
struct FArrivalSweep
{
	struct FColumns
	{
		TArray<TArray<double>> Q;
		TArray<double> Starts;
		int Width=0,Tail=0;
	};
	TSharedPtr<const FColumns> Basis;
	TArray<TArray<double>> State;
	TArray<double> Value,Reduced;
	int64 Rank=0,Stages=0,Supports=0,Events=0,Uncertain=0;
	void Start(const FCoupledControl& Drive,const FCommandMap& Map,const FCommandWindow& Control,
		double At,TConstArrayView<FObservationRow> Aim);
	void Observe(TConstArrayView<FObservationRow> Rows);
	bool Expand(int Width,TArray<double>& Jacobian) const;
	bool Multiply(TConstArrayView<double> U,TArray<double>& Out,bool Baseline,double& Energy) const;
	int64 Bytes() const;
};

struct FWindowSlice
{
	FIntervalResponse Flow;
	TArray<FObservationRow> Tracking,Anchor;
	// The velocity rows are stored once. Drift and frame transportation
	// are substituted after the solve and before its transpose.
	struct FSpin
	{
		int32 Axis[3]={-1,-1,-1};
		FVector Turn=FVector::ZeroVector;
	};
	TArray<FSpin> Spins;
	double H=0.,Time=0.;
	int32 Rank=0,Supports=0,Impacts=0;
	bool BranchProbe=false;
	bool Build(FCoupledControl& Drive,TConstArrayView<FRow> Rows,
		const FCommandMap& Map,double At,bool NeedTracking=true,FArrivalSweep* Advance=nullptr);
	void Drift(TConstArrayView<double> Old,TArrayView<double> State) const;
	void Transpose(TArrayView<double> Next,TArrayView<double> Carry) const;
	int64 Bytes() const;
};

struct FWindowTape
{
	TArray<FWindowSlice> Samples;
	TArray<FObservationRow> Terminal;
	TArray<FObservationRow> ArrivalEnd;
	TSharedPtr<const FArrivalSweep> Compact;
	int64 Timing=0,OneSided=0,Recorded=0,MaxRank=0,Support=0;
	double Elapsed=0.;
	bool Valid=true,ArrivalOnly=false;
	bool Gradient(TConstArrayView<double> U,TArray<double>& Out,bool Baseline,bool Restoring,double& Energy) const;
	void Record(int Index,FCoupledControl& Control,TConstArrayView<FRow> Rows,
		const FCommandMap& Map,double At,TConstArrayView<FObservationRow> Targets);
	void Seal(int Size);
	bool Incoming(int Width,TArray<double>& Values,TArray<double>& Jacobian) const;
};
}
