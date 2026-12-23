#pragma once
#include "CoreMinimal.h"
namespace UE::UAI::BoneAuthoring::Solve::Hard
{
struct FCoefficient
{
	int32 Column = INDEX_NONE;
	double Value = 0.;
};
using FSparse = TArray<FCoefficient>;
struct FLinearRow
{
	FSparse A;
	double B = 0.;
	bool Equality = false;
	int32 Source = INDEX_NONE;
};
struct FRowSpace
{
	TArray<int32> Independent, Redundant;
	TArray<double> Particular;
	TArray<TArray<double>> RowBasis;
	double MaxDefect = 0.;
	void ProjectNull(TArray<double> &Direction) const;
};
/** Original row indices and sources survive rank reduction. MaxDefect is a linearization diagnostic. */
FRowSpace Reveal(int32 Dimension, TConstArrayView<FLinearRow> Equalities, double RankTolerance = 1e-10);
enum class EQP : uint8
{
	Optimal,
	IterationLimit,
	Invalid
};
/** One positive-definite factorization for all margin gradient dual norms. */
bool DualNorms(TConstArrayView<double> Metric, int32 N, TConstArrayView<FLinearRow> Rows, TArray<double> &Norms);
struct FQPSolution
{
	TArray<double> X;
	int32 Changes = 0, Rank = 0, Redundant = 0, Factorizations = 0, Reuses = 0;
};
/** H is row-major SPD. A diagonal may be passed as N entries. Start must satisfy every original hard row. */
EQP ActiveSet(TConstArrayView<double> H, TConstArrayView<double> F, TConstArrayView<FLinearRow> Rows,
              TConstArrayView<double> Start, int32 MaxChanges, FQPSolution &Out);
} // namespace UE::UAI::BoneAuthoring::Solve::Hard
