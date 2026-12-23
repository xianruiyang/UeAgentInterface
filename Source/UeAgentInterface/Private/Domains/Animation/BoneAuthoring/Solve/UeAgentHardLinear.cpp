#include "Domains/Animation/BoneAuthoring/Solve/UeAgentHardLinear.h"
#include <algorithm>
#include <vector>
THIRD_PARTY_INCLUDES_START
#include <Eigen/QR>
#include <Eigen/Cholesky>
THIRD_PARTY_INCLUDES_END

namespace UE::UAI::BoneAuthoring::Solve::Hard
{
namespace
{
using Mat = Eigen::MatrixXd;
using Vec = Eigen::VectorXd;
struct FFactor
{
	std::vector<int> Ids;
	Mat Q, R;
	int Rank() const
	{
		return int(Ids.size());
	}
};
Mat Dense(int32 N, TConstArrayView<FLinearRow> Rows)
{
	Mat A = Mat::Zero(Rows.Num(), N);
	for (int32 I = 0; I < Rows.Num(); ++I)
		for (auto C : Rows[I].A)
			if (C.Column >= 0 && C.Column < N)
				A(I, C.Column) += C.Value;
	return A;
}
FFactor Factor(const Mat &A, const TArray<int32> &Active, TConstArrayView<FLinearRow> Rows, double Tol, bool NeedComplement=true)
{
	const int N = int(A.cols());
	FFactor Result;
	if (NeedComplement) Result.Q = Mat::Identity(N, N);
	else Result.Q.resize(N, 0);
	if (!N || Active.IsEmpty())
		return Result;
	// Reserve the equality row space before pivoting projected active inequalities.
	for (bool Equality : {true, false})
	{
		std::vector<int> Index;
		for (int I : Active)
			if (Rows[I].Equality == Equality)
				Index.push_back(I);
		const int Old = Result.Rank();
		if (Index.empty() || Old == N)
			continue;
		Mat Normals(N, int(Index.size()));
		for (int J = 0; J < int(Index.size()); ++J)
			Normals.col(J) = A.row(Index[J]).transpose();
		if (Old)
		{
			const Mat Projection = Result.Q.leftCols(Old) * (Result.Q.leftCols(Old).transpose() * Normals);
			Normals -= Projection;
		}
		Eigen::ColPivHouseholderQR<Mat> Pivot(Normals);
		Pivot.setThreshold(Tol);
		for (int J = 0; J < Pivot.rank(); ++J)
		{
			const int Id = Index[Pivot.colsPermutation().indices()[J]];
			if (std::abs(Pivot.matrixR()(J, J)) > Tol)
				Result.Ids.push_back(Id);
		}
		if (Result.Rank() == Old)
			continue;
		Mat Independent(N, Result.Rank());
		for (int J = 0; J < Result.Rank(); ++J)
			Independent.col(J) = A.row(Result.Ids[J]).transpose();
		Eigen::HouseholderQR<Mat> QR(Independent);
		Result.Q = QR.householderQ() * Mat::Identity(N, NeedComplement ? N : Result.Rank());
		Result.R = QR.matrixQR().topRows(Result.Rank()).template triangularView<Eigen::Upper>();
	}
	return Result;
}
void Normalize(Mat &A, Vec &B)
{
	for (int I = 0; I < A.rows(); ++I)
	{
		const double Norm = A.row(I).norm();
		if (Norm > 1.e-14)
		{
			A.row(I) /= Norm;
			B[I] /= Norm;
		}
	}
}
TArray<double> Array(const Vec &X)
{
	TArray<double> A;
	if (X.size())
		A.Append(X.data(), int32(X.size()));
	return A;
}
} // namespace
void FRowSpace::ProjectNull(TArray<double> &D) const
{
	for (const auto &Q : RowBasis)
	{
		double C = 0.;
		for (int I = 0; I < D.Num(); ++I)
			C += Q[I] * D[I];
		for (int I = 0; I < D.Num(); ++I)
			D[I] -= C * Q[I];
	}
}
FRowSpace Reveal(int32 N, TConstArrayView<FLinearRow> Rows, double Tol)
{
	FRowSpace F;
	Mat Original = Dense(N, Rows), A = Original;
	Vec B(Rows.Num());
	TArray<int32> Active;
	for (int I = 0; I < Rows.Num(); ++I)
	{
		B[I] = Rows[I].B;
		Active.Add(I);
	}
	Normalize(A, B);
	auto QR = Factor(A, Active, Rows, Tol);
	Vec X = Vec::Zero(N);
	if (QR.Rank())
	{
		Vec Bi(QR.Rank());
		for (int J = 0; J < QR.Rank(); ++J)
		{
			const int Id = QR.Ids[J];
			F.Independent.Add(Id);
			Bi[J] = B[Id];
			F.RowBasis.Add(Array(QR.Q.col(J)));
		}
		X = QR.Q.leftCols(QR.Rank()) * QR.R.transpose().template triangularView<Eigen::Lower>().solve(Bi);
	}
	F.Particular = Array(X);
	for (int I = 0; I < Rows.Num(); ++I)
	{
		if (!F.Independent.Contains(I))
			F.Redundant.Add(I);
		F.MaxDefect = FMath::Max(F.MaxDefect, FMath::Abs(Original.row(I).dot(X) - Rows[I].B));
	}
	return F;
}
EQP ActiveSet(TConstArrayView<double> Hessian, TConstArrayView<double> Linear, TConstArrayView<FLinearRow> Rows,
              TConstArrayView<double> Start, int32 MaxChanges, FQPSolution &Out)
{
	const int N = Linear.Num();
	if (N < 1 || Start.Num() != N || (Hessian.Num() != N && Hessian.Num() != N * N))
		return EQP::Invalid;
	// Projection onto the active tangent in the Euclidean metric has
	// reduced Hessian Z' I Z = I. Z is the orthonormal complement from
	// the same rank-revealing QR, including dependent active constraints.
	const bool Euclidean = Hessian.Num() == N && !Hessian.ContainsByPredicate([](double D) { return D != 1.; });
	Mat H;
	if (!Euclidean) H.resize(N, N);
	if (!Euclidean && Hessian.Num() == N)
	{
		H.setZero();
		for (int I = 0; I < N; ++I)
			H(I, I) = Hessian[I];
	}
	else if (!Euclidean)
		for (int I = 0; I < N; ++I)
			for (int J = 0; J < N; ++J)
				H(I, J) = Hessian[I * N + J];
	const Vec F = Eigen::Map<const Vec>(Linear.GetData(), N);
	Vec X = Eigen::Map<const Vec>(Start.GetData(), N);
	Mat A = Dense(N, Rows);
	Vec B(Rows.Num());
	for (int I = 0; I < Rows.Num(); ++I)
		B[I] = Rows[I].B;
	if (!H.allFinite() || !A.allFinite() || !F.allFinite() || !B.allFinite() || !X.allFinite())
		return EQP::Invalid;
	Normalize(A, B);
	TArray<int32> Active;
	TBitArray<> In(false, Rows.Num());
	const Vec InitialSlack = A * X - B;
	for (int I = 0; I < Rows.Num(); ++I)
	{
		if (InitialSlack[I] < -1e-8 || (Rows[I].Equality && FMath::Abs(InitialSlack[I]) > 1e-8))
			return EQP::Invalid;
		if (Rows[I].Equality || InitialSlack[I] <= 1e-10)
		{
			Active.Add(I);
			In[I] = true;
		}
	}
	FQPSolution R;
	FFactor QR;
	Eigen::LDLT<Mat> LDLT;
	bool Dirty = true;
	for (int Pass = 0; Pass <= 2 * MaxChanges + 2 && R.Changes <= MaxChanges; ++Pass)
	{
		if (Dirty)
		{
			QR = Factor(A, Active, Rows, 1e-10, !Euclidean);
			++R.Factorizations;
			if (QR.Rank() < N && !Euclidean)
			{
				const auto Z = QR.Q.rightCols(N - QR.Rank());
				LDLT.compute(Z.transpose() * H * Z);
				if (LDLT.info() != Eigen::Success || !LDLT.isPositive())
					return EQP::Invalid;
			}
			Dirty = false;
		}
		else
			++R.Reuses;
		const int Rank = QR.Rank();
		R.Rank = Rank;
		R.Redundant = Active.Num() - Rank;
		const Vec Grad = Euclidean ? Vec(X + F) : Vec(H * X + F);
		Vec P = Vec::Zero(N);
		if (Rank < N)
		{
			if (Euclidean)
			{
				// The active and free subspaces are orthogonal. A thin Q
				// suffices for both this projection and the multipliers.
				P = -Grad;
				if (Rank) P.noalias() += QR.Q * (QR.Q.transpose() * Grad);
			}
			else
			{
				const auto Z = QR.Q.rightCols(N - Rank);
				P = -Z * LDLT.solve(Z.transpose() * Grad);
			}
		}
		if (!P.allFinite())
			return EQP::Invalid;
		if (P.lpNorm<Eigen::Infinity>() <= 1e-10 * (1. + X.lpNorm<Eigen::Infinity>()))
		{
			int Remove = INDEX_NONE;
			double Worst = -1e-10 * (1. + Grad.norm());
			if (Rank)
			{
				const Vec Mult =
				    QR.R.template triangularView<Eigen::Upper>().solve(QR.Q.leftCols(Rank).transpose() * Grad);
				for (int J = 0; J < Rank; ++J)
				{
					int I = QR.Ids[J];
					if (!Rows[I].Equality && Mult[J] < Worst)
					{
						Worst = Mult[J];
						Remove = I;
					}
				}
			}
			if (Remove == INDEX_NONE)
			{
				R.X = Array(X);
				Out = MoveTemp(R);
				return EQP::Optimal;
			}
			if (R.Changes == MaxChanges)
				break;
			Active.RemoveSingle(Remove);
			In[Remove] = false;
			// Clear dependent inequalities before release so an equivalent row can reblock along the actual direction.
			for (int J = Active.Num() - 1; J >= 0; --J)
			{
				int I = Active[J];
				if (!Rows[I].Equality && std::find(QR.Ids.begin(), QR.Ids.end(), I) == QR.Ids.end())
				{
					Active.RemoveAt(J);
					In[I] = false;
				}
			}
		}
		else
		{
			double Alpha = 1.;
			int Hit = INDEX_NONE;
			for (int I = 0; I < Rows.Num(); ++I)
				if (!In[I])
				{
					const double Slope = A.row(I).dot(P);
					if (Slope < -1e-12)
					{
						double Limit = FMath::Max(0., A.row(I).dot(X) - B[I]) / -Slope;
						if (Limit < Alpha)
						{
							Alpha = Limit;
							Hit = I;
						}
					}
				}
			X += Alpha * P;
			if (Hit != INDEX_NONE)
			{
				if (R.Changes == MaxChanges)
					break;
				Active.Add(Hit);
				In[Hit] = true;
			}
			else
				continue;
		}
		Dirty = true;
		++R.Changes;
	}
	R.X = Array(X);
	Out = MoveTemp(R);
	return EQP::IterationLimit;
}
// H = J' W J + d I. For an articulated tree each point couples only
// coordinates on its path to the root. Eliminate later (usually distal)
// columns first, keeping every fill entry, including very small ones.
// The right sides undergo the same elimination. Only a_i H^-1 a_i'
// is needed, so we accumulate the squared components at each pivot.
static bool SparseDual(TConstArrayView<double> Metric, int32 N, TConstArrayView<FLinearRow> Rows, TArray<double>& Norms)
{
	const int M = Rows.Num();
	if (N < 24 || M > N || int64(M) * N > MAX_int32) return false;
	double Largest = 0.;
	for (int I = 0; I < N; ++I)
		Largest = FMath::Max(Largest, Metric[I*N+I]);
	const double Floor = FMath::Max(1.e-12 * Largest, std::numeric_limits<double>::min());
	TArray<double> H(Metric.GetData(), Metric.Num()), Y;
	Y.Init(0., N * M);
	for (int J = 0; J < M; ++J)
		for (const auto& C : Rows[J].A)
			if (C.Column >= 0 && C.Column < N)
				Y[C.Column*M+J] += C.Value;
	TArray<int,TInlineAllocator<64>> Adjacent;
	TArray<double> Squared;
	Squared.Init(0., M);
	for (int I = N-1; I >= 0; --I)
	{
		double* L = H.GetData() + I*N;
		if (!(L[I] > Floor) || !FMath::IsFinite(L[I])) return false;
		const double Inv = 1. / L[I];
		Adjacent.Reset();
		for (int K = 0; K < I; ++K)
			if (L[K] != 0.) Adjacent.Add(K);
		// A dense or badly scaled chart is better served by pivoted LDLT.
		if (Adjacent.Num() > 64 && 2*Adjacent.Num() > N) return false;
		const double* Z = M ? Y.GetData() + I*M : nullptr;
		for (int J = 0; J < M; ++J) Squared[J] += Z[J]*Z[J]*Inv;
		for (int P = 0; P < Adjacent.Num(); ++P)
		{
			const int K = Adjacent[P];
			const double A = L[K] * Inv;
			double* Row = H.GetData() + K*N;
			for (int Q = 0; Q <= P; ++Q)
			{
				const int Col = Adjacent[Q];
				Row[Col] -= A * L[Col];
			}
			for (int J = 0; J < M; ++J) Y[K*M+J] -= A * Z[J];
		}
	}
	for (double& S : Squared)
	{
		if (!FMath::IsFinite(S)) return false;
		S = FMath::Sqrt(S);
	}
	Norms = MoveTemp(Squared);
	return true;
}

bool DualNorms(TConstArrayView<double> Metric, int32 N, TConstArrayView<FLinearRow> Rows, TArray<double> &Norms)
{
	if (Metric.Num() != N * N || N <= 0)
		return false;
	if (SparseDual(Metric, N, Rows, Norms)) return true;
	using RowMatrix = Eigen::Matrix<double, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor>;
	const Eigen::Map<const RowMatrix> H(Metric.GetData(), N, N);
	Eigen::LDLT<Mat> Factor(H);
	if (Factor.info() != Eigen::Success || !Factor.isPositive())
		return false;
	if (Rows.IsEmpty())
	{
		Norms.Reset();
		return true;
	}
	const Mat A = Dense(N, Rows);
	// Only the diagonal A H^-1 A' is requested. With P H P' = L D L'
	// its entries are the weighted norms of L^-1 P A'. Retain the
	// original solve for a singular or numerically exceptional factor.
	if (Factor.vectorD().minCoeff() > std::numeric_limits<double>::min())
	{
		Mat Y = Factor.transpositionsP() * A.transpose();
		Factor.matrixL().solveInPlace(Y);
		Norms.Reset(Rows.Num());
		for (int J = 0; J < Rows.Num(); ++J)
		{
			const auto Column = Y.col(J);
			const double Squared = Column.dot(Column.cwiseQuotient(Factor.vectorD()));
			if (!FMath::IsFinite(Squared)) break;
			Norms.Add(FMath::Sqrt(FMath::Max(0., Squared)));
		}
		if (Norms.Num() == Rows.Num()) return true;
	}
	const Mat Solution = Factor.solve(A.transpose());
	if (!Solution.allFinite())
		return false;
	Norms.Reset(Rows.Num());
	for (int J = 0; J < Rows.Num(); ++J)
		Norms.Add(FMath::Sqrt(FMath::Max(0., A.row(J).dot(Solution.col(J)))));
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Solve::Hard
