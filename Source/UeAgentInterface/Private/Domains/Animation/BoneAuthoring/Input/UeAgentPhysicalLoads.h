#pragma once
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
enum class ELoadType : uint8 { Force, Torque, Impulse, Gravity, Acceleration };

struct FLoadSite
{
	int Part=INDEX_NONE,DirectionFrame=INDEX_NONE,PointFrame=INDEX_NONE;
	double Weight=1.,Coverage=1.,EffectiveCoverage=0.;
	TOptional<FVector> Point;
};

struct FSourceTotals
{
	FVector TotalP=FVector::ZeroVector,TotalL=FVector::ZeroVector;
	int Applied=0;
	bool operator==(const FSourceTotals&) const = default;
};
struct FSourceLoad : public FSourceTotals
{
	FString Name;
	ELoadType Kind=ELoadType::Force;
	Input::FRational Begin,End;
	TArray<TPair<Input::FRational,FVector>> Values;
	TArray<FLoadSite> Sites;
	FVector Sample(double Time) const;
	// Diagnostics are committed only after a successful physical step.
	FVector PendingP=FVector::ZeroVector,PendingL=FVector::ZeroVector;
	int32 Priority=0;
	bool Pending=false,GravityActive=false;
};

struct FLoadProgram
{
	TArray<FSourceLoad> Sources;
	struct FGravityRegion
	{
		int32 Part,Source,First,End;
		double Coverage;
	};
	TArray<FGravityRegion> Regions;
	void ResolveGravity();
	bool Bind(FScene& Scene);
	void Sample(FScene& Scene,Input::FRational At,double H);
	void Commit();
	TSharedPtr<FJsonObject> Describe() const;
};
}
