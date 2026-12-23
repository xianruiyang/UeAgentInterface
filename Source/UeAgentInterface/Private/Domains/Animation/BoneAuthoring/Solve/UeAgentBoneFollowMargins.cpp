#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneFollowMargins.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneSteps.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"

namespace UE::UAI::BoneAuthoring::Solve::Follow
{
namespace
{
struct FSides
{
	const Hard::FRow *Lo = nullptr, *Hi = nullptr, *Region = nullptr;
};
using FSidesByRule = TMap<int32, FSides>;
FSidesByRule Index(const Hard::FEvaluation &E)
{
	FSidesByRule Out;
	auto Include = [&](const Hard::FRow &R) {
		if (R.Rule == INDEX_NONE || R.Equality)
			return;
		auto &S = Out.FindOrAdd(R.Rule);
		if (R.Side == TEXT("region"))
			S.Region = &R;
		else if (R.Side == TEXT("min"))
			S.Lo = &R;
		else if (R.Side == TEXT("max"))
			S.Hi = &R;
	};
	for (const auto &R : E.Rows)
		Include(R);
	for (const auto &R : E.ReleasedMarginRows)
		Include(R);
	return Out;
}
void Add(Hard::FSparse &A, const Hard::FRow *Row, double Scale)
{
	if (!Row || !Scale)
		return;
	for (const auto &D : Row->Jacobian)
	{
		if (auto *Existing = A.FindByPredicate([&](const auto &X) { return X.Column == D.Column; }))
			Existing->Value += D.Value * Scale;
		else
			A.Add({D.Column, D.Value * Scale});
	}
}
TOptional<double> Read(const FConstraintProgram &P, const FRuleCandidate &C, const FMargin &M, const FSidesByRule *Rows,
                       Hard::FSparse *A)
{
	const FSides *L = nullptr;
	const FSides *U = nullptr;
	TOptional<double> Lo, Hi;
	double Scale = 0.;
	if (M.Axis.Bone != INDEX_NONE)
	{
		const auto *B = C.GetIntervals().Find(M.Axis);
		if (!B || !B->Lower || !B->Upper || *B->Lower >= *B->Upper)
			return {};
		const double X = RuleCompiler::ReadScalar(C.GetPose()[M.Axis.Bone], M.Axis.Component);
		Lo = X - *B->Lower;
		Hi = *B->Upper - X;
		if (Rows)
		{
			L = Rows->Find(B->LowerRule);
			U = Rows->Find(B->UpperRule);
		}
	}
	else
	{
		const auto &R = P.Rules[M.Rule];
		const auto &V = C.GetRows()[M.Rule];
		if (!V.bActive || !V.NormalizedMargin)
			return {};
		if (Rows)
			L = U = Rows->Find(M.Rule);
		if (R.Kind == EConstraintKind::Region)
		{
			const double Radius = FMath::Sqrt(V.Measured);
			if (A && L && Radius > 1.e-10)
				Add(*A, L->Region, .5 / Radius);
			return V.NormalizedMargin;
		}
		if (V.Lower)
			Lo = V.LowerSlack();
		if (V.Upper)
			Hi = V.UpperSlack();
		Scale = R.MarginScale;
	}
	if (Lo && Hi)
	{
		const double Width = *Lo + *Hi;
		if (!(Width > 0.))
			return {};
		const double Sign = *Lo <= *Hi ? 1. : -1.;
		if (A)
		{
			Add(*A, L ? L->Lo : nullptr, Sign * *Hi / (Width * Width));
			Add(*A, U ? U->Hi : nullptr, -Sign * *Lo / (Width * Width));
		}
		return FMath::Min(*Lo, *Hi) / Width;
	}
	if (Scale <= 0. || (!Lo && !Hi))
		return {};
	if (A)
		Add(*A, Lo ? (L ? L->Lo : nullptr) : (U ? U->Hi : nullptr), 1. / Scale);
	return (Lo ? *Lo : *Hi) / Scale;
}
} // namespace
bool PrepareMargins(const Hard::FPlan &P, const Tracking::FGroupMetric &M, FGoalPose &Pose, const Hard::FEvaluation &E,
                    const Tracking::FSettings &Settings, TArray<double> &RestDelta, TArray<FMargin> &Margins,
                    FStatistics &Stats, AssetEdit::FIssue &I, bool bSinglePose)
{
	const auto &Program = *P.Program;
	const auto ByRule = Index(E);
	TArray<Hard::FLinearRow> Rows;
	auto Include = [&](FMargin Margin, double Nominal, TConstArrayView<int32> Rules) {
		double Stiff = 0.;
		for (int Rule : Rules)
			if (Program.Rules.IsValidIndex(Rule))
				for (int K : P.Graph.RuleVariables[Rule])
					if (M.LocalColumn.Contains(K))
					{
						const auto *S = Settings.Stiffness.Find(P.Graph.Variables[K].Field);
						Stiff = FMath::Max(Stiff, S ? *S : Settings.DefaultStiffness);
					}
		if (Stiff <= 0.)
			return;
		Hard::FSparse Gradient;
		const auto D = Read(Program, Pose.Rules, Margin, &ByRule, &Gradient);
		if (!D)
			return;
		Margin.Target = Stiff * Nominal;
		Margin.Floor = FMath::Min(*D, Margin.Target);
		auto &R = Rows.AddDefaulted_GetRef();
		R.B = Margin.Floor - *D;
		for (const auto &G : Gradient)
			if (const int *Local = M.LocalColumn.Find(G.Column))
				R.A.Add({*Local, G.Value});
		Margins.Add(MoveTemp(Margin));
	};
	for (const auto &Pair : Pose.Rules.GetIntervals())
	{
		FMargin V;
		V.Axis = Pair.Key;
		if (Pair.Value.NormalizedMargin)
			Include(V, Pair.Value.TargetMargin, Program.IntervalRules.FindChecked(Pair.Key));
	}
	for (int J : P.Graph.Groups[M.Group].Rules)
	{
		const auto &R = Program.Rules[J];
		if (R.Kind == EConstraintKind::Lock ||
		    (R.Kind != EConstraintKind::Region && !R.Source.Contains(TEXT("couplings"))))
			continue;
		FMargin V;
		V.Rule = J;
		Include(V, R.Margin, MakeArrayView(&J, 1));
	}
	if (Margins.IsEmpty())
		return true;
	// Do not re-decode native endpoint transforms when probing the
	// admissible direction to rest. They are the metric's exact basis.
	TOptional<FGoalPose> TrialPose;
	if (bSinglePose) TrialPose.Emplace(Pose);
	auto& Probe=TrialPose ? *TrialPose : Pose;
	const auto Frozen = Steps::Save(Probe, M.Bones);
	auto Valid = [&](const TArray<double> &Direction, double Alpha) {
		Steps::Restore(Probe, Frozen);
		AssetEdit::FIssue Trial;
		if (!Steps::Move(Probe, P.Graph, M.Columns, Direction, Alpha) || !Probe.Rules.EvaluateKnown(Trial))
			return false;
		for (const auto &Row : Margins)
		{
			const auto D = Read(Program, Probe.Rules, Row, nullptr, nullptr);
			if (!D || *D + 1.e-10 < Row.Floor)
				return false;
		}
		return true;
	};
	const bool Direct = Valid(RestDelta, 1.);
	Steps::Restore(Probe, Frozen);
	if (!Direct)
	{
		++Stats.RestProjections;
		TArray<double> Diagonal, Gradient, Zero;
		Diagonal.Init(1., RestDelta.Num());
		Zero.Init(0., RestDelta.Num());
		for (int J = 0; J < M.Columns.Num(); ++J)
		{
			Gradient.Add(-RestDelta[J]);
			const auto *S = Settings.Stiffness.Find(P.Graph.Variables[M.Columns[J]].Field);
			if ((S ? *S : Settings.DefaultStiffness) == 0.)
			{
				auto &R = Rows.AddDefaulted_GetRef();
				R.Equality = true;
				R.A.Add({J, 1.});
			}
		}
		Hard::FQPSolution Q;
		if (Hard::ActiveSet(Diagonal, Gradient, Rows, Zero, Settings.HardBudget.ActiveChanges, Q) == Hard::EQP::Optimal)
		{
			double Alpha = 1.;
			while (Alpha >= 1. / 64. && !Valid(Q.X, Alpha))
				Alpha *= .5;
			if (Alpha >= 1. / 64.)
			{
				RestDelta = MoveTemp(Q.X);
				for (double &X : RestDelta)
					X *= Alpha;
			}
			else
				RestDelta = Zero;
		}
		else
			RestDelta = Zero;
		Steps::Restore(Probe, Frozen);
	}
	if (!Pose.Rules.EvaluateKnown(I))
		return false;

	// Projection needs every inequality. Only a margin with a residual needs
	// its dual norm. A reusable line-search objective can visit other poses.
	TArray<int32> Active;
	if (bSinglePose)
	{
		for (int J = 0; J < Margins.Num(); ++J)
		{
			const auto D = Read(Program, Pose.Rules, Margins[J], nullptr, nullptr);
			if (!D || *D >= Margins[J].Target)
				continue;
			if (Active.Num() != J)
				Rows[Active.Num()] = MoveTemp(Rows[J]);
			Active.Add(J);
		}
	}
	Rows.SetNum(bSinglePose ? Active.Num() : Margins.Num(), EAllowShrinking::No);
	TArray<double> Norms;
	if (!Hard::DualNorms(M.Inertia, M.Columns.Num(), Rows, Norms))
	{
		I = {TEXT("animation_follow_metric"), TEXT("The material-point inertia metric has no positive factorization.")};
		return false;
	}
	++Stats.MarginFactors;
	Stats.MarginRows = Margins.Num();
	for (int J = 0; J < Norms.Num(); ++J)
		Margins[bSinglePose ? Active[J] : J].Scale = FMath::Max(.1, Norms[J]);
	return true;
}
bool MarginResiduals(const Hard::FPlan &P, const FGoalPose &Pose, const Hard::FEvaluation &Hard,
                     TConstArrayView<FMargin> Margins, double Coefficient, bool Derivatives,
                     TArray<Tracking::FResidual> &Out)
{
	if (!Margins.Num())
		return true;
	TOptional<FSidesByRule> ByRule;
	const double Common = Coefficient / FMath::Sqrt(double(Margins.Num()));
	for (const auto &M : Margins)
	{
		// Test the actual current pose first. Most coordinates lie outside
		// the margin and contribute neither a residual nor a derivative.
		const auto D = Read(*P.Program, Pose.Rules, M, nullptr, nullptr);
		if (!D || *D >= M.Target)
			continue;
		const double K = Common / M.Scale;
		auto &R = Out.AddDefaulted_GetRef();
		R.Value = K * (M.Target - *D);
		if (Derivatives)
		{
			if (!ByRule) ByRule.Emplace(Index(Hard));
			Read(*P.Program, Pose.Rules, M, &ByRule.GetValue(), &R.Jacobian);
			for (auto &X : R.Jacobian)
				X.Value *= -K;
		}
	}
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Solve::Follow
