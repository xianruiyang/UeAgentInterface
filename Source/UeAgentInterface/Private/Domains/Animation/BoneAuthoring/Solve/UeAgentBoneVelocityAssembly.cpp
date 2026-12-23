#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneVelocity.h"
namespace UE::UAI::BoneAuthoring::Solve::Velocity
{
double ChannelUnits(EGoalChannel Channel, double LengthCm)
{
	return Channel == EGoalChannel::Position      ? LengthCm
	       : Channel == EGoalChannel::Orientation ? 180. / UE_DOUBLE_PI
	                                              : 1.;
}
double ChannelTolerance(EGoalChannel Channel, const FVector &Desired, double Peak)
{
	return FMath::Max(Channel == EGoalChannel::Position      ? .5
	                  : Channel == EGoalChannel::Orientation ? 1.
	                                                         : .002,
	                  Desired.IsNearlyZero() ? 0. : .02 * Peak);
}
bool Evaluate(const Hard::FPlan &P, FGoalPose &Candidate, TConstArrayView<FGoalSample> Goals,
              const Hard::FEvaluation &HardRows, const FGoalEvaluation &Actual, const FTemporal &Time,
              const TMap<FRuleScalar, FVector> &Incoming, const Tracking::FSettings &S, TConstArrayView<double> Peaks,
              TArray<Tracking::FGroupMetric> &Metrics, FState &Out, AssetEdit::FIssue &I, bool CarryThrough)
{
	FState State;
	const auto &G = P.Graph;
	State.Rates = Incoming;
	State.Groups.SetNum(G.Groups.Num());
	TArray<TArray<int32>> RowIds;
	RowIds.SetNum(G.Groups.Num());
	for (int J = 0; J < HardRows.Rows.Num(); ++J)
	{
		const auto &R = HardRows.Rows[J];
		if (!R.Equality && (R.Raw > R.Tolerance || (Time.VerifiedInterior.IsValidIndex(J) && Time.VerifiedInterior[J])))
			continue;
		if (RowIds.IsValidIndex(R.Group))
			RowIds[R.Group].Add(J);
		else if (!Time.HardTime.IsValidIndex(J) || !Time.HardTime[J])
			State.Issues.Add({R.Source(), {}, TEXT("Missing derivative for a fixed hard row.")});
		else if (R.Equality ? FMath::Abs(*Time.HardTime[J]) > 1e-8 : *Time.HardTime[J] < -1e-8)
			State.Issues.Add(
			    {R.Source(), {}, TEXT("Hard velocity conflict: the measured time derivative violates this fixed row.")});
	}
	for (int J = 0; J < G.Groups.Num(); ++J)
	{
		const auto &Group = G.Groups[J];
		auto &M = Metrics[J];
		const double L = Group.LengthCm;
		TMap<int32, int32> Local;
		TArray<double> W;
		for (int K : Group.Variables)
		{
			const auto &V = G.Variables[K];
			Local.Add(K, W.Num());
			const auto *Rate = Incoming.Find(V.Field);
			const auto C = V.Field.Component;
			W.Add((Rate ? (*Rate)[V.Axis] : 0.) /
			      (C >= EJointComponent::SlideX && C < EJointComponent::ScaleX ? L : 1.));
		}
		Hard::FEvaluation Rows;
		TArray<TOptional<double>> Dt;
		for (int Id : RowIds[J])
		{
			Rows.Rows.Add(HardRows.Rows[Id]);
			Dt.Add(Time.HardTime.IsValidIndex(Id) ? Time.HardTime[Id] : TOptional<double>());
		}
		auto System = Hard::VelocityRows(Rows, Dt, G.Variables.Num(), S.Seconds, false);
		for (auto *Set : {&System.Equations, &System.Boundaries})
			for (auto &Row : *Set)
				for (auto &C : Row.A)
					C.Column = Local.FindChecked(System.Columns[C.Column]);
		TArray<FTarget> Targets;
		for (int Goal : Group.Goals)
			if (Goal >= P.Samples.Num())
			{
				const int Id = Goal - P.Samples.Num();
				if (!Actual.Rows.IsValidIndex(Goal) || !Goals.IsValidIndex(Id))
					return false;
				const auto &X = Actual.Rows[Goal];
				const auto &Def = G.Goals[Goal];
				auto &T = Targets.AddDefaulted_GetRef();
				T.Goal = Goal;
				T.Source = Def.Source;
				T.Weight = X.Weight;
				T.Desired = X.ExpectedVelocity;
				T.Covered = Time.GoalTime.IsValidIndex(Goal) && Time.GoalTime[Goal].IsSet();
				if (T.Covered)
					T.Drift = *Time.GoalTime[Goal];
				T.Units = ChannelUnits(Def.Channel, L);
				T.Tolerance = ChannelTolerance(Def.Channel, T.Desired, Peaks.IsValidIndex(Id) ? Peaks[Id] : 0.);
				for (auto C : X.Columns)
					for (int A = 0; A < 3; ++A)
						if (C.Motion[A] != 0.)
							T.K[A].Add({Local.FindChecked(C.Variable), C.Motion[A]});
			}
		bool NeedsMetric = false;
		for (auto *Set : {&System.Equations, &System.Boundaries})
			for (const auto &Row : *Set)
			{
				double V = -Row.B;
				for (auto C : Row.A)
					V += C.Value * W[C.Column];
				NeedsMetric |= Row.Equality ? FMath::Abs(V) > 1e-8 : V < -1e-8;
			}
		for (const auto &T : Targets)
			if (T.Covered && T.Weight > 0.)
			{
				auto V = T.Drift - T.Desired;
				for (int A = 0; A < 3; ++A)
					for (auto C : T.K[A])
						V[A] += C.Value * W[C.Column];
				NeedsMetric |= V.Size() * T.Units > T.Tolerance;
			}
		TArray<double> Identity;
		if (NeedsMetric)
		{
			if (M.Prepared)
			{
				if (!Tracking::RefreshMetric(P, Candidate, S, M, I))
					return false;
			}
			else if (!Tracking::BuildMetric(P, J, Candidate, S, M, I))
				return false;
		}
		else
			Identity.Init(1., W.Num());
		auto &R = State.Groups[J];
		if (!Project(NeedsMetric ? M.Inertia : Identity, W, System.Equations, System.Boundaries, Targets,
		             S.HardBudget.ActiveChanges, R, CarryThrough))
			return false;
		R.Issues = MoveTemp(System.Missing);
		if (!R.Issues.IsEmpty() && R.Status == EStatus::Feasible)
			R.Status = EStatus::MissingDerivative;
		for (const auto &E : R.Issues)
			State.Issues.Add(E);
		if (R.Status == EStatus::HardConflict || R.Status == EStatus::SearchExhausted)
		{
			for (int Id : RowIds[J])
				State.Issues.Add(
				    {HardRows.Rows[Id].Source(),
				     {},
				     R.Status == EStatus::HardConflict
				         ? TEXT("The measured hard velocity rows are incompatible.")
				         : TEXT("Hard or target velocity search did not converge within the group budget.")});
		}
		if (R.Velocity.Num() != W.Num() || !R.Issues.IsEmpty())
		{
			for (int K : Group.Variables)
				State.Rates.Remove(G.Variables[K].Field);
			continue;
		}
		for (int K = 0; K < W.Num(); ++K)
		{
			const auto &V = G.Variables[Group.Variables[K]];
			const auto C = V.Field.Component;
			State.Rates.FindOrAdd(V.Field, FVector::ZeroVector)[V.Axis] =
			    R.Velocity[K] * (C >= EJointComponent::SlideX && C < EJointComponent::ScaleX ? L : 1.);
		}
	}
	Out = MoveTemp(State);
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Solve::Velocity
