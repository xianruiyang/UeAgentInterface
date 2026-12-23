#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneGoalTracking.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneSteps.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneGoalRelation.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentJointProjection.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneWindowCurve.h"
#include "Hash/xxhash.h"
#include <cmath>

namespace UE::UAI::BoneAuthoring::Solve::Tracking
{
bool SetParentChannel(const FGoal& G,int32 Parent,const FVector4d& V,const FTransform& Reference,
                      const FTransform& Component,FGoalPose& Pose,FTransform& Local)
{
	if (G.Spec.Mode!=Input::EGoalMode::Exact || G.Axes!=7 || G.Channel==EGoalChannel::Scale || G.ReferenceBone!=Parent ||
	    !G.Anchor.Equals(FTransform::Identity,0.) || !G.ReferenceAnchor.Equals(FTransform::Identity,0.))
		return false;
	if (G.Channel==EGoalChannel::Orientation)
	{
		FQuat Q(V.X,V.Y,V.Z,V.W);
		if (Parent==INDEX_NONE) Q=Component.GetRotation().Inverse()*Reference.GetRotation()*Q;
		Local.SetRotation(Q.GetNormalized());
	}
	else
	{
		FVector Position(V.X,V.Y,V.Z);
		if (Parent==INDEX_NONE)
			Position=Component.InverseTransformPosition(Reference.GetTranslation()+Reference.GetRotation().RotateVector(Position));
		else
		{
			FTransform Frame;
			AssetEdit::FIssue Issue;
			if (!Pose.Rules.ReadComponentTransform(Parent,Frame,Issue)) return false;
			const FVector Scale=(Frame*Component).GetScale3D();
			if (Scale.GetAbsMin()<=UE_SMALL_NUMBER) return false;
			Position/=Scale;
		}
		Local.SetTranslation(Position);
	}
	return true;
}
namespace
{
bool Invalid(AssetEdit::FIssue &I, FString Why)
{
	I = {TEXT("animation_tracking_invalid"), MoveTemp(Why), {}};
	I.File = TEXT("animation.hjson");
	return false;
}
bool Within(double Error, double Bound)
{
	return Error <= Bound * (1. + 1.e-13) + 1e-15;
}
bool Certified(const Hard::FEvaluation &H)
{
	return H.NumericFeasible() && H.Uncovered.IsEmpty() && H.Proofs.IsEmpty();
}
bool TryIncomingPrediction(const Hard::FPlan &P, FGoalPose &Pose, TConstArrayView<FJointCoordinates> Previous,
                           Hard::FEvaluation &Result)
{
	if (P.ProbeRule == INDEX_NONE || Previous.Num() != Pose.Rules.GetPose().Num())
		return false;
	const auto Predicted = Pose.Rules.GetPose();
	for (double Fraction : {.5, .25, 0.})
	{
		auto Candidate = Predicted;
		for (const auto &Group : P.Graph.Groups)
			for (int K : Group.Variables)
			{
				const auto F = P.Graph.Variables[K].Field;
				const auto Start = Trajectory::Encode(Previous[F.Bone], F.Component);
				const auto End = Trajectory::Encode(Predicted[F.Bone], F.Component);
				const auto Value = Fraction > 0.
				                       ? Trajectory::Advance(F.Component, Start,
				                                             Fraction * Trajectory::Difference(F.Component, End, Start))
				                       : Start;
				Trajectory::Decode(Value, F.Component, Candidate[F.Bone]);
			}
		for (int B = 0; B < Candidate.Num(); ++B)
			Pose.Rules.SetPose(B, Candidate[B]);
		Hard::FEvaluation Evaluated;
		AssetEdit::FIssue Issue;
		if (P.CheckCancelled(Issue))
			break;
		if (P.SetFixed(Pose, Issue) && P.Evaluate(Pose, false, Evaluated, Issue) && Certified(Evaluated))
		{
			Result = MoveTemp(Evaluated);
			return true;
		}
	}
	for (int B = 0; B < Predicted.Num(); ++B)
		Pose.Rules.SetPose(B, Predicted[B]);
	return false;
}
bool SettingsValid(const FSettings &S)
{
	if (!(S.Seconds > 0. && S.Omega >= 0. && S.Zeta >= 0. && S.LocalInertia > 0. && S.DefaultStiffness >= 0. &&
	      S.DefaultStiffness <= 1.) ||
	    !FMath::IsFinite(S.Seconds + S.Omega + S.Zeta + S.LocalInertia) || S.Iterations < 0)
		return false;
	for (const auto &Pair : S.Stiffness)
		if (!(Pair.Value >= 0. && Pair.Value <= 1.))
			return false;
	return true;
}
double Units(const FInfluenceGraph &G, const FGoalRow &R)
{
	switch (G.Goals[R.Goal].Channel)
	{
	case EGoalChannel::Position:
		return Input::Relation::Unitless(G.Goals[R.Goal].Spec.Mode) ? 1. : G.Groups[R.Group].LengthCm;
	case EGoalChannel::Orientation:
		return 180. / UE_DOUBLE_PI;
	default:
		return 1.;
	}
}
void ProjectRow(TConstArrayView<Hard::FCoefficient> From, const FGroupMetric &M, double Scale, Hard::FSparse &Out)
{
	for (auto C : From)
		if (const int *Col = M.LocalColumn.Find(C.Column))
		{
			C.Column = *Col;
			C.Value *= Scale;
			Out.Add(C);
		}
}
struct FVisit
{
	FGoalEvaluation Goals;
	Hard::FEvaluation Hard;
	TArray<FResidual> Objective;
	double Energy = 0.;
	bool Reached = true;
	bool ContactAdvanced = false;
	bool SecondaryUnavailable = false;
};
// A pass owns one frozen hard plan, one group and one projection budget apart from its trust radius.
// Store the complete input coordinates. Equal hashes alone cannot identify a projected candidate.
struct FCachedProjection
{
	TArray<uint8> Input;
	Steps::FStored Changes;
	double Trust = 0.;
	bool Feasible = false;
};
struct FPass
{
	FResult &State;
	FGoalPose &Pose;
	const FSettings &Settings;
	FGroupMetric &M;
	FStats &Stats;
	const FConstrainedObjective *Secondary;
	FProbeFollowTrials *ProbeFollow = nullptr;
	TConstArrayView<FContinuingTarget> PriorOffsets;
	TArray<FGoalQuery> Queries;
	TArray<double> Weight;
	TMultiMap<uint64, FCachedProjection> Projections;
	int64 ProjectionBytes = 0;
	double Trust, Damping = 1., ContactScale = 1.;
	FPass(FResult &S, FGoalPose &C, const FSettings &Opt, FGroupMetric &Metric, FStats &St,
	      const FConstrainedObjective *Next)
	    : State(S), Pose(C), Settings(Opt), M(Metric), Stats(St), Secondary(Next), Trust(Opt.HardBudget.Trust)
	{
		const auto &P = *S.Plan;
		double Sum = 0.;
		for (int J : P.Graph.Groups[M.Group].Goals)
		{
			const int Index = J - P.Samples.Num();
			if (Index < 0)
				continue;
			Queries.Add({&P.Graph.Goals[J], &P.Graph.Layout[J], &State.Samples[Index], J});
			Sum += P.Graph.Goals[J].Weight;
		}
		for (auto &Q : Queries)
			Weight.Add(Sum > 0. ? FMath::Sqrt(Q.Target->Weight / Sum) : 0.);
		if (Sum > 0.) ContactScale = 1. / FMath::Sqrt(Sum);
		Stats.Group = M.Group;
		Stats.Variables = M.Columns.Num();
		Stats.Goals = Queries.Num();
	}
	bool Measure(bool Derivatives, FVisit &E, AssetEdit::FIssue &I, bool IncludeHard = true)
	{
		const auto &P = *State.Plan;
		if (IncludeHard)
		{
			if (!P.Evaluate(Pose, Derivatives, E.Hard, I, M.Group))
				return false;
			Stats.FK += E.Hard.FK;
			Stats.HardRows = E.Hard.Rows.Num();
		}
		if (!Queries.IsEmpty())
		{
			if (!EvaluateQueries(P.Graph, Pose, P.ComponentWorld, Queries, Derivatives, E.Goals, I))
				return false;
			Stats.FK += E.Goals.FK;
		}
		for (int J = 0; J < E.Goals.Rows.Num(); ++J)
		{
			const auto &R = E.Goals.Rows[J];
			E.Reached &= Within(R.Error.Size(), R.Tolerance);
			const FVector *Support = Secondary ? nullptr : Settings.ContactSupportOffsets.Find(R.Goal);
			const FVector Error = Support ? R.Error - *Support : R.Error;
			const double Scale = Weight[J];
			if (!Secondary)
				E.Energy += .5 * Scale * Scale * Error.SizeSquared();
			// Absolute target errors already use the follow metric's normalized coordinates.
			if (Scale > 0. && (Secondary || Derivatives))
				for (int Axis = 0; Axis < 3; ++Axis)
				{
					FResidual Row;
					Row.Value = Scale * Error[Axis];
					if (Derivatives)
						for (const auto &D : R.Columns)
							if (D.Residual[Axis] != 0.)
								Row.Jacobian.Add({D.Variable, Scale * D.Residual[Axis]});
					if (Secondary || !Row.Jacobian.IsEmpty())
						E.Objective.Add(MoveTemp(Row));
				}
			const int32 Active = R.Goal - P.Samples.Num();
			if (Secondary && PriorOffsets.IsValidIndex(Active) && PriorOffsets[Active].Axes && Scale > 0.)
			{
				// Retain the established weighting of relative displacement over the actual step.
				const auto& Goal = P.Graph.Goals[R.Goal];
				const double Length = Goal.Channel == EGoalChannel::Position && !Input::Relation::Unitless(Goal.Spec.Mode)
				                          ? P.Graph.Groups[R.Group].LengthCm : 1.;
				const FVector Drift = R.Error - PriorOffsets[Active].Offset / Length;
				const double ContinuationScale = Scale / R.Tolerance;
				for (int Axis = 0; Axis < 3; ++Axis)
				{
					if (!(PriorOffsets[Active].Axes & (1 << Axis)))
						continue;
					auto &Row = E.Objective.AddDefaulted_GetRef();
					Row.Value = ContinuationScale * Drift[Axis];
					if (Derivatives)
						for (const auto &D : R.Columns)
							if (D.Residual[Axis] != 0.)
								Row.Jacobian.Add({D.Variable, ContinuationScale * D.Residual[Axis]});
				}
			}
		}
		if (!Secondary && Settings.ContactResiduals)
		{
			const int Start = E.Objective.Num();
			Settings.ContactResiduals(Pose, M.Group, Derivatives, E.Objective);
			for (int J = Start; J < E.Objective.Num(); ++J)
			{
				auto& Row = E.Objective[J];
				Row.Value *= ContactScale;
				for (auto& Col : Row.Jacobian) Col.Value *= ContactScale;
				E.Energy += .5 * Row.Value * Row.Value;
				E.Reached &= FMath::Abs(Row.Value) <= 1.e-8;
			}
		}
		if (Secondary)
		{
			if (!(*Secondary)(M, Pose, E.Hard, Derivatives, E.Objective, I))
				return false;
			for (const auto &X : E.Objective)
			{
				if (!FMath::IsFinite(X.Value))
				{
					E.SecondaryUnavailable = true;
					return true;
				}
				E.Energy += .5 * X.Value * X.Value;
				for (const auto &C : X.Jacobian)
				{
					if (!M.LocalColumn.Contains(C.Column))
						return Invalid(I, TEXT("Secondary derivative leaves its influence group."));
					if (!FMath::IsFinite(C.Value))
					{
						E.SecondaryUnavailable = true;
						return true;
					}
				}
			}
			E.SecondaryUnavailable = !FMath::IsFinite(E.Energy);
			return true;
		}
		return FMath::IsFinite(E.Energy) || Invalid(I, TEXT("Non-finite objective."));
	}
	bool Step(const FVisit &E, TArray<double> &D, TArray<Hard::FLinearRow> &NullRows)
	{
		const int N = M.Columns.Num();
		TArray<double> H, F, X;
		H.Init(0., N * N);
		F.Init(0., N);
		X.Init(0., N);
		for (const auto &R : E.Objective)
		{
			for (const auto &A : R.Jacobian)
			{
				const int I = M.LocalColumn.FindChecked(A.Column);
				F[I] += A.Value * R.Value;
				for (const auto &B : R.Jacobian)
				{
					const int J = M.LocalColumn.FindChecked(B.Column);
					H[I * N + J] += A.Value * B.Value;
				}
			}
		}
		double MaxDiag = 1.;
		for (int K = 0; K < N; ++K)
			MaxDiag = FMath::Max(MaxDiag, H[K * N + K]);
		const double Lambda = Damping * 1.e-6 * MaxDiag;
		for (int J = 0; J < H.Num(); ++J)
			H[J] += Lambda * M.StepMetric[J];
		TArray<Hard::FLinearRow> Rows;
		if (Settings.ContactStepRows)
			Settings.ContactStepRows(Pose, M, Rows);
		for (int J = 0; J < E.Hard.Rows.Num(); ++J)
		{
			const auto &Raw = E.Hard.Rows[J];
			if (Raw.Group != M.Group || Raw.Jacobian.IsEmpty())
				continue;
			Hard::FLinearRow L;
			L.Equality = Raw.Equality;
			L.Source = J;
			L.B = L.Equality ? 0. : -FMath::Max(0., Raw.Normalized());
			ProjectRow(Raw.Jacobian, M, 1. / Raw.Tolerance, L.A);
			if (!L.A.IsEmpty())
			{
				if (L.Equality)
					NullRows.Add(L);
				Rows.Add(MoveTemp(L));
			}
		}
		for (int K = 0; K < N; ++K)
		{
			Rows.Add({{{K, 1.}}, -Trust});
			Rows.Add({{{K, -1.}}, -Trust});
		}
		Hard::FQPSolution Q;
		auto Status = Hard::ActiveSet(H, F, Rows, X, Settings.HardBudget.ActiveChanges, Q);
		Stats.Changes += Q.Changes;
		Stats.Factors += Q.Factorizations;
		Stats.FactorReuses += Q.Reuses;
		if (Status == Hard::EQP::Invalid || Q.X.Num() != N)
			return false;
		D = MoveTemp(Q.X);
		return true;
	}
	static constexpr int64 ProjectionCapacity = 8 * 1024 * 1024;
	TArray<uint8> TrialInput;
	const FCachedProjection* FindProjection(double EffectiveTrust, uint64& Hash)
	{
		TrialInput.Reset();
		const auto& Q = Pose.Rules.GetPose();
		const int64 Bytes = int64(Q.Num()) * sizeof(FJointCoordinates);
		if (Secondary || Bytes <= 0 || Bytes > ProjectionCapacity)
			return nullptr;
		Hash = FXxHash64::HashBuffer(Q.GetData(), Bytes).Hash;
		for (auto It = Projections.CreateConstKeyIterator(Hash); It; ++It)
		{
			const auto& Saved = It.Value();
			if (Saved.Trust == EffectiveTrust && Saved.Input.Num() == Bytes &&
			    FMemory::Memcmp(Saved.Input.GetData(), Q.GetData(), Bytes) == 0)
				return &Saved;
		}
		// The original evaluation can update derived coordinates. Preserve the actual pre-evaluation key.
		TrialInput.Append(reinterpret_cast<const uint8*>(Q.GetData()), int32(Bytes));
		return nullptr;
	}
	void SaveProjection(uint64 Hash, double EffectiveTrust, bool Feasible)
	{
		FCachedProjection Saved;
		Saved.Input = TrialInput;
		Saved.Feasible = Feasible;
		Saved.Trust = EffectiveTrust;
		const auto& After = Pose.Rules.GetPose();
		for (int32 B = 0; B < After.Num(); ++B)
			if (FMemory::Memcmp(Saved.Input.GetData() + B * sizeof(FJointCoordinates), &After[B], sizeof(FJointCoordinates)) != 0)
				Saved.Changes.Emplace(B, After[B]);
		const int64 Required = Saved.Input.GetAllocatedSize() + Saved.Changes.GetAllocatedSize() + sizeof(FCachedProjection);
		if (Required > ProjectionCapacity) return;
		if (ProjectionBytes + Required > ProjectionCapacity)
		{
			Projections.Reset();
			ProjectionBytes = 0;
		}
		ProjectionBytes += Required;
		Projections.Add(Hash, MoveTemp(Saved));
	}
	bool TrialHard(double Radius, FVisit& Trial, AssetEdit::FIssue& Local)
	{
		const auto& P = *State.Plan;
		if (P.CheckCancelled(Local)) return false;
		const double EffectiveTrust = FMath::Min(Trust, Radius) / (3. * FMath::Sqrt(3.));
		uint64 Hash = 0;
		if (const auto* Saved = FindProjection(EffectiveTrust, Hash))
		{
			// Only a fully evaluated numeric projection can be reused by the primary objective.
			++Stats.Projections;
			P.ApplyRuleInputs(Pose.Rules);
			Steps::Restore(Pose, Saved->Changes);
			if (!Pose.Rules.EvaluateKnown(Local) || P.CheckCancelled(Local)) return false;
			if (!Saved->Feasible) ++Stats.HardRejected;
			return Saved->Feasible;
		}
		if (!P.Evaluate(Pose, false, Trial.Hard, Local, M.Group)) return false;
		Stats.FK += Trial.Hard.FK;
		if (Certified(Trial.Hard)) return true;
		if (!Trial.Hard.Proofs.IsEmpty() || !Trial.Hard.Uncovered.IsEmpty() || Radius <= 0.)
		{
			++Stats.HardRejected;
			return false;
		}
		auto Budget = Settings.HardBudget;
		Budget.OnlyGroup = M.Group;
		Budget.Iterations = 3;
		Budget.MaxProbeDirections = 0;
		Budget.Trust = EffectiveTrust;
		++Stats.Projections;
		auto Answer = Hard::Recover(P, Pose, Budget, Local);
		if (P.CheckCancelled(Local)) return false;
		Stats.FK += Answer.FK;
		const bool Feasible = Answer.Status == Hard::EStatus::Feasible;
		if (!TrialInput.IsEmpty() && (Feasible || Answer.Status == Hard::EStatus::SearchExhausted))
			SaveProjection(Hash, EffectiveTrust, Feasible);
		if (!Feasible) { ++Stats.HardRejected; return false; }
		Trial.Hard = MoveTemp(Answer.Final);
		return true;
	}
	bool Trial(const Steps::FStored &Base, const TArray<double> &D, double A, double Radius, const FVisit &Current,
	           FVisit &Out)
	{
		const auto &P = *State.Plan;
		Steps::Restore(Pose, Base);
		++Stats.Trials;
		if (ProbeFollow) ++ProbeFollow->Candidates;
		AssetEdit::FIssue Local;
		if (!Steps::Move(Pose, P.Graph, M.Columns, D, A))
			return false;
		FVisit Trial;
		auto Improves = [&](const FVisit& Candidate) {
			return !Candidate.SecondaryUnavailable &&
			       Candidate.Energy < Current.Energy - 1e-14 * FMath::Max(1., Current.Energy);
		};
		if (!TrialHard(Radius, Trial, Local)) return false;
		if (!Measure(false, Trial, Local, false) || !Improves(Trial))
		{ ++Stats.MeritRejected; return false; }
		if ((Settings.PreserveMeasuredGeometry && !Settings.PreserveMeasuredGeometry(Pose)) ||
			(!Secondary && Settings.AdvanceMeasuredContact && !Settings.AdvanceMeasuredContact(Pose,M.Group,Trial.ContactAdvanced)))
		{ ++Stats.SurfaceRejected; return false; }
		Out = MoveTemp(Trial);
		return true;
	}
	bool TryParentTargets(const FVisit &Initial)
	{
		const auto &P = *State.Plan;
		if (Settings.Iterations <= 0 || Queries.IsEmpty() ||
		    (Settings.ContactResiduals && !Settings.ContactResidualsReadOnly))
			return false;
		struct FLocalTarget
		{
			FTransform Local;
			bool Position = false, Rotation = false;
			FJointCoordinates Coordinates;
		};
		TMap<int, FLocalTarget> Targets;
		AssetEdit::FIssue LocalIssue;
		FString Why;
		for (const auto &Query : Queries)
		{
			const auto &G = *Query.Target;
			if (G.Weight <= 0.)
				return false;
			const auto &B = P.Program->Skeleton.Bones[G.Bone];
			auto &Target = Targets.FindOrAdd(G.Bone);
			if (!Target.Position && !Target.Rotation &&
			    !BuildLocalPose(B.Frame, Pose.Rules.GetPose()[G.Bone], Target.Local, Why))
				return false;
			const auto &S = *Query.Sample;
			bool& Assigned=G.Channel==EGoalChannel::Orientation ? Target.Rotation : Target.Position;
			if (Assigned || !SetParentChannel(G,B.Parent,S.Expected.Value,S.FrozenReferenceWorld,P.ComponentWorld,
			                                   Pose,Target.Local)) return false;
			Assigned=true;
		}
		for (auto &Entry : Targets)
		{
			FPoseResidual Residual;
			const int Bone = Entry.Key;
			if (!ReadLocalPose(P.Program->Skeleton.Bones[Bone].Frame, Entry.Value.Local, Entry.Value.Coordinates,
			                   Residual, Why, &Pose.Rules.GetPose()[Bone]))
				return false;
		}
		// Keep every unrequested or fixed coordinate exactly as it entered this primary group.
		const auto Base = Steps::Save(Pose, P.Graph.Groups[M.Group].Bones);
		TSet<FRuleScalar> LoadedCoordinates;
		if (Settings.ContactStepRows)
		{
			for (int K = 0; K < M.Columns.Num(); ++K)
				M.LocalColumn.Add(M.Columns[K], K);
			TArray<Hard::FLinearRow> ContactRows;
			Settings.ContactStepRows(Pose, M, ContactRows);
			for (const auto &Row : ContactRows)
				for (const auto &Entry : Row.A)
					if (Entry.Value != 0.)
						LoadedCoordinates.Add(P.Graph.Variables[M.Columns[Entry.Column]].Field);
		}
		for (int K : M.Columns)
		{
			const auto F = P.Graph.Variables[K].Field;
			const auto *T = Targets.Find(F.Bone);
			if (!T || LoadedCoordinates.Contains(F) || F.Component >= EJointComponent::ScaleX ||
			    (F.Component < EJointComponent::SlideX ? !T->Rotation : !T->Position))
				continue;
			auto Value = Pose.Rules.GetPose()[F.Bone];
			if (F.Component == EJointComponent::Orientation)
				Value.Orientation = T->Coordinates.Orientation;
			else
				RuleCompiler::WriteScalar(Value, F.Component, RuleCompiler::ReadScalar(T->Coordinates, F.Component));
			Pose.Rules.SetPose(F.Bone, Value);
		}
		FVisit Trial;
		Hard::FEvaluation All;
		const bool Measured = Measure(false, Trial, LocalIssue, false);
		const bool Improved = Measured && Trial.Energy < Initial.Energy - 1e-14 * FMath::Max(1., Initial.Energy);
		const bool HardPass = Improved && P.Evaluate(Pose, false, All, LocalIssue) && Certified(All);
		bool Advanced = false;
		if (HardPass && (!Settings.PreserveMeasuredGeometry || Settings.PreserveMeasuredGeometry(Pose)) &&
		    (!Settings.AdvanceMeasuredContact || Settings.AdvanceMeasuredContact(Pose, M.Group, Advanced)))
		{
			// A feasible improvement can initialize the ordinary iterations. Only fully attained targets finish this
			// group.
			return Trial.Reached && !Advanced;
		}
		Steps::Restore(Pose, Base);
		return false;
	}
	bool Run(AssetEdit::FIssue &I)
	{
		if (!M.Columns.Num() || (!Secondary && Queries.IsEmpty()))
			return true;
		for (int Iter = 0; Iter < Settings.Iterations; ++Iter)
		{
			if (State.Plan->CheckCancelled(I)) return false;
			FVisit Current;
			if (!Measure(true, Current, I))
				return false;
			if (!Certified(Current.Hard))
				return Invalid(I, TEXT("A previously accepted candidate no longer satisfies its hard conditions."));
			if (Current.SecondaryUnavailable)
			{
				Stats.SecondaryUnavailable = true;
				return true;
			}
			if (Secondary && Iter == 0)
				Stats.SecondaryBefore = Stats.SecondaryAfter = Current.Energy;
			// A nonnegative secondary least-squares energy cannot improve by more than its remaining value.
			if ((!Secondary && Current.Reached) || Current.Energy < 1.e-24 ||
			    (Secondary && Current.Energy <= 1.e-8 * (1. + Current.Energy)))
				break;
			++Stats.Iterations;
			const auto Base = Steps::Save(Pose, M.Bones);
			TArray<double> D;
			TArray<Hard::FLinearRow> Null;
			bool Accepted = false;
			FVisit Next;
			bool Stationary = false;
			const int CutVersion = !Secondary && Settings.ContactCutVersion ? Settings.ContactCutVersion() : 0;
			bool NewCut = false;
			if (Step(Current, D, Null))
			{
				double Norm = 0;
				for (double V : D)
					Norm = FMath::Max(Norm, FMath::Abs(V));
				Stationary = Norm <= 1e-6;
				if (!Stationary)
					for (int Half = 0; Half <= Settings.HardBudget.Halvings; ++Half)
					{
					if (State.Plan->CheckCancelled(I)) return false;
					const double A = std::ldexp(1., -Half);
						if (Trial(Base, D, A, A * Norm, Current, Next))
						{
							Accepted = true;
							break;
						}
						if (!Secondary && Settings.ContactCutVersion && Settings.ContactCutVersion() != CutVersion)
						{
							NewCut = true;
							break;
						}
					}
			}
			if (NewCut)
			{
				Steps::Restore(Pose,Base);
				continue;
			}
			if (!Accepted && Settings.HardBudget.MaxProbeDirections > 0)
			{
				// The hard null space preserves equality tangents. A target-null direction also exposes bending at a
				// straight chain.

				TArray<Hard::FLinearRow> TargetNull = Null;
				for (const auto &X : Current.Objective)
				{
					Hard::FLinearRow R;
					R.Equality = true;
					ProjectRow(X.Jacobian, M, 1., R.A);
					if (!R.A.IsEmpty())
						TargetNull.Add(MoveTemp(R));
				}
				auto Flat = Hard::Reveal(M.Columns.Num(), TargetNull);
				if (Flat.Independent.Num() == M.Columns.Num())
				{
					Steps::Restore(Pose, Base);
					if (Stationary)
						break;
					Trust *= .5;
					Damping *= 10.;
					continue;
				}
				auto Space = Hard::Reveal(M.Columns.Num(), Null);
				int Count = 0;
				for (const auto *Projection : {&Flat, &Space})
				{
					for (int K = 0; K < M.Columns.Num() && Count < Settings.HardBudget.MaxProbeDirections; ++K)
					{
					if (State.Plan->CheckCancelled(I)) return false;
					TArray<double> V;
					V.Init(0., M.Columns.Num());
						V[K] = 1.;
						Projection->ProjectNull(V);
						double N = 0.;
						for (double X : V)
							N += X * X;
						if (N < 1e-14)
							continue;
						N = FMath::Sqrt(N);
						for (double &X : V)
							X /= N;
						++Count;
						for (double A : {.025, -.025, .05, -.05})
							if (FMath::Abs(A) <= Trust)
							{
							if (State.Plan->CheckCancelled(I)) return false;
							++Stats.Probes;
								if (Trial(Base, V, A, FMath::Abs(A), Current, Next))
								{
									Accepted = true;
									break;
								}
							}
						if (Accepted)
							break;
					}
					if (Accepted)
						break;
				}
			}
			if (State.Plan->CheckCancelled(I)) return false;
			if (!Accepted)
			{
				Steps::Restore(Pose, Base);
				Trust *= .5;
				Damping *= 10.;
				continue;
			}
			if (Secondary) Stats.SecondaryAfter = Next.Energy;
			if (!Next.ContactAdvanced && ((!Secondary && Next.Reached) || Current.Energy - Next.Energy <= 1e-8 * (1. + Current.Energy)))
				break;
			Trust = FMath::Min(Settings.HardBudget.Trust, 2. * Trust);
			Damping = FMath::Max(1., .1 * Damping);
		}
		return true;
	}
};
bool Finalize(FResult &S, FGoalPose &C, bool Freeze, AssetEdit::FIssue &I)
{
	const auto &P = *S.Plan;
	Hard::FEvaluation H;
	if (!P.Evaluate(C, false, H, I))
		return false;
	if (!Certified(H))
		return Invalid(I, TEXT("Final pose failed its original hard conditions."));
	S.Hard = MoveTemp(H);
	TArray<FGoalQuery> Q;
	for (int IGoal = 0; IGoal < S.Samples.Num(); ++IGoal)
	{
		int J = P.Samples.Num() + IGoal;
		Q.Add({&P.Graph.Goals[J], &P.Graph.Layout[J], &S.Samples[IGoal], J});
	}
	FGoalEvaluation E;
	if (!Q.IsEmpty() && !EvaluateQueries(P.Graph, C, P.ComponentWorld, Q, false, E, I))
		return false;
	if (Freeze)
		S.Channels.SetNum(Q.Num());
	for (int J = 0; J < Q.Num(); ++J)
	{
		const auto &X = E.Rows[J];
		auto &Ch = S.Channels[J];
		const double Factor = Units(P.Graph, X);
		Ch.Group = X.Group;
		Ch.Goal = X.Goal;
		Ch.Actual = X.Actual;
		Ch.Desired = S.Samples[J].Expected.Value;
		Ch.Error = X.Error.Size() * Factor;
		Ch.DisplayError = X.DisplayError;
		Ch.Tolerance = X.Tolerance * Factor;
		Ch.Reached = Within(Ch.Error, Ch.Tolerance);
		Ch.RelevantHardRows.Reset();
		for (int K = 0; K < S.Hard.Rows.Num(); ++K)
		{
			const auto &R = S.Hard.Rows[K];
			if ((R.Group == Ch.Group || (R.StructurallyFixed && R.Goal == Ch.Goal)) &&
			    (R.Equality || R.Raw <= R.Tolerance))
				Ch.RelevantHardRows.Add(K);
		}
		if (Freeze && !Ch.Reached && Q[J].Target->Axes == 7 && Q[J].Target->IsPoint() &&
		    Q[J].Target->ReferenceBone == INDEX_NONE && Q[J].Target->Anchor.GetTranslation().IsZero())
		{
			Hard::FReachShell Shell;
			if (P.ReachShell(Q[J].Target->Bone, C, Shell, I))
			{
				const auto &F = S.Samples[J].FrozenReferenceWorld;
				const double D = FVector::Distance(
				    Shell.Origin,
				    F.GetTranslation() + F.GetRotation().RotateVector({Ch.Desired.X, Ch.Desired.Y, Ch.Desired.Z}));
				const double Gap = FMath::Max(Shell.MinCm - D, D - Shell.MaxCm);
				if (Gap > 0.)
				{
					Ch.CertifiedMinErrorCm = Gap;
					Ch.ReachSource = Shell.Source;
				}
			}
			else if (!I.Code.IsEmpty())
				return false;
		}
	}
	return true;
}
} // namespace
struct FCurveMetric
{
	double Weight = 0.;
	FVector Bias = FVector::ZeroVector;
};

// The guide lives in the target's rotation-error chart. It is fitted over
// time, not a fixed preference for the authored orientation at a fork.
// Measure positional leverage once, before backtracking changes the pose.
static TArray<FCurveMetric> CurveWeights(const FInfluenceGraph& Graph, const FGoalEvaluation& Start,
	TConstArrayView<TOptional<FVector>> Guide)
{
	TArray<double> Power;
	TArray<FCurveMetric> Weights;
	Weights.SetNum(Graph.Goals.Num());
	if (!Guide.IsEmpty()) Power.Init(0., Graph.Variables.Num());
	for (const auto& Row : Start.Rows)
	{
		if (!Graph.Goals.IsValidIndex(Row.Goal)) continue;
		Weights[Row.Goal].Weight = Row.Weight;
		if (Guide.IsEmpty() || !Graph.Goals[Row.Goal].IsMarker()) continue;
		for (const auto& C : Row.Columns)
			Power[C.Variable] = FMath::Max(Power[C.Variable], Row.Weight * C.Residual.SizeSquared());
	}
	if (Guide.IsEmpty()) return Weights;
	for (const auto& Row : Start.Rows)
	{
		if (!Guide.IsValidIndex(Row.Goal) || !Guide[Row.Goal] || Row.Weight <= 0.) continue;
		const auto& Goal = Graph.Goals[Row.Goal];
		double Lever = 0.;
		for (const auto& C : Row.Columns)
		{
			const auto& Field = Graph.Variables[C.Variable].Field;
			if (Field.Bone == Goal.Bone && Field.Component <= EJointComponent::Orientation)
				Lever = FMath::Max(Lever, Power[C.Variable]);
		}
		if (Lever == 0.) continue;
		// Complete the square in w |r|² + L |r - guide|².
		auto& Metric = Weights[Row.Goal];
		Metric.Weight += Lever;
		Metric.Bias = *Guide[Row.Goal] * (Lever / Metric.Weight);
	}
	return Weights;
}

struct FInternalCurve
{
	FRuleScalar Field;
	FVector Desired;
	double Weight = 0.;
	int32 Axis = 0;

	FVector Residual(const FGoalPose& Pose) const
	{
		const auto& X = Pose.Rules.GetPose()[Field.Bone];
		if (Field.Component == EJointComponent::Orientation)
		{
			FQuat Q = X.Orientation * FQuat::MakeFromRotationVector(Desired).Inverse();
			Q.EnforceShortestArcWith(FQuat::Identity);
			return Q.ToRotationVector();
		}
		FVector Out = FVector::ZeroVector;
		Out[Axis] = X.Rotation[Axis] * (UE_DOUBLE_PI / 180.) - Desired[Axis];
		return Out;
	}
};

// The dynamic prior is a metric on a whole passive path. Solving
// (J'WJ + D) dq = -J'We + D (prediction - q) in the hard tangent applies
// the damped null-space operator (J'WJ + D)^-1 D without constructing a
// dense inverse. In particular, two large opposing columns can cancel.
// Freeze this prior for the full nonlinear solve, including line search.
static void InternalCurves(const FInfluenceGraph& Graph, const FGoalPose& Pose, const FCurveGuide& Guide,
	const FSettings& Settings, bool HasHistory, TMap<int32,FInternalCurve>& Terms)
{
	const auto& Bones = Pose.Program.Skeleton.Bones;
	TArray<double> Drivers;
	Drivers.Init(0., Bones.Num());
	for (const auto& G : Graph.Goals)
	{
		if (G.Channel != EGoalChannel::Position || G.Weight <= 0.) continue;
		int B = G.IsMarker() && G.Anchor.GetTranslation().IsZero() ? Bones[G.Bone].Parent : G.Bone;
		for (; B != INDEX_NONE && !Graph.Ancestor(B, G.ReferenceBone); B = Bones[B].Parent)
			Drivers[B] = FMath::Max(Drivers[B], G.Weight);
		for (int J = G.ReferenceBone; J != INDEX_NONE && J != B; J = Bones[J].Parent)
			Drivers[J] = FMath::Max(Drivers[J], G.Weight);
	}
	for (const auto& G : Graph.Goals)
		if (G.Channel == EGoalChannel::Orientation && G.Weight > 0.) Drivers[G.Bone] = 0.;
	for (int I = 0; I < Graph.Variables.Num(); ++I)
	{
		const auto& V = Graph.Variables[I];
		const auto C = V.Field.Component;
		const int B = V.Field.Bone;
		if (C > EJointComponent::Orientation || Drivers[B] <= 0.) continue;
		const auto* Path = Guide.Internal.Find(B);
		if (!Path && !HasHistory) continue;
		const auto& Predicted = Pose.Rules.GetPose()[B];
		const double* Override = Settings.Stiffness.Find(V.Field);
		const double S = Override ? *Override : Settings.DefaultStiffness;
		const double H = Settings.Omega * Settings.Seconds;
		// Express the velocity residual in per-step radians. Increasing
		// dt reduces its influence; a co-timed sample never invents a rate.
		const double Carry = HasHistory ? FMath::Min(1., Settings.LocalInertia / FMath::Max(1.e-8, H*H)) * (.12 + .16*S) : 0.;
		const double Fit = Path ? .35 : 0.;
		if (Fit + Carry <= 0.) continue;
		FVector Target;
		if (C == EJointComponent::Orientation)
		{
			FQuat Q = Predicted.Orientation;
			if (Path) Q = FQuat::Slerp(Q, FQuat::MakeFromRotationVector(*Path), Fit/(Fit + Carry));
			Q.EnforceShortestArcWith(FQuat::Identity);
			Target = Q.ToRotationVector();
		}
		else
		{
			Target = Predicted.Rotation * (UE_DOUBLE_PI / 180.);
			if (Path) Target += (*Path - Target) * (Fit/(Fit + Carry));
		}
		Terms.Add(I, {V.Field, Target, Drivers[B] * (Fit + Carry), C == EJointComponent::Orientation ? V.Axis : AxisOf(C)});
	}
}

// Dwell observations share the existing FK and sparse derivative pass.
// A one-dimensional row in the observed lateral direction leaves lift,
// rolling and the path imposed by the driven endpoints free.
struct FCurveObservations
{
	TArray<FGoalQuery> Queries;
	TArray<FGoal> Points;
	TArray<FGoalSample> Anchors;
	TArray<FGoalColumns> Layouts;

	void Prepare(const FInfluenceGraph& G, TConstArrayView<FGoalSample> Samples, TConstArrayView<FCurveDwell> Dwells)
	{
		const int Prefix = G.Goals.Num() - Samples.Num();
		if (Dwells.IsEmpty() && !Prefix) return;
		Queries.Reserve(Samples.Num() + Dwells.Num());
		for (int I = 0; I < Samples.Num(); ++I)
			Queries.Add({&G.Goals[Prefix+I], &G.Layout[Prefix+I], &Samples[I], Prefix+I});
		Points.Reserve(Dwells.Num());
		Anchors.Reserve(Dwells.Num());
		Layouts.Reserve(Dwells.Num());
		for (const auto& D : Dwells)
		{
			const auto& Vars = G.BoneVariables[D.Bone];
			if (Vars.IsEmpty() || D.Weight <= 0.) continue;
			auto& L = Layouts.AddDefaulted_GetRef();
			L.Group = G.VariableGroup[Vars[0]];
			L.Possible = Vars;
			L.ViaDerived = G.BoneDerivedVariables[D.Bone];
			auto& P = Points.AddDefaulted_GetRef();
			P.Bone = D.Bone;
			P.Axes = 1;
			P.Weight = D.Weight;
			auto& Anchor = Anchors.AddDefaulted_GetRef();
			Anchor.Expected.Value = FVector4d(0.,0.,0.,0.);
			Anchor.FrozenReferenceWorld = FTransform(FQuat::FindBetweenNormals(FVector::ForwardVector, D.Tangent), D.Point);
			Queries.Add({&P, &L, &Anchor, Prefix + Queries.Num()});
		}
	}
};

bool ConstrainCurve(const Hard::FPlan& Plan, FGoalPose& Pose, const FSettings& Settings,
                    Hard::FEvaluation& Checked, int32& FK, bool Prediction)
{
	AssetEdit::FIssue Issue;
	if (!Plan.SetFixed(Pose, Issue) || !Plan.Evaluate(Pose, false, Checked, Issue)) return false;
	FK += Checked.FK;
	if (Certified(Checked)) return true;
	if (Plan.Samples.IsEmpty() || !Checked.Proofs.IsEmpty() || !Checked.Uncovered.IsEmpty()) return false;
	// Normal correction only. Never rescan unrelated target-null directions
	// to fix a second-order endpoint drift after a feasible tangent step.
	auto Budget = Settings.HardBudget;
	Budget.MaxProbeDirections = 0;
	if (!Prediction) Budget.Iterations = FMath::Min(Budget.Iterations, 3);
	auto Correction = Hard::Recover(Plan, Pose, Budget, Issue);
	FK += Correction.FK;
	if (Correction.Status != Hard::EStatus::Feasible || Plan.CheckCancelled(Issue)) return false;
	Checked = MoveTemp(Correction.Final);
	return Certified(Checked);
}

// Start from the damped free motion. A relative goal observes only the
// columns that move one frame with respect to the other. In particular the
// common ancestors of two rigid frames cannot help close that error.
bool TrackCurves(const Hard::FPlan& Plan, TConstArrayView<FGoalSample> Samples, FGoalPose& Pose,
	const FSettings& Settings, Hard::FEvaluation& Checked, int32& Iterations, int32& FK,
	const FCurveGuide& Guide, bool HasHistory)
{
	const auto& Graph = Plan.Graph;
	FCurveObservations Extra;
	Extra.Prepare(Graph, Samples, Guide.Dwells);
	AssetEdit::FIssue Issue;
	// At the initial depth, express image errors in the same units as a 3-D
	// marker in the tangent plane. Freeze that metric during this solve. The
	// projection and its Jacobian still use the current trial depth.
	TArray<FVector> ImageScale;
	if (Graph.Goals.ContainsByPredicate([](const FGoal& G) { return G.IsProjection(); }))
		ImageScale.Init(FVector::ZeroVector, Graph.Goals.Num());
	bool First = true;
	auto Measure = [&](bool Derivatives, FGoalEvaluation& Out) {
		const bool Ok = Extra.Queries.IsEmpty() ?
			Solve::Evaluate(Graph, Pose, Plan.ComponentWorld, Samples, Derivatives, Out, Issue) :
			Solve::EvaluateQueries(Graph, Pose, Plan.ComponentWorld, Extra.Queries, Derivatives, Out, Issue);
		if (!Ok || ImageScale.IsEmpty()) return Ok;
		for (auto& Row : Out.Rows)
		{
			if (!ImageScale.IsValidIndex(Row.Goal)) continue;
			const auto& G = Graph.Goals[Row.Goal];
			if (!G.IsProjection()) continue;
			FVector& S = ImageScale[Row.Goal];
			if (First && !Row.bMissing)
			{
				const double W = 2. * Row.RelativePoint.X * FMath::Tan(.5 * FMath::DegreesToRadians(G.Spec.CameraHFovDegrees));
				S = FVector(W, W / G.Spec.CameraAspect, 0.) / Graph.Groups[Row.Group].LengthCm;
			}
			// A line search cannot claim improvement by moving a visible point
			// behind the camera. A missing seed supplies no force in this pass.
			if (Row.bMissing && !S.IsZero()) return false;
			Row.Error *= S;
			for (auto& C : Row.Columns) C.Residual *= S;
		}
		First = false;
		return true;
	};
	TArray<FCurveMetric> Weights;
	TMap<int32, FInternalCurve> Internal;
	InternalCurves(Graph, Pose, Guide, Settings, HasHistory, Internal);
	auto Energy = [&](const FGoalEvaluation& E) {
		double Sum = 0.;
		for (const auto& R : E.Rows)
			Sum += Weights[R.Goal].Weight * (R.Error - Weights[R.Goal].Bias).SizeSquared();
		for (const auto& T : Internal)
			Sum += T.Value.Weight * FMath::Square(T.Value.Residual(Pose)[T.Value.Axis]);
		return Sum;
	};
	// A warm pilot estimates a small change. The first sample has no previous
	// pose: truncating that solve bakes the distance from the reference pose
	// into the smoothed internal guide and creates a spurious first step.
	const int FullBudget = 2 * Settings.Iterations;
	int Budget = Guide.Pilot && HasHistory ? FMath::Min(4, FullBudget) : FullBudget;
	// Long rigid offsets can make the tangent model unreliable, especially
	// when nonlinear joint projection redirects a descent step. A line search
	// alone keeps the same direction. Scale the next normal equations by
	// their own per-coordinate curvature, within the existing pass budget.
	const bool Rigid = !Guide.FramePositions.IsEmpty();
	double Damping = 0.;
	for (int Pass = 0; Pass < Budget; ++Pass)
	{
		if (Plan.CheckCancelled(Issue)) return false;
		FGoalEvaluation Current;
		if (!Measure(true, Current)) return false;
		FK += Current.FK;
		TArray<int32> Local, Columns;
		Local.Init(INDEX_NONE, Graph.Variables.Num());
		for (const auto& R : Current.Rows)
		{
			// A world-space preference cannot introduce new variables,
			// especially common ancestors cancelled by relative targets.
			if (R.Goal >= Graph.Goals.Num()) continue;
			// A satisfied endpoint can still supply the compensating
			// rotation for motion in its parent's null space.
			if (R.Error.SizeSquared() <= FMath::Square(.05 * R.Tolerance) && !R.Columns.ContainsByPredicate(
				[&](const auto& C) { return Internal.Contains(C.Variable); })) continue;
			for (const auto& C : R.Columns)
				if (Local[C.Variable] == INDEX_NONE && C.Residual.SizeSquared() > 1.e-20)
					Local[C.Variable] = Columns.Add(C.Variable);
		}
		const int N = Columns.Num();
		if (!N) break;
		if (Pass == 0)
		{
			Weights = CurveWeights(Graph, Current, Guide.Errors);
			// Point errors are divided by the group's length, while angles are
			// in radians. Match the turn cost to the displacement of a long
			// local offset. Keep unit angular cost near the bone origin.
			for (int32 J : Guide.AutoFrameTurns)
			{
				const double L = Graph.Groups[Graph.Layout[J].Group].LengthCm;
				const double D2 = Graph.Goals[J].Anchor.GetTranslation().SizeSquared();
				Weights[J].Weight *= FMath::Max(1., D2 / FMath::Square(L));
			}
			for (const auto& Point : Extra.Points) Weights.Add({Point.Weight, FVector::ZeroVector});
		}
		// All observations that share the selected coordinates contribute,
		// including initially satisfied parent-local orientation targets.
		TArray<double> H, F, Zero;
		H.Init(0., N*N);
		F.Init(0., N);
		Zero.Init(0., N);
		for (const auto& R : Current.Rows)
			for (const auto& A : R.Columns)
			{
				const int I = Local[A.Variable];
				if (I == INDEX_NONE) continue;
				const auto& Metric = Weights[R.Goal];
				F[I] += Metric.Weight * A.Residual.Dot(R.Error - Metric.Bias);
				for (const auto& B : R.Columns)
				{
					const int J = Local[B.Variable];
					if (J != INDEX_NONE) H[I*N+J] += Metric.Weight * A.Residual.Dot(B.Residual);
				}
			}
		for (int I = 0; I < N; ++I)
		{
			if (const auto* T = Internal.Find(Columns[I]))
			{
				H[I*N+I] += T->Weight;
				F[I] += T->Weight * T->Residual(Pose)[T->Axis];
			}
			const auto* Override = Settings.Stiffness.Find(Graph.Variables[Columns[I]].Field);
			const double S = Override ? *Override : Settings.DefaultStiffness;
			H[I*N+I] += ((1. + 8. * S*S) * 1.e-5 + Damping) * FMath::Max(1., H[I*N+I]);
		}

		// Solve in the feasible tangent, then re-evaluate the actual nonlinear
		// intervals and coupled regions on every candidate before acceptance.
		Hard::FEvaluation Tangent;
		if (!Plan.Evaluate(Pose, true, Tangent, Issue)) return false;
		TArray<Hard::FLinearRow> Bounds;
		for (const auto& R : Tangent.Rows)
		{
			Hard::FLinearRow L;
			L.Equality = R.Equality;
			L.B = R.Equality ? 0. : -FMath::Max(0., R.Normalized());
			for (const auto& Term : R.Jacobian)
				if (Local[Term.Column] != INDEX_NONE)
					L.A.Add({Local[Term.Column], Term.Value / R.Tolerance});
			if (!L.A.IsEmpty()) Bounds.Add(MoveTemp(L));
		}
		Hard::FQPSolution Step;
		++Iterations;
		// A fixed number of face changes is not a measure of infeasibility.
		// Allow a sweep of the local bounds. At the budget the active-set
		// iterate is only a proposed direction, subject to the identical
		// nonlinear hard checks and actual energy descent below.
		const int Changes = FMath::Max(Settings.HardBudget.ActiveChanges, 2 * FMath::Min(N, Bounds.Num()));
		const auto Status = Hard::ActiveSet(H, F, Bounds, Zero, Changes, Step);
		if (Status == Hard::EQP::Invalid || Step.X.Num() != N ||
		    Step.X.ContainsByPredicate([](double V) { return !FMath::IsFinite(V); }))
			return false;
		double MaxStep = 0.;
		for (const double V : Step.X) MaxStep = FMath::Max(MaxStep, FMath::Abs(V));
		if (MaxStep < 1.e-5) break;
		const auto Base = Pose.Rules.GetPose();
		const double Before = Energy(Current);
		bool Accepted = false;
		double Fraction = FMath::Min(1., .35 / MaxStep);
		for (int Backtrack = 0; Backtrack < 5; ++Backtrack, Fraction *= .5)
		{
			auto X = Base;
			bool Valid = true;
			for (int I = 0; I < N; ++I)
			{
				const int K = Columns[I];
				const auto& Var = Graph.Variables[K];
				Valid &= Solve::Increment(Var, Fraction * Step.X[I], Graph.Groups[Graph.VariableGroup[K]].LengthCm,
				                         X[Var.Field.Bone]);
			}
			double Error;
			AssetEdit::FIssue Trial;
			Hard::FEvaluation HardPose;
			if (!Valid || !RuleCompiler::ProjectJointLimits(Pose.Program, Pose.Rules, X, Error, Trial) ||
			    !ConstrainCurve(Plan, Pose, Settings, HardPose, FK, false)) continue;
			FGoalEvaluation Candidate;
			if (!Measure(false, Candidate)) continue;
			FK += Candidate.FK;
			const double After = Energy(Candidate);
			if (After >= Before - 1.e-15) continue;
			Checked = MoveTemp(HardPose);
			if (Rigid)
			{
				double Descent = 0.;
				for (int I = 0; I < N; ++I) Descent -= F[I] * Step.X[I];
				const double Gain = (Before - After) / FMath::Max(1.e-15, Fraction * (2. - Fraction) * Descent);
				if (Backtrack || Gain < .25) Damping = FMath::Clamp(Damping * 4., 1.e-3, 1.);
				else if (Gain > .75) Damping *= .25;
			}
			if (Before - After <= 1.e-6 * Before) return true;
			// Only extend a cold start while it is still taking successful
			// trust-region-limited steps. Never extend a stall or a warm pass.
			if (!HasHistory && Pass + 1 == Budget && Budget < 2 * FullBudget && !Backtrack && MaxStep > .35)
				++Budget;
			Accepted = true;
			break;
		}
		if (!Accepted)
		{
			for (int B = 0; B < Base.Num(); ++B) Pose.Rules.SetPose(B, Base[B]);
			if (!Pose.Rules.Evaluate(Issue)) return false;
			if (!Rigid || Damping >= 1.) return true;
			Damping = FMath::Clamp(Damping * 10., 1.e-3, 1.);
		}
	}
	return true;
}

bool Track(const Hard::FPlan &P, TConstArrayView<FGoalSample> Samples, FGoalPose &C, const FSettings &S, FResult &Out,
           AssetEdit::FIssue &I, TConstArrayView<TArray<FJointCoordinates>> RecoverySeeds)
{
	if (!SettingsValid(S) || S.HardBudget.OnlyGroup != INDEX_NONE || S.HardBudget.Iterations < 0 ||
	    S.HardBudget.ActiveChanges < 0 || S.HardBudget.Halvings < 0 || !(S.HardBudget.Trust > 0.) ||
	    !FMath::IsFinite(S.HardBudget.Trust) || P.Program != &C.Program ||
	    P.Samples.Num() + Samples.Num() != P.Graph.Goals.Num())
		return Invalid(I, TEXT("Use this frame's exact active target samples and finite step settings."));
	FResult R;
	R.Plan = &P;
	R.Samples.Append(Samples.GetData(), Samples.Num());
	if (!P.SetFixed(C, I) || !P.Evaluate(C, false, R.Hard, I))
		return false;
	if (Certified(R.Hard))
		R.Status = Hard::EStatus::Feasible;
	else if (!R.Hard.Proofs.IsEmpty())
		R.Status = Hard::EStatus::ProvenConflict;
	else if (R.Hard.NumericFeasible() && !R.Hard.Uncovered.IsEmpty())
		R.Status = Hard::EStatus::UnknownCoverage;
	else if (RecoverySeeds.Num()==1 && TryIncomingPrediction(P,C,RecoverySeeds[0],R.Hard))
		R.Status=Hard::EStatus::Feasible;
	else
	{
		auto Recovered = Hard::Recover(P, C, S.HardBudget, I, RecoverySeeds);
		if (P.CheckCancelled(I)) return false;
		R.Status = Recovered.Status;
		R.ContactCorrections = Recovered.ContactCorrections;
		R.Hard = MoveTemp(Recovered.Final);
	}
	if (R.Status != Hard::EStatus::Feasible)
	{
		const auto Status = R.Status;
		Out = MoveTemp(R);
		return Status != Hard::EStatus::InvalidInput;
	}
	auto Accepted = C.Rules.GetPose();
	auto Revert = [&]() {
		for (int J = 0; J < Accepted.Num(); ++J)
			C.Rules.SetPose(J, Accepted[J]);
	};
	for (int J = 0; J < P.Graph.Groups.Num(); ++J)
	{
		const double T = FPlatformTime::Seconds();
		auto &Metric = R.Metrics.AddDefaulted_GetRef();
		auto &Stats = R.Groups.AddDefaulted_GetRef();
		Metric.Group = J;
		Metric.Columns = P.Graph.Groups[J].Variables;
		FPass Pass(R, C, S, Metric, Stats, nullptr);
		FVisit Initial;
		if (!Pass.Measure(false, Initial, I, false))
		{
			Revert();
			return false;
		}
		if (Initial.Reached || Metric.Columns.IsEmpty() || Pass.TryParentTargets(Initial))
		{
			Stats.Milliseconds = 1000. * (FPlatformTime::Seconds() - T);
			continue;
		}
		if (!BuildMetric(P, J, C, S, Metric, I))
		{
			Revert();
			return false;
		}
		Stats.FK += Metric.MetricFK;

		if (!Pass.Run(I))
		{
			Revert();
			return false;
		}
		Stats.Milliseconds = 1000. * (FPlatformTime::Seconds() - T);
	}
	if (!Finalize(R, C, true, I))
	{
		Revert();
		return false;
	}
	Out = MoveTemp(R);
	return true;
}
bool Refine(FResult &R, FGoalPose &C, const FSettings &S, const FObjective &O, AssetEdit::FIssue &I)
{
	if (!O)
		return Invalid(I, TEXT("Missing secondary objective."));
	const FConstrainedObjective Adapter = [&](const FGroupMetric &M, FGoalPose &P, const Hard::FEvaluation &, bool D,
	                                          TArray<FResidual> &Rows,
	                                          AssetEdit::FIssue &Issue) { return O(M, P, D, Rows, Issue); };
	return Refine(R, C, S, Adapter, I);
}
bool Refine(FResult &R, FGoalPose &C, const FSettings &S, const FConstrainedObjective &O, AssetEdit::FIssue &I)
{
	return Refine(R, C, S, O, I, {});
}
bool Refine(FResult &R, FGoalPose &C, const FSettings &S, const FConstrainedObjective &O, AssetEdit::FIssue &I,
            TConstArrayView<FContinuingTarget> PriorOffsets, FProbeFollowTrials* ProbeFollow)
{
	if (!O || !SettingsValid(S) || R.Status != Hard::EStatus::Feasible || !R.Plan || R.Plan->Program != &C.Program)
		return Invalid(I,
		               TEXT("Secondary optimization requires an accepted hard-feasible tracking frame and objective."));
	// Work on the same accepted state; a failed callback or final check must leave the entry pose and readback intact.
	auto Accepted = C.Rules.GetPose();
	const auto Channels = R.Channels;
	const auto Hard = R.Hard;
	auto Revert = [&]() {
		for (int J = 0; J < Accepted.Num(); ++J)
			C.Rules.SetPose(J, Accepted[J]);
		R.Channels = Channels;
		R.Hard = Hard;
	};
	if (!Finalize(R, C, false, I))
	{
		Revert();
		return false;
	}
	for (int J = 0; J < R.Metrics.Num(); ++J)
	{
		const double T = FPlatformTime::Seconds();
		if (!R.Metrics[J].Prepared)
		{
			if (!BuildMetric(*R.Plan, J, C, S, R.Metrics[J], I))
			{
				Revert();
				return false;
			}
			R.Groups[J].FK += R.Metrics[J].MetricFK;
		}
		FPass Pass(R, C, S, R.Metrics[J], R.Groups[J], &O);
		Pass.ProbeFollow = ProbeFollow;
		Pass.PriorOffsets = PriorOffsets;
		if (!Pass.Run(I))
		{
			Revert();
			return false;
		}
		R.Groups[J].Milliseconds += 1000. * (FPlatformTime::Seconds() - T);
	}
	if (!Finalize(R, C, false, I))
	{
		Revert();
		return false;
	}
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Solve::Tracking
