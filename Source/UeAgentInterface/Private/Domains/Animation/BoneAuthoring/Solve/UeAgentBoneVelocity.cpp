#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneVelocity.h"
namespace UE::UAI::BoneAuthoring::Solve::Velocity
{
namespace
{
using namespace Hard;
double Dot(const FSparse &A, TConstArrayView<double> X)
{
	double Sum = 0.;
	for (const auto &C : A)
		Sum += C.Value * X[C.Column];
	return Sum;
}
bool Fits(const FLinearRow &R, TConstArrayView<double> V)
{
	const double D = Dot(R.A, V) - R.B;
	const double E = 1.e-8 * (1. + FMath::Abs(R.B));
	return R.Equality ? FMath::Abs(D) <= E : D >= -E;
}
bool Fits(TConstArrayView<FLinearRow> Rows, TConstArrayView<double> V)
{
	for (const auto &R : Rows)
		if (!Fits(R, V))
			return false;
	return true;
}
double Matrix(TConstArrayView<double> W, int N, int I, int J)
{
	return W.Num() == N ? (I == J ? W[I] : 0.) : W[I * N + J];
}
bool ProveBound(TConstArrayView<FLinearRow> Rows, TConstArrayView<double> X, const FTarget &T, const FVector &Axis,
                double &Max)
{
	TArray<const FLinearRow *> Active;
	for (const auto &R : Rows)
		if (R.Equality || FMath::Abs(Dot(R.A, X) - R.B) < 1e-6 * (1. + FMath::Abs(R.B)))
			Active.Add(&R);
	if (Active.IsEmpty())
		return false;
	TArray<FLinearRow> Transposed;
	Transposed.SetNum(X.Num());
	for (int I = 0; I < Active.Num(); ++I)
		for (const auto &C : Active[I]->A)
			Transposed[C.Column].A.Add({I, C.Value});
	for (int K = 0; K < 3; ++K)
		for (const auto &C : T.K[K])
			Transposed[C.Column].B -= Axis[K] * C.Value;
	auto Space = Reveal(Active.Num(), Transposed);
	if (Space.MaxDefect > 1.e-10)
		return false;
	Max = Axis.Dot(T.Drift);
	for (int I = 0; I < Active.Num(); ++I)
	{
		const double Mult = Space.Particular[I];
		if (!Active[I]->Equality && Mult < 0.)
			return false;
		Max -= Mult * Active[I]->B;
	}
	return true;
}
bool Read(const FTarget &T, TConstArrayView<double> X, FChannel &R)
{
	R.Goal = T.Goal;
	R.Source = T.Source;
	R.Covered = T.Covered;
	R.Tolerance = T.Tolerance;
	R.Desired = T.Desired * T.Units;
	if (!T.Covered)
		return false;
	R.Actual = T.Drift;
	for (int A = 0; A < 3; ++A)
		R.Actual[A] += Dot(T.K[A], X);
	R.Actual *= T.Units;
	R.Error = (R.Actual - R.Desired).Size();
	const FVector Tangent = R.Desired.GetSafeNormal();
	R.AlongError = Tangent.Dot(R.Actual - R.Desired);
	R.Lateral = (R.Actual - Tangent * Tangent.Dot(R.Actual)).Size();
	return R.Error <= R.Tolerance;
}
} // namespace
bool Project(TConstArrayView<double> W, TConstArrayView<double> In, TConstArrayView<Hard::FLinearRow> Eq,
             TConstArrayView<Hard::FLinearRow> Bound, TConstArrayView<FTarget> Targets, int32 Budget, FResult &Out,
             bool CarryThrough)
{
	using namespace Hard;
	const double Start = FPlatformTime::Seconds();
	const int N = In.Num();
	if ((W.Num() != N && W.Num() != N * N) || Budget < 0)
		return false;
	for (double Value : W)
		if (!FMath::IsFinite(Value))
			return false;
	for (double Value : In)
		if (!FMath::IsFinite(Value))
			return false;
	for (const auto &T : Targets)
	{
		if (!FMath::IsFinite(T.Weight) || T.Weight < 0. || !FMath::IsFinite(T.Units) || T.Units <= 0. ||
		    !FMath::IsFinite(T.Tolerance) || T.Tolerance < 0. || T.Desired.ContainsNaN() || T.Drift.ContainsNaN())
			return false;
		for (const auto &Axis : T.K)
			for (auto C : Axis)
				if (C.Column < 0 || C.Column >= N || !FMath::IsFinite(C.Value))
					return false;
	}
	FResult R;
	R.Columns = N;
	R.Equalities = Eq.Num();
	R.Boundaries = Bound.Num();
	auto Finish = [&](EStatus S) {
		R.Status = S;
		R.Milliseconds = (FPlatformTime::Seconds() - Start) * 1000.;
		Out = MoveTemp(R);
		return true;
	};
	TArray<FLinearRow> Rows;
	Rows.Append(Eq.GetData(), Eq.Num());
	Rows.Append(Bound.GetData(), Bound.Num());
	for (const auto &L : Rows)
	{
		for (auto C : L.A)
			if (C.Column < 0 || C.Column >= N || !FMath::IsFinite(C.Value))
				return false;
		if (!FMath::IsFinite(L.B))
			return false;
		if (L.A.IsEmpty() && !Fits(L, In))
			return Finish(EStatus::HardConflict);
	}
	TArray<double> X(In);
	FRowSpace Space;
	if (!Eq.IsEmpty() && N)
	{
		Space = Reveal(N, Eq);
		R.Rank = Space.Independent.Num();
		if (Space.MaxDefect > 1e-7)
		{
			// A contradiction is certified by an equality combination with a zero left side.
			for (const int Bad : Space.Redundant)
			{
				FTarget T;
				T.K[0] = Eq[Bad].A;
				double Max;
				TArray<FLinearRow> Independent;
				for (int J : Space.Independent)
					Independent.Add(Eq[J]);
				if (ProveBound(Independent, Space.Particular, T, FVector::XAxisVector, Max) &&
				    FMath::Abs(Max - Eq[Bad].B) > 1e-7 * (1. + FMath::Abs(Max)))
					return Finish(EStatus::HardConflict);
			}
			return Finish(EStatus::SearchExhausted);
		}
		if (!Fits(Eq, X))
		{
			for (int K = 0; K < N; ++K)
				X[K] -= Space.Particular[K];
			Space.ProjectNull(X);
			for (int K = 0; K < N; ++K)
				X[K] += Space.Particular[K];
		}
	}
	if (!Fits(Bound, X))
	{
		// One common slack gives phase I a feasible start. Hard rows are checked again after removing it.
		TArray<FLinearRow> Phase = Rows;
		double Slack = 0.;
		for (int J = Eq.Num(); J < Phase.Num(); ++J)
		{
			auto &B = Phase[J];
			if (!Fits(B, X) && !Eq.IsEmpty())
			{
				FTarget T;
				T.K[0] = B.A;
				double Max;
				if (ProveBound(Eq, X, T, FVector::XAxisVector, Max) && Max < B.B - 1.e-7)
					return Finish(EStatus::HardConflict);
			}
			Slack = FMath::Max(Slack, B.B - Dot(B.A, X));
			B.A.Add({N, 1.});
		}
		Phase.Add({{{N, 1.}}, 0.});
		TArray<double> D, F;
		D.Init(1.e-8, N + 1);
		D[N] = 1.;
		F.SetNumZeroed(N + 1);
		for (int K = 0; K < N; ++K)
			F[K] = -D[K] * X[K];
		F[N] = 1.;
		X.Add(Slack);
		FQPSolution Q;
		const auto Status = ActiveSet(D, F, Phase, X, Budget, Q);
		R.Factors += Q.Factorizations;
		R.Changes += Q.Changes;
		if (Status == EQP::Invalid || Q.X.Num() != N + 1)
			return Finish(EStatus::SearchExhausted);
		X = MoveTemp(Q.X);
		X.SetNum(N);
		if (!Fits(Rows, X))
			return Finish(EStatus::SearchExhausted);
	}
	auto Minimize = [&](TConstArrayView<double> H, TConstArrayView<double> F) {
		FQPSolution Q;
		auto Status = ActiveSet(H, F, Rows, X, Budget, Q);
		R.Factors += Q.Factorizations;
		R.Changes += Q.Changes;
		if (Status != EQP::Invalid && Q.X.Num() == N && Fits(Rows, Q.X))
			X = MoveTemp(Q.X);
		return Status == EQP::Optimal;
	};
	if (!Fits(Rows, In) && N)
	{
		TArray<double> F;
		F.SetNumZeroed(N);
		for (int I = 0; I < N; ++I)
			for (int J = 0; J < N; ++J)
				F[I] -= Matrix(W, N, I, J) * In[J];
		if (!Minimize(W, F))
		{
			R.HardVelocity = R.Velocity = X;
			return Finish(EStatus::SearchExhausted);
		}
	}
	R.HardVelocity = X;
	double Weight = 0.;
	bool Need = false, Missing = false;
	for (const auto &T : Targets)
	{
		auto &C = R.Channels.AddDefaulted_GetRef();
		const bool Hit = Read(T, X, C);
		if (!T.Covered)
		{
			Missing = true;
			continue;
		}
		Weight += T.Weight;
		Need |= !Hit && T.Weight > 0.;
	}
	bool Solved = true;
	if (N && Need && Weight > 0. && !CarryThrough)
	{
		TArray<double> H, F;
		H.SetNumZeroed(N * N);
		F.SetNumZeroed(N);
		for (const auto &T : Targets)
			if (T.Covered && T.Weight > 0.)
				for (int A = 0; A < 3; ++A)
					for (auto U : T.K[A])
					{
						const double Wu = T.Weight / Weight * U.Value;
						F[U.Column] += Wu * (T.Drift[A] - T.Desired[A]);
						for (auto V : T.K[A])
							H[U.Column * N + V.Column] += Wu * V.Value;
					}
		double MaxK = 1., MaxW = 1e-12;
		for (int K = 0; K < N; ++K)
		{
			MaxK = FMath::Max(MaxK, H[K * N + K]);
			MaxW = FMath::Max(MaxW, Matrix(W, N, K, K));
		}
		const double Lambda = 1e-6 * MaxK / MaxW;
		for (int I = 0; I < N; ++I)
			for (int J = 0; J < N; ++J)
			{
				const double A = Lambda * Matrix(W, N, I, J);
				H[I * N + J] += A;
				F[I] -= A * R.HardVelocity[J];
			}
		Solved = Minimize(H, F);
	}
	R.Velocity = X;
	for (int I = 0; I < Targets.Num(); ++I)
	{
		const auto &T = Targets[I];
		auto &C = R.Channels[I];
		if (!Read(T, X, C) && C.Covered && !C.Desired.IsNearlyZero())
		{
			double Max;
			if (ProveBound(Rows, X, T, C.Desired.GetSafeNormal(), Max))
				C.AlongMaximum = Max * T.Units;
		}
	}
	return Finish(!Solved ? EStatus::SearchExhausted : Missing ? EStatus::MissingDerivative : EStatus::Feasible);
}
} // namespace UE::UAI::BoneAuthoring::Solve::Velocity
