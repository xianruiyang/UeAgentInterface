#pragma once
#include "CoreMinimal.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
struct FModel;
struct FState;
struct FStep;

// Immutable material connectivity. Node indices are links with three world
// translations, not data in the source render asset.
struct FSheet
{
	struct FStretch { int A,B; double Rest,K,D; };
	struct FBend { int A,B,C,D; double Rest,Stiffness,Damping; };
	struct FWeight { int Link; FVector Local; double W; };
	struct FPin { int Node; TArray<FWeight,TInlineAllocator<4>> Support,Material; double K,D; };
	TArray<FStretch> Edges;
	TArray<FBend> Hinges;
	TArray<FPin> Pins;
	TArray<FIntVector> Triangles;
	struct FArea
	{
		double Reference,Energy,Relax;
		bool Compression(FVector AB,FVector AC,FVector (&G)[3],double& Offset,double& Tangent) const;
	};
	TArray<FArea> Metric;
	int FirstLink=0,Count=0;
	static bool Angle(const FVector (&X)[4],double& Angle,FVector (&Gradient)[4]);
};

struct FSheetTangent
{
	struct FEntry { int I; double X; };
	struct FTerm { int Begin,End; double Beta,Bias; };
	TArray<FEntry> Entries;
	TArray<FTerm> Terms;
	TArray<double> LeftAngles;
	TArray<FVector> Start;
	int StartLink=0;
	bool Valid=true;
	mutable int Iterations=0;
	mutable double WorstResidual=0.;
	mutable bool Converged=true;
	// For a small connected interface the same tangent is used by many
	// motor and reaction columns. Store its action in material coordinates.
	// Large domains stay sparse and use the matrix-free path.
	struct FColumn {int Axis;TArray<FEntry> Action;};
	TArray<FColumn> Interface;
	void Condense(const FModel& Model,const FStep& Step);
	void Build(const FModel& Model,const FState& State,FStep& Step,double H);
	void Multiply(TConstArrayView<double> X,TArrayView<double> Y) const;
	void Invert(const FModel& Model,const FStep& Step,TArray<double>& X) const;
	bool Move(const FModel& Model,const FStep& Step,FState& Trial,double& Error) const;
	FString Explain(const FModel& Model,const FStep& Step) const;
};
}
