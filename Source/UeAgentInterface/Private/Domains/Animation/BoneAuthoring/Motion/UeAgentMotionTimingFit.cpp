#include "Domains/Animation/BoneAuthoring/Motion/UeAgentMotionTimingFit.h"

namespace UE::UAI::BoneAuthoring::Motion
{
namespace
{
constexpr double Tol = 1e-9;
struct FRow
{
	int32 I = 0, J = 0;
	double A = 0, B = 0, C = 0;
	bool Equality = false;
	double Dot(const TArray<double> &X) const
	{
		return A * X[I] + B * X[J];
	}
};
struct FInterval
{
	double Lo = 0, Hi = 1;
};
using FPoly = TArray<FVector2D, TInlineAllocator<12>>;
void Clip(FPoly &P, double A, double B, double C)
{
	if (P.IsEmpty())
		return;
	FPoly Out;
	auto Last = P.Last();
	double DL = A * Last.X + B * Last.Y - C;
	for (const auto &Next : P)
	{
		const double DN = A * Next.X + B * Next.Y - C;
		if ((DL < -Tol) != (DN < -Tol))
		{
			const double T = FMath::Clamp(DL / (DL - DN), 0., 1.);
			Out.Add(Last + T * (Next - Last));
		}
		if (DN >= -Tol)
			Out.Add(Next);
		Last = Next;
		DL = DN;
	}
	P = MoveTemp(Out);
}
bool Seed(const TArray<FSpeedBoundary> &E, const TArray<TArray<FRow>> &Rows, const TArray<double> &Pref,
          TArray<double> &X, int32 &Bad)
{
	TArray<FInterval> Boxes;
	Boxes.SetNum(E.Num());
	for (int32 I = 0; I < E.Num(); ++I)
		if (E[I].FixedSpeed)
			Boxes[I] = {Pref[I], Pref[I]};
	for (int32 I = 0; I < Rows.Num(); ++I)
	{
		FInterval A = Boxes[I], B = Boxes[I + 1];
		FPoly P{FVector2D(A.Lo, B.Lo), FVector2D(A.Hi, B.Lo), FVector2D(A.Hi, B.Hi), FVector2D(A.Lo, B.Hi)};
		for (const auto &R : Rows[I])
		{
			Clip(P, R.A, R.B, R.C);
			if (R.Equality)
				Clip(P, -R.A, -R.B, -R.C);
			if (P.IsEmpty())
			{
				Bad = I;
				return false;
			}
		}
		B = {P[0].Y, P[0].Y};
		for (auto V : P)
		{
			B.Lo = FMath::Min(B.Lo, V.Y);
			B.Hi = FMath::Max(B.Hi, V.Y);
		}
		Boxes[I + 1] = B;
	}
	X = Pref;
	X.Last() = FMath::Clamp(Pref.Last(), Boxes.Last().Lo, Boxes.Last().Hi);
	for (int32 I = Rows.Num() - 1; I >= 0; --I)
	{
		auto Box = Boxes[I];
		auto Bound = [&](double A, double B, double C) {
			if (A > 1e-15)
				Box.Lo = FMath::Max(Box.Lo, (C - B * X[I + 1]) / A);
			if (A < -1e-15)
				Box.Hi = FMath::Min(Box.Hi, (C - B * X[I + 1]) / A);
		};
		for (const auto &R : Rows[I])
		{
			Bound(R.A, R.B, R.C);
			if (R.Equality)
				Bound(-R.A, -R.B, -R.C);
		}
		if (Box.Lo > Box.Hi + 1e-7)
		{
			Bad = I;
			return false;
		}
		X[I] = FMath::Clamp(Pref[I], Box.Lo, FMath::Max(Box.Lo, Box.Hi));
	}
	return true;
}
double Dot(const TArray<double> &A, const TArray<double> &B)
{
	double R = 0.;
	for (int32 I = 0; I < A.Num(); ++I)
		R += A[I] * B[I];
	return R;
}
bool Project(const TArray<FRow> &Rows, const TArray<double> &Pref, TArray<double> &X)
{
	// Project the preferred speeds onto the feasible active rows. Rows touch at most two adjacent speeds.
	TArray<int32> Active;
	TBitArray<> In(false, Rows.Num());
	for (int32 I = 0; I < Rows.Num(); ++I)
		if (Rows[I].Equality)
		{
			Active.Add(I);
			In[I] = true;
		}
	for (int32 Pass = 0; Pass < 16 + 8 * (Rows.Num() + Pref.Num()); ++Pass)
	{
		TArray<TArray<double>> Q, R;
		TArray<int32> Independent;
		for (const int32 Index : Active)
		{
			const auto &Row = Rows[Index];
			TArray<double> V;
			V.Init(0., X.Num());
			V[Row.I] += Row.A;
			V[Row.J] += Row.B;
			TArray<double> Co;
			for (const auto &U : Q)
			{
				const double D = Dot(U, V);
				Co.Add(D);
				for (int32 J = 0; J < V.Num(); ++J)
					V[J] -= D * U[J];
			}
			const double L = FMath::Sqrt(Dot(V, V));
			if (L < 1e-10)
				continue;
			Co.Add(L);
			for (auto &A : V)
				A /= L;
			Q.Add(MoveTemp(V));
			R.Add(MoveTemp(Co));
			Independent.Add(Index);
		}
		TArray<double> G, P;
		G.SetNumUninitialized(X.Num());
		for (int32 I = 0; I < X.Num(); ++I)
			G[I] = X[I] - Pref[I];
		P = G;
		for (auto &A : P)
			A = -A;
		for (const auto &U : Q)
		{
			const double D = Dot(U, P);
			for (int32 J = 0; J < P.Num(); ++J)
				P[J] -= D * U[J];
		}
		if (Dot(P, P) < 1e-19)
		{
			TArray<double> Lambda;
			Lambda.Init(0., Q.Num());
			int32 Remove = INDEX_NONE;
			double Worst = -1e-9;
			for (int32 I = Q.Num() - 1; I >= 0; --I)
			{
				double D = Dot(Q[I], G);
				for (int32 J = I + 1; J < Q.Num(); ++J)
					D -= R[J][I] * Lambda[J];
				Lambda[I] = D / R[I][I];
				if (!Rows[Independent[I]].Equality && Lambda[I] < Worst)
				{
					Worst = Lambda[I];
					Remove = Independent[I];
				}
			}
			if (Remove == INDEX_NONE)
				return true;
			Active.RemoveSingle(Remove);
			In[Remove] = false;
			// Dependent tight inequalities can become independent after a release.
			for (int32 J = Active.Num() - 1; J >= 0; --J)
				if (!Rows[Active[J]].Equality && !Independent.Contains(Active[J]))
				{
					In[Active[J]] = false;
					Active.RemoveAt(J);
				}
			continue;
		}
		double Step = 1.;
		int32 Hit = INDEX_NONE;
		for (int32 I = 0; I < Rows.Num(); ++I)
		{
			if (In[I])
				continue;
			const auto &Row = Rows[I];
			const double D = Row.Dot(P);
			if (D >= -1e-12)
				continue;
			const double Bound = FMath::Max(0., Row.Dot(X) - Row.C) / (-D);
			if (Bound < Step)
			{
				Step = Bound;
				Hit = I;
			}
		}
		for (int32 I = 0; I < X.Num(); ++I)
			X[I] += Step * P[I];
		if (Hit != INDEX_NONE)
		{
			In[Hit] = true;
			Active.Add(Hit);
		}
	}
	return false;
}
} // namespace
bool FitBetaEdges(TArray<FSpeedBoundary> &E, double Up, double Down, double Ia, double Ib, TOptional<double> Peak,
                  int32 &Bad, FString &Why, TConstArrayView<FEdgeBound> Bounds)
{
	const double W = 1. - Up - Down + Up * Ia + Down * (1. - Ib), L = Up * (1. - Ia), R = Down * Ib;
	double Scale = 0;
	for (int32 I = 0; I + 1 < E.Num(); ++I)
		Scale = FMath::Max(Scale, (E[I + 1].Arc - E[I].Arc) / ((E[I + 1].Seconds - E[I].Seconds) * W));
	if (!FMath::IsFinite(Scale) || !(W > 0))
	{
		Why = TEXT("Invalid phase area.");
		return false;
	}
	if (Scale == 0)
	{
		if (Peak && *Peak > 0)
		{
			Why = TEXT("A stationary action cannot reach the specified positive peak.");
			return false;
		}
		for (auto &B : E)
		{
			if (B.FixedSpeed && B.Speed > 1e-10)
			{
				Why = TEXT("A locked nonzero velocity conflicts with a stationary action.");
				return false;
			}
			B.Speed = 0.;
		}
		return true;
	}
	TArray<double> Pref;
	for (auto &B : E)
		Pref.Add(B.Speed / Scale);
	TArray<TArray<FRow>> Base;
	Base.SetNum(E.Num() - 1);
	for (int32 I = 0; I < Base.Num(); ++I)
	{
		const double Mean = (E[I + 1].Arc - E[I].Arc) / ((E[I + 1].Seconds - E[I].Seconds) * Scale);
		auto &Rows = Base[I];
		Rows.Add({I, I + 1, -(W + L), -R, -Mean});
		Rows.Add({I, I + 1, -L, -(W + R), -Mean});
		for (const auto &Extra : Bounds)
			if (Extra.Segment == I)
				Rows.Add({I, I + 1, Extra.Left, Extra.Right, Extra.Lower / Scale});
		if (Peak)
			Rows.Add({I, I + 1, L, R, Mean - W * (*Peak / Scale)});
	}
	TArray<double> Best;
	double BestCost = DBL_MAX;
	bool Stalled = false;
	for (int32 Hit = Peak ? 0 : INDEX_NONE; Hit < (Peak ? Base.Num() : 0); ++Hit)
	{
		if (Hit >= 0)
			Base[Hit].Last().Equality = true;
		TArray<double> X;
		int32 Where = 0;
		if (Seed(E, Base, Pref, X, Where))
		{
			TArray<FRow> All;
			for (int32 I = 0; I < E.Num(); ++I)
			{
				All.Add({I, I, 1., 0., 0.});
				if (E[I].FixedSpeed)
					All.Add({I, I, 1., 0., Pref[I], true});
			}
			for (const auto &Block : Base)
				All.Append(Block);
			if (Project(All, Pref, X))
			{
				bool Pass = true;
				for (const auto &Row : All)
				{
					const double D = Row.Dot(X) - Row.C;
					Pass &= D >= -1e-7 && (!Row.Equality || FMath::Abs(D) <= 1e-7);
				}
				double Cost = 0.;
				for (int32 I = 0; I < X.Num(); ++I)
					Cost += FMath::Square(X[I] - Pref[I]);
				if (Pass && Cost < BestCost - 1e-14)
				{
					Best = MoveTemp(X);
					BestCost = Cost;
				}
			}
			else
				Stalled = true;
		}
		else
			Bad = Where;
		if (Hit >= 0)
			Base[Hit].Last().Equality = false;
	}
	if (Best.IsEmpty())
	{
		Why = Stalled ? TEXT("Closest-speed active-set did not converge within tolerance.")
		              : TEXT("The locked shared velocities, interval distances and requested peak have no feasible "
		                     "intersection.");
		return false;
	}
	for (int32 I = 0; I < E.Num(); ++I)
		E[I].Speed = FMath::Max(0., Best[I] * Scale);
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Motion
