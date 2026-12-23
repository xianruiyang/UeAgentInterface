#pragma once
#include "CoreMinimal.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// A leaf owns a complete material support, including all weights and any
// rotational sag. Parent products are split exactly once. Certificates
// concern the volume actually enclosed, never a prediction of acceleration.
struct FSupportEntry
{
	FVector Lo,Hi;
	int32 Index;
};
struct FPairClock
{
	static double Before(double Budget,double Speed,double Acceleration,double Horizon);
	static double Margin(FVector Bary,const FVector (&Points)[3]);
	static double NormalRate(const FVector (&P)[3],const FVector (&Velocity)[3]);
	struct FNode
	{
		FBox Box{ForceInit};
		int A=-1,B=-1,Parent=-1,Part=-1;
	};
	struct FLeaf
	{
		int Node=-1,Ticket=0;
		double Charged=0.,Expiry=0.,Speed=0.;
		FBox Bounds{ForceInit};
		TArray<int> Near;
	};
	struct FAlarm
	{
		double Time;
		int Index,Ticket;
		bool operator<(const FAlarm& O) const {return Time==O.Time?Index<O.Index:Time<O.Time;}
	};
	TArray<FLeaf> Groups;
	TArray<FNode> Tree;
	TArray<FAlarm> Due;
	TArray<int> Order,Work,Sequence;
	double Time=0.,BuiltArea=0.,Area=0.;
	int64 Valid=0,Expired=0,Restarts=0,Visited=0,Early=0,PairTests=0,Pruned=0;
	void Pairs(TConstArrayView<FSupportEntry> Bounds,int Count,double H,TFunctionRef<void(int,int)> Visit,TConstArrayView<int32> Planes={});
	int64 Bytes() const;
private:
	int Build(int I,int J,int Parent);
	void Attach(int Leaf);
	void Reset(TConstArrayView<FSupportEntry> Bounds,int Count);
};
}
