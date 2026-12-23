#include "Domains/Animation/BoneAuthoring/Solve/UeAgentHardDomain.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneSteps.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentJointProjection.h"
#include <cmath>

namespace UE::UAI::BoneAuthoring::Solve::Hard
{
namespace
{
struct FLocalRow
{
	FLinearRow Linear;
	int32 Multiplicity = 1;
};
bool Equivalent(const FLinearRow &A, const FLinearRow &B)
{
	if (A.Equality != B.Equality || A.A.Num() != B.A.Num() || A.A.IsEmpty())
		return false;
	const double Sign = A.Equality && A.A[0].Value * B.A[0].Value < 0. ? -1. : 1.;
	if (!FMath::IsNearlyEqual(A.B, Sign * B.B, 1e-10))
		return false;
	for (int I = 0; I < A.A.Num(); ++I)
		if (A.A[I].Column != B.A[I].Column || !FMath::IsNearlyEqual(A.A[I].Value, Sign * B.A[I].Value, 1e-10))
			return false;
	return true;
}
// Use the exact contact row space when only a planted anchor is outside tolerance.
bool ContactCorrection(const FEvaluation &Evaluation, int32 Group, TConstArrayView<int32> Columns, double Trust,
                       TArray<double> &Step)
{
	if (!Evaluation.Uncovered.IsEmpty() || !Evaluation.Proofs.IsEmpty())
		return false;
	for (const auto &Row : Evaluation.Rows)
		if (Row.Group == Group && Row.Violation() > 1. &&
		    (!Row.Equality || Row.Goal == INDEX_NONE || Row.Jacobian.IsEmpty()))
			return false;

	TMap<int32, int32> Local;
	for (int32 K = 0; K < Columns.Num(); ++K)
		Local.Add(Columns[K], K);
	TArray<FLinearRow> Equalities;
	for (const auto &Row : Evaluation.Rows)
	{
		if (Row.Group != Group || !Row.Equality || Row.Jacobian.IsEmpty())
			continue;
		auto &C = Equalities.AddDefaulted_GetRef();
		C.Equality = true;
		C.B = -Row.Normalized();
		for (auto A : Row.Jacobian)
		{
			const int32 *Index = Local.Find(A.Column);
			if (!Index)
				return false;
			C.A.Add({*Index, A.Value / Row.Tolerance});
		}
	}
	if (Equalities.IsEmpty())
		return false;
	auto Space = Reveal(Columns.Num(), Equalities);
	if (Space.Independent.IsEmpty() || Space.MaxDefect > 1.) return false;
	double Size = 0.;
	for (double X : Space.Particular)
	{
		if (!FMath::IsFinite(X)) return false;
		Size = FMath::Max(Size, FMath::Abs(X));
	}
	if (Size > Trust) for (auto& X : Space.Particular) X *= Trust / Size;
	Step = MoveTemp(Space.Particular);
	return true;
}
struct FStep
{
	TArray<int32> Columns;
	TArray<double> Delta;
	int Changes = 0, Rank = 0, Redundant = 0;
};
FStep RestorationStep(const FEvaluation &E, int Group, double Trust, double Damping, int MaxChanges)
{
	FStep Step;
	TArray<FLocalRow> Filtered;
	TSet<int32> Variables;
	for (int I = 0; I < E.Rows.Num(); ++I)
	{
		const auto &R = E.Rows[I];
		if (R.Group != Group || R.Jacobian.IsEmpty())
			continue;
		FLinearRow Row;
		Row.Equality = R.Equality;
		Row.Source = I;
		Row.B = -R.Normalized();
		double Radius = 0.;
		for (auto C : R.Jacobian)
		{
			C.Value /= R.Tolerance;
			Radius += Trust * FMath::Abs(C.Value);
			Row.A.Add(C);
		}
		if (!Row.Equality && R.Normalized() > Radius + 1.)
			continue;
		Row.A.Sort([](auto &A, auto &B) { return A.Column < B.Column; });
		if (auto *Dup = Filtered.FindByPredicate([&](const auto &X) { return Equivalent(X.Linear, Row); }))
		{
			++Dup->Multiplicity;
			continue;
		}
		for (auto C : Row.A)
			Variables.Add(C.Column);
		Filtered.Add({MoveTemp(Row), 1});
	}
	Step.Columns = Variables.Array();
	Step.Columns.Sort();
	const int N = Step.Columns.Num(), M = Filtered.Num();
	if (!N || !M)
		return Step;
	TMap<int32, int32> Map;
	for (int K = 0; K < N; ++K)
		Map.Add(Step.Columns[K], K);
	const int Total = N + M;
	TArray<double> Diag, F, X;
	Diag.Init(0., Total);
	F.Init(0., Total);
	X.Init(0., Total);
	TArray<FLinearRow> Rows;
	TArray<double> Norm;
	Norm.Init(0., N);
	for (int J = 0; J < M; ++J)
	{
		auto Row = Filtered[J].Linear;
		const auto Weight = Filtered[J].Multiplicity;
		for (auto &C : Row.A)
		{
			C.Column = Map.FindChecked(C.Column);
			Norm[C.Column] += Weight * C.Value * C.Value;
		}
		const bool Eq = Row.Equality;
		Row.Equality = false;
		const int Slack = N + J;
		X[Slack] = Eq ? FMath::Abs(Row.B) : FMath::Max(0., Row.B);
		Diag[Slack] = Weight;
		Row.A.Add({Slack, 1.});
		Rows.Add(Row);
		if (Eq)
		{
			Row.B = -Row.B;
			for (auto &C : Row.A)
				if (C.Column != Slack)
					C.Value = -C.Value;
			Rows.Add(MoveTemp(Row));
		}
		Rows.Add({{{Slack, 1.}}, 0., false, J});
	}
	double MaxDiag = 1.;
	for (double D : Norm)
		MaxDiag = FMath::Max(MaxDiag, D);
	const double Rho = 1.e-6 * MaxDiag * Damping;
	for (int K = 0; K < N; ++K)
	{
		Diag[K] = Rho;
		Rows.Add({{{K, 1.}}, -Trust});
		Rows.Add({{{K, -1.}}, -Trust});
	}
	FQPSolution QP;
	const auto Status = ActiveSet(Diag, F, Rows, X, MaxChanges, QP);
	Step.Changes = QP.Changes;
	Step.Rank = QP.Rank;
	Step.Redundant = QP.Redundant;
	if (Status != EQP::Invalid && QP.X.Num() == Total)
	{
		Step.Delta.Append(QP.X.GetData(), N);
	}
	return Step;
}
using namespace Steps;
bool Better(const FEvaluation &A, const FEvaluation &B)
{
	return A.Merit < B.Merit - 1.e-12 * FMath::Max(1., B.Merit);
}
void AddStats(FRecovery &S, const FEvaluation &E)
{
	S.FK += E.FK;
	S.RuleEvaluations += E.RulesRead;
}
void FinalRank(FRecovery &R)
{
	TArray<FLinearRow> Rows;
	TSet<int32> Cols;
	for (int J = 0; J < R.Final.Rows.Num(); ++J)
	{
		const auto &H = R.Final.Rows[J];
		if (!H.Equality || H.Jacobian.IsEmpty())
			continue;
		FLinearRow L;
		L.Equality = true;
		L.Source = J;
		for (auto C : H.Jacobian)
		{
			C.Value /= H.Tolerance;
			Cols.Add(C.Column);
			L.A.Add(C);
		}
		Rows.Add(MoveTemp(L));
	}
	auto Used = Cols.Array();
	Used.Sort();
	TMap<int32, int32> Map;
	for (int J = 0; J < Used.Num(); ++J)
		Map.Add(Used[J], J);
	for (auto &L : Rows)
		for (auto &C : L.A)
			C.Column = Map.FindChecked(C.Column);
	const auto Space = Reveal(Used.Num(), Rows);
	R.QRRank = Space.Independent.Num();
	R.QRRedundant = Space.Redundant.Num();
}
} // namespace
FRecovery Recover(const FPlan &P, FGoalPose &Candidate, const FBudget &Budget, AssetEdit::FIssue &I,
                  TConstArrayView<TArray<FJointCoordinates>> Seeds)
{
	FRecovery R;
	if (&Candidate.Program != P.Program || Budget.Iterations < 0 || Budget.ActiveChanges < 0 || Budget.Halvings < 0 ||
	    !(Budget.Trust > 0.) || !FMath::IsFinite(Budget.Trust))
	{
		I = {TEXT("animation_hard_input_invalid"), TEXT("Invalid recovery program or budget."), {}};
		return R;
	}
	if (!P.SetFixed(Candidate, I))
		return R;
	TSet<int32> Used;
	for (int K = 0; K < P.Graph.Variables.Num(); ++K)
		if (P.Graph.VariableGroup[K] != INDEX_NONE &&
		    (Budget.OnlyGroup == INDEX_NONE || P.Graph.VariableGroup[K] == Budget.OnlyGroup))
			Used.Add(P.Graph.Variables[K].Field.Bone);
	auto Bones = Used.Array();
	Bones.Sort();
	const auto Original = Save(Candidate, Bones);
	auto Cancelled = [&]() {
		if (!P.CheckCancelled(I)) return false;
		Restore(Candidate, Original);
		return true;
	};
	FStored Best;
	FEvaluation BestEval;
	bool HasBest = false;
	auto Evaluate = [&](bool Jacobian, FEvaluation &E, AssetEdit::FIssue &Issue) {
		if (!P.Evaluate(Candidate, Jacobian, E, Issue, Budget.OnlyGroup))
			return false;
		AddStats(R, E);
		return true;
	};
	auto Finish = [&](EStatus Status, FString Why, FEvaluation &&E) {
		R.Status = Status;
		R.Reason = MoveTemp(Why);
		R.Final = MoveTemp(E);
		FinalRank(R);
	};
	auto Inspect = [&](FEvaluation &Current) {
		if (!Current.Proofs.IsEmpty())
		{
			Finish(EStatus::ProvenConflict, TEXT("An invariant hard condition is contradicted."), MoveTemp(Current));
			return true;
		}
		if (Current.NumericFeasible())
		{
			const bool Unknown = !Current.Uncovered.IsEmpty();
			Finish(Unknown ? EStatus::UnknownCoverage : EStatus::Feasible,
			       Unknown ? TEXT("All known numeric rows pass; required coverage is unavailable.")
			               : TEXT("All original hard rows and covered predicates pass on this candidate."),
			       MoveTemp(Current));
			return true;
		}
		return false;
	};
	for (int Seed = -1; Seed < Seeds.Num(); ++Seed)
	{
		if (Cancelled()) return R;
		if (Seed >= 0)
		{
			if (Seeds[Seed].Num() != P.Program->Skeleton.Bones.Num())
				continue;
			Restore(Candidate, Original);
			for (int K = 0; K < P.Graph.Variables.Num(); ++K)
				if (P.Graph.VariableGroup[K] != INDEX_NONE &&
				    (Budget.OnlyGroup == INDEX_NONE || P.Graph.VariableGroup[K] == Budget.OnlyGroup))
				{
					const auto &V = P.Graph.Variables[K];
					const int B = V.Field.Bone;
					auto Q = Candidate.Rules.GetPose()[B];
					const auto &S = Seeds[Seed][B];
					if (V.Field.Component == EJointComponent::Orientation)
						Q.Orientation = S.Orientation;
					else
						RuleCompiler::WriteScalar(Q, V.Field.Component, RuleCompiler::ReadScalar(S, V.Field.Component));
					Candidate.Rules.SetPose(B, Q);
				}
			if (!P.SetFixed(Candidate, I))
				return R;
		}
		double Trust = Budget.Trust, Damping = 1.;
		bool TriedContact = false;
		for (int Iter = 0; Iter <= Budget.Iterations; ++Iter)
		{
			FEvaluation Current;
			AssetEdit::FIssue Local;
			if (!Evaluate(true, Current, Local))
			{
				if (Cancelled()) return R;
				if (Seed >= 0)
					break;
				I = MoveTemp(Local);
				return R;
			}
			if (!HasBest || Better(Current, BestEval))
			{
				Best = Save(Candidate, Bones);
				BestEval = Current;
				HasBest = true;
			}
			if (Inspect(Current))
				return R;
			if (Iter == Budget.Iterations)
				break;
			++R.Iterations;
			int Group = INDEX_NONE;
			double Largest = 0.;
			for (const auto &Row : Current.Rows)
				if (Row.Group != INDEX_NONE && Row.Violation() > Largest)
				{
					Largest = Row.Violation();
					Group = Row.Group;
				}
			if (Group == INDEX_NONE)
				break;
			const auto &Island = P.Graph.Groups[Group];
			TSet<int32> Touched;
			for (int K : Island.Variables)
				Touched.Add(P.Graph.Variables[K].Field.Bone);
			auto Base = Save(Candidate, Touched.Array());
			if (!TriedContact && !P.Samples.IsEmpty())
			{
				TArray<double> Correction;
				if (ContactCorrection(Current, Group, Island.Variables, Trust, Correction))
				{
					TriedContact = true;
					FEvaluation Checked;
					AssetEdit::FIssue LocalIssue;
					++R.Trials;
					if (Move(Candidate, P.Graph, Island.Variables, Correction, 1.) &&
					    Evaluate(true, Checked, LocalIssue) && Checked.Proofs.IsEmpty() && Checked.Uncovered.IsEmpty())
					{
						// A tangent correction need not reach a curved contact
						// manifold in one step. Keep progress inside the measured
						// joint domain and recompute the normal at the new pose.
						bool Valid = true;
						if (!Checked.NumericFeasible() && Budget.OnlyGroup == INDEX_NONE &&
						    Checked.Rows.ContainsByPredicate([](const auto& Row) { return Row.Goal == INDEX_NONE && Row.Violation() > 1.; }))
						{
							auto Projected = Candidate.Rules.GetPose();
							double Error;
							auto Scratch = Candidate.Rules;
							Valid = RuleCompiler::ProjectJointLimits(Candidate.Program, Scratch, Projected, Error, LocalIssue);
							// Keep the projection local even if a derived field
							// outside this island was evaluated by the projector.
							if (Valid)
							{
								for (int B : Touched) Candidate.Rules.SetPose(B, Projected[B]);
								Valid = P.SetFixed(Candidate, LocalIssue) && Evaluate(true, Checked, LocalIssue) &&
								        Checked.Proofs.IsEmpty() && Checked.Uncovered.IsEmpty();
							}
						}
						if (Valid && Checked.NumericFeasible())
						{
							++R.ContactCorrections;
							Finish(EStatus::Feasible, TEXT("The native contact correction passes all original hard rows."),
							       MoveTemp(Checked));
							return R;
						}
						if (Valid && Better(Checked, Current) && !Checked.Rows.ContainsByPredicate(
						    [](const auto& Row) { return Row.Goal == INDEX_NONE && Row.Violation() > 1.; }))
						{
							++R.ContactCorrections;
							TriedContact = false;
							continue;
						}
					}
					Restore(Candidate, Base);
				}
			}
			if (Cancelled()) return R;
			auto Step = RestorationStep(Current, Group, Trust, Damping, Budget.ActiveChanges);
			R.ActiveChanges += Step.Changes;
			auto Trial = [&](TConstArrayView<int32> Cols, TConstArrayView<double> D, double A, FEvaluation &E) {
				if (P.StopRequested && P.StopRequested()) return false;
				Restore(Candidate, Base);
				AssetEdit::FIssue Error;
				++R.Trials;
				return Move(Candidate, P.Graph, Cols, D, A) && Evaluate(false, E, Error);
			};
			bool Accepted = false;
			FEvaluation CandidateEval;
			if (!Step.Delta.IsEmpty())
			{
				double Norm = 0.;
				for (double X : Step.Delta)
					Norm = FMath::Max(Norm, FMath::Abs(X));
				if (Norm > 1e-9)
				{
					for (int J = 0; J <= Budget.Halvings; ++J)
					{
						if (Cancelled()) return R;
						const double Alpha = std::ldexp(1., -J);
						if (!Trial(Step.Columns, Step.Delta, Alpha, CandidateEval))
							continue;
						if (Better(CandidateEval, Current))
						{
							Accepted = true;
							break;
						}
					}
				}
			}
			if (!Accepted && Budget.MaxProbeDirections > 0)
			{
				// Only probe witnessed variables. Preserve the row space of already satisfied boundaries.
				TSet<int32> Witness;
				for (const auto &H : Current.Rows)
					if (H.Group == Group && H.Violation() > 1.)
					{
						if (H.Rule != INDEX_NONE)
							Witness.Append(P.Graph.RuleVariables[H.Rule]);
						else if (H.Goal != INDEX_NONE)
							Witness.Append(P.Graph.Layout[H.Goal].Possible);
						else
							for (auto D : H.Jacobian)
								Witness.Add(D.Column);
					}
				auto Try = Witness.Array();
				Try.Sort();
				const auto &Cols = Island.Variables;
				TMap<int, int> LocalCols;
				for (int K = 0; K < Cols.Num(); ++K)
					LocalCols.Add(Cols[K], K);
				TArray<FLinearRow> Protect;
				for (const auto &H : Current.Rows)
					if (H.Group == Group && H.Violation() <= 1. && (H.Equality || H.Normalized() <= 1.))
					{
						FLinearRow A;
						A.Equality = true;
						for (auto C : H.Jacobian)
							if (const int *K = LocalCols.Find(C.Column))
							{
								C.Column = *K;
								A.A.Add(C);
							}
						if (!A.A.IsEmpty())
							Protect.Add(MoveTemp(A));
					}
				const auto Space = Reveal(Cols.Num(), Protect);
				TArray<TArray<double>> Previous;
				for (int Col : Try)
				{
					if (Cancelled()) return R;
					const int *K = LocalCols.Find(Col);
					if (!K || Previous.Num() >= Budget.MaxProbeDirections)
						continue;
					TArray<double> D;
					D.Init(0., Cols.Num());
					D[*K] = 1.;
					Space.ProjectNull(D);
					double Norm = 0.;
					for (double X : D)
						Norm += X * X;
					if (Norm < 1e-14)
						continue;
					Norm = FMath::Sqrt(Norm);
					for (double &X : D)
						X /= Norm;
					if (Previous.ContainsByPredicate([&](const auto &U) {
						    double Dot = 0.;
						    for (int J = 0; J < D.Num(); ++J)
							    Dot += D[J] * U[J];
						    return FMath::Abs(Dot) > 1. - 1e-9;
					    }))
						continue;
					Previous.Add(D);
					for (double Alpha : {.025, -.025, .05, -.05})
						if (FMath::Abs(Alpha) <= Trust && Trial(Cols, D, Alpha, CandidateEval) &&
						    Better(CandidateEval, Current))
						{
							Accepted = true;
							break;
						}
					if (Accepted)
						break;
				}
			}
			if (Cancelled()) return R;
			if (Accepted)
			{
				Trust = FMath::Min(Budget.Trust, Trust * 2.);
				Damping = FMath::Max(1., Damping * .1);
			}
			else
			{
				Restore(Candidate, Base);
				Trust *= .5;
				Damping *= 10.;
				if (Trust < 1e-6)
					break;
			}
		}
	}
	if (Cancelled()) return R;
	if (HasBest)
	{
		Restore(Candidate, Best);
		if (!Evaluate(true, BestEval, I))
			return R;
		const bool Unknown = !BestEval.Uncovered.IsEmpty();
		Finish(Unknown ? EStatus::UnknownCoverage : EStatus::SearchExhausted,
		       Unknown ? TEXT("Required coverage is unavailable; known residuals are retained.")
		               : TEXT("Finite recovery budget did not find a feasible candidate."),
		       MoveTemp(BestEval));
	}
	return R;
}
} // namespace UE::UAI::BoneAuthoring::Solve::Hard
