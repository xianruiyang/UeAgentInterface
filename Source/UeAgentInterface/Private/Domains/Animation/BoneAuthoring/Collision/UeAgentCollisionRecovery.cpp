#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionRecovery.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionContact.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneFollowMargins.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneSteps.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "HAL/PlatformTime.h"
#include "Dom/JsonObject.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonSerializer.h"
namespace UE::UAI::BoneAuthoring::Collision
{
using namespace Solve;
namespace
{
double Defect(const FWitness &W, double Error)
{
	if (W.Allowed || W.Kind == EFeature::Nearest || W.Kind == EFeature::Touch)
		return 0.;
	if (W.SignedGap)
		return FMath::Max(0., -*W.SignedGap - Error);
	return FMath::Max(Error, W.Kind == EFeature::Coplanar ? FMath::Sqrt(FMath::Max(0., W.Measure)) : W.Measure);
}
bool SamePair(const FObservedPair &A, const FObservedPair &B)
{
	return A.Sample.Id[0] == B.Sample.Id[0] && A.Sample.Id[1] == B.Sample.Id[1];
}
bool RecoveryFailure(FRecoveryResult& Result, const TCHAR* Stage)
{
	Result.Source = Stage;
	return false;
}
double Cost(TConstArrayView<FObservedPair> Pairs)
{
	double Sum = 0.;
	for (const auto &X : Pairs)
	{
		double Worst = 0.;
		for (const auto& W : X.Sample.Witnesses)
			Worst = FMath::Max(Worst,Defect(W,X.Sample.ErrorCm));
		Sum += FMath::Square(Worst);
	}
	return FMath::Sqrt(Sum);
}
bool Preserved(TConstArrayView<FObservedPair> Base, TConstArrayView<FObservedPair> Trial)
{
	for (const auto &X : Trial)
		if (!PreservesPair(Base, X))
			return false;
	for (const auto &X : Base)
		if (!Trial.ContainsByPredicate([&](const auto &Y) { return SamePair(X, Y); }))
			return false;
	return true;
}
struct FLocalStep
{
	TArray<int> Global, Groups;
	TMap<int, int> Local;
	TArray<double> Metric;
	TArray<Hard::FLinearRow> H0;
	double L = 1.;
};
bool BuildLocal(const Hard::FPlan &P, FGoalPose &Pose, const Tracking::FSettings &S,
                TArray<Tracking::FGroupMetric> &Metrics, const TSet<int> &Groups, FLocalStep &Out,
                AssetEdit::FIssue &Issue, FString& Failure)
{
	for (int G : Groups)
	{
		if (!Metrics.IsValidIndex(G))
		{
			Failure = FString::Printf(TEXT("Missing local metric for group %d (available groups %d)."), G, Metrics.Num());
			return false;
		}
		auto &M = Metrics[G];
		if (!M.Prepared && !Tracking::BuildMetric(P, G, Pose, S, M, Issue))
		{
			Failure = FString::Printf(TEXT("Could not build the local metric for group %d."), G);
			return false;
		}
		Out.Groups.Add(G);
		Out.L = FMath::Max(Out.L, P.Graph.Groups[G].LengthCm);
		for (int V : M.Columns)
			Out.Local.Add(V, Out.Global.Add(V));
	}
	int N = Out.Global.Num();
	Out.Metric.Init(0., N * N);
	for (int G : Out.Groups)
	{
		const auto &M = Metrics[G];
		int Count = M.Columns.Num();
		for (int I = 0; I < Count; ++I)
			for (int J = 0; J < Count; ++J)
				Out.Metric[Out.Local[M.Columns[I]] * N + Out.Local[M.Columns[J]]] = M.StepMetric[I * Count + J];
	}
	Hard::FEvaluation H;
	if (!P.Evaluate(Pose, true, H, Issue))
	{
		Failure = TEXT("Could not evaluate the hard rows for the local recovery pose.");
		return false;
	}
	if (!H.NumericFeasible() || !H.Proofs.IsEmpty() || !H.Uncovered.IsEmpty())
	{
		Failure = TEXT("The local recovery pose failed the original hard check.") + DescribeRecoveryHardFailure(P, H);
		return false;
	}
	for (const auto &R : H.Rows)
	{
		Hard::FLinearRow Bound;
		Bound.Equality = R.Equality;
		Bound.B = R.Equality ? 0. : -FMath::Max(0., R.Raw);
		for (const auto &Col : R.Jacobian)
			if (const auto *K = Out.Local.Find(Col.Column))
				Bound.A.Add({*K, Col.Value});
		if (!Bound.A.IsEmpty())
			Out.H0.Add(MoveTemp(Bound));
	}
	return true;
}
void Set(const TArray<FJointCoordinates> &Values, TConstArrayView<int> Bones, FGoalPose &Q)
{
	for (int B : Bones)
		Q.Rules.SetPose(B, Values[B]);
}

// A newly encountered surface can join two groups which were separate at the base pose.
// Use both groups' original soft targets and hard rows on their common contact displacement.
bool TrackAtContact(const Hard::FPlan& P, FGoalPose& Pose, const Tracking::FSettings& Settings,
                    TArray<Tracking::FGroupMetric>& Metrics, FContactFrame& Contacts,
                    TFunctionRef<bool(TArray<FObservedPair>&, bool&)> Inspect, TArray<FObservedPair>& Accepted,
                    FRecoveryResult& Stats, AssetEdit::FIssue& Issue)
{
	if ((Contacts.Goals.IsEmpty() && !Contacts.HasDrive()) || !Contacts.HasContacts())
		return true;
	Contacts.SetIterationBase(Pose);
	double Trust = Settings.HardBudget.Trust;
	int BranchAttempt = 0;
	bool CoupledDescent = true;
	for (int I = 0; I < Settings.HardBudget.Iterations; ++I)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		TArray<FContactFrame::FConstraint> ContactRows;
		Contacts.Linearize(Pose, ContactRows, true);
		TSet<int> Groups;
		for (const auto& Row : ContactRows)
			for (const auto& C : Row.Columns)
				Groups.Add(P.Graph.VariableGroup[C.Variable]);
		if (Groups.IsEmpty()) break;
		FLocalStep Local;
		if (!BuildLocal(P, Pose, Settings, Metrics, Groups, Local, Issue, Stats.Source)) return false;
		TArray<FGoalQuery> Goals;
		for (int J = 0; J < Contacts.Goals.Num(); ++J)
		{
			const int ID = J + P.Samples.Num();
			Goals.Add({&P.Graph.Goals[ID], &P.Graph.Layout[ID], &Contacts.Goals[J], ID});
		}
		FGoalEvaluation Measured;
		TSet<int> Closing, Support;
		if (!Contacts.Classify(Pose, ContactRows, Measured, Closing, Support, Issue))
			return RecoveryFailure(Stats, TEXT("Could not classify the contact rows for the tracking step."));
		TArray<FContactFrame::FConstraint> Pressed;
		Contacts.PressureRows(Pose, Pressed, true);
		TArray<TPair<int, const FJointCoordinates*>, TInlineAllocator<8>> Drives;
		if (Contacts.HasDrive())
			for (int J = 0; J < Local.Global.Num(); ++J)
				if (const auto* Target = Contacts.DriveTarget(P.Graph.Variables[Local.Global[J]].Field))
					Drives.Emplace(J, Target);
		if (Goals.IsEmpty() && Drives.IsEmpty() && Pressed.IsEmpty()) break;
		const auto DriveError = [&](const auto& Drive) {
			const auto& Variable = P.Graph.Variables[Local.Global[Drive.Key]];
			return Follow::Difference(Variable, Pose.Rules.GetPose()[Variable.Field.Bone], *Drive.Value, Local.L);
		};
		auto SupportOffset = [&](int J) -> FVector {
			const auto& R = Measured.Rows[J];
			if (!Closing.Contains(R.Goal))
			{
				if (const auto* Offset = Settings.ContactSupportOffsets.Find(R.Goal)) return *Offset;
				if (Support.Contains(R.Goal)) return R.Error;
			}
			return FVector::ZeroVector;
		};
		auto Energy = [&](const FGoalEvaluation& E, bool AllowYield = true) {
			double Value = AllowYield ? Contacts.PressureCost(Pose) : 0.;
			for (int J = 0; J < E.Rows.Num(); ++J)
			{
				const auto& R = E.Rows[J];
				const FVector Error = AllowYield ? R.Error - SupportOffset(J) : R.Error;
				Value += R.Weight * Error.SizeSquared();
			}
			for (const auto& Drive : Drives)
				Value += FMath::Square(DriveError(Drive));
			return Value;
		};
		Stats.AimSupport += Support.Num();
		const double Before = Energy(Measured);
		// If simultaneous closure is blocked, move one unfinished target while both contact
		// surfaces remain mobile. The other target Jacobians still penalize their displacement.
		// A rejected attempt rotates priority only among the measured contact's movable bones.
		int Driver = INDEX_NONE;
		if (!CoupledDescent)
		{
			TSet<int> ContactBones;
			for (const auto& C : ContactRows)
				for (const auto& Col : C.Columns)
					ContactBones.Add(P.Graph.Variables[Col.Variable].Field.Bone);
			TArray<const FGoalRow*> Drivers;
			for (const auto& R : Measured.Rows)
				if (ContactBones.Contains(P.Graph.Goals[R.Goal].Bone) && R.Error.Size() > R.Tolerance &&
					(Closing.IsEmpty() || Closing.Contains(R.Goal)))
					Drivers.Add(&R);
			if (Drivers.IsEmpty()) break;
			Drivers.Sort([](const FGoalRow& A, const FGoalRow& B) {
				return A.Weight * A.Error.SizeSquared() > B.Weight * B.Error.SizeSquared();
			});
			Driver = Drivers[BranchAttempt % Drivers.Num()]->Goal;
		}
		const int N = Local.Global.Num();
		TArray<double> H = Local.Metric, F, Zero;
		for (double& X : H) X *= 1.e-5;
		F.Init(0., N);
		Zero.Init(0., N);
		for (const auto& Drive : Drives)
		{
			F[Drive.Key] += DriveError(Drive);
			H[Drive.Key * N + Drive.Key] += 1.;
		}
		for (int RowIndex = 0; RowIndex < Measured.Rows.Num(); ++RowIndex)
		{
			const auto& R = Measured.Rows[RowIndex];
			const FVector Error = R.Error - SupportOffset(RowIndex);
			const double W = P.Graph.Goals[R.Goal].Weight;
			for (const auto& A : R.Columns)
			{
				const int* Index = Local.Local.Find(A.Variable);
				if (!Index) continue;
				const int J = *Index;
				if (Driver == INDEX_NONE || Driver == R.Goal)
					F[J] += W * A.Residual.Dot(Error);
				for (const auto& B : R.Columns)
					if (const auto* K = Local.Local.Find(B.Variable)) H[J*N + *K] += W * A.Residual.Dot(B.Residual);
			}
		}
		for (const auto& Contact : Pressed)
		{
			if (!Contact.HasGapDerivative()) continue;
			Hard::FSparse Gradient;
			for (const auto& Col : Contact.Columns)
				if (const int* J = Local.Local.Find(Col.Variable))
					Gradient.Add({*J, Contact.Normal.Dot(Col.Relative) / Contact.Radius});
			const double Residual = Contact.GapResidual();
			for (const auto& A : Gradient)
			{
				F[A.Column] += Contact.Feature.PressureWeight * A.Value * Residual;
				for (const auto& B : Gradient)
					H[A.Column*N+B.Column] += Contact.Feature.PressureWeight * A.Value * B.Value;
			}
		}
		auto Bounds = MoveTemp(Local.H0);
		for (const auto& Contact : ContactRows)
		{
			Hard::FLinearRow Row;
			Row.B = -FMath::Max(0., Contact.Gap);
			for (const auto& C : Contact.Columns)
			{
				const double V = Contact.Normal.Dot(C.Relative);
				if (FMath::Abs(V) > 1.e-10) Row.A.Add({Local.Local[C.Variable], V});
			}
			if (!Row.A.IsEmpty()) Bounds.Add(MoveTemp(Row));
		}
		Stats.ContactRows += ContactRows.Num();
		TArray<int> Bones;
		for (int J = 0; J < N; ++J)
		{
			Bounds.Add({{{J, 1.}}, -Trust});
			Bounds.Add({{{J, -1.}}, -Trust});
			Bones.AddUnique(P.Graph.Variables[Local.Global[J]].Field.Bone);
		}
		Hard::FQPSolution Step;
		if (Hard::ActiveSet(H, F, Bounds, Zero, Settings.HardBudget.ActiveChanges, Step) == Hard::EQP::Invalid ||
		    Step.X.Num() != N || !Step.X.ContainsByPredicate([](double X){return FMath::Abs(X) > 1.e-7;}))
		{
			++Stats.AimFlat;
			CoupledDescent = false;
			++BranchAttempt;
			continue;
		}
		Stats.Factors += Step.Factorizations;
		const auto Base = Steps::Save(Pose, Bones);
		bool Improved = false, Projected = false, AddedFace = false;
		for (int Half = 0; Half <= Settings.HardBudget.Halvings; ++Half)
		{
			Steps::Restore(Pose, Base);
			++Stats.Trials;
			if (!Steps::Move(Pose, P.Graph, Local.Global, Step.X, FMath::Pow(.5, Half))) continue;
			Hard::FEvaluation Hard;
			FGoalEvaluation TrialGoals;
			if (!P.Evaluate(Pose, false, Hard, Issue))
				return RecoveryFailure(Stats, TEXT("Could not evaluate the hard rows of the contact tracking trial."));
			if (!Hard.NumericFeasible() || !Hard.Proofs.IsEmpty() || !Hard.Uncovered.IsEmpty())
			{ ++Stats.AimHard; continue; }
			if (!EvaluateQueries(P.Graph, Pose, P.ComponentWorld, Goals, false, TrialGoals, Issue))
				return RecoveryFailure(Stats, TEXT("Could not evaluate the goals of the contact tracking trial."));
			if (Energy(TrialGoals) >= Before - 1.e-12) { ++Stats.AimEnergy; continue; }
			TArray<FObservedPair> Trial;
			bool Safe = false;
			if (!Inspect(Trial, Safe)) return RecoveryFailure(Stats, TEXT("Could not observe the contact tracking trial."));
			if (!Safe)
			{
				++Stats.AimBlocked;
				AddedFace = Contacts.Discover(Trial, Pose);
				Stats.AimFaces += AddedFace;
				if (CoupledDescent && AddedFace) break;
				// A tangent of an articulated surface can cut the adjacent triangle at finite
				// step length. Retract that small forward step along its measured contact normals.
				// Judge target progress only after the two displacements have been composed.
				if (!CoupledDescent && !Projected && Half >= 2)
				{
					Projected = true;
					TArray<FContactFrame::FConstraint> AtTrial;
					Contacts.Linearize(Pose, AtTrial);
					FLocalStep Correction;
					if (!BuildLocal(P, Pose, Settings, Metrics, Groups, Correction, Issue, Stats.Source)) return false;
					TArray<FGapRow> Gaps;
					for (const auto& C : AtTrial)
					{
						FGapRow Row;
						Row.Gap = (C.Gap - 2. * C.Error) / Correction.L;
						Row.Protect = Row.Gap >= 0.;
						for (const auto& D : C.Columns)
							if (const int* Index = Correction.Local.Find(D.Variable))
							{
								const double V = C.Normal.Dot(D.Relative) / Correction.L;
								if (FMath::Abs(V) > 1.e-10) Row.Gradient.Add({*Index, V});
							}
						if (!Row.Gradient.IsEmpty()) Gaps.Add(MoveTemp(Row));
					}
					FStepSolution Relief;
					if (Gaps.ContainsByPredicate([](const FGapRow& R){return R.Gap < 0.;}) &&
					    RecoveryStep(Correction.Metric, Correction.Global.Num(), Correction.H0, Gaps, Trust, 1.e-7, Relief) &&
					    Steps::Move(Pose, P.Graph, Correction.Global, Relief.Delta, 1.))
					{
						++Stats.AimProjected;
						if (!P.Evaluate(Pose, false, Hard, Issue))
							return RecoveryFailure(Stats, TEXT("Could not evaluate the hard rows after contact projection."));
						if (Hard.NumericFeasible() && Hard.Proofs.IsEmpty() && Hard.Uncovered.IsEmpty())
						{
							if (!EvaluateQueries(P.Graph, Pose, P.ComponentWorld, Goals, false, TrialGoals, Issue))
								return RecoveryFailure(Stats, TEXT("Could not evaluate the goals after contact projection."));
							if (Energy(TrialGoals) < Before - 1.e-12)
							{
								if (!Inspect(Trial, Safe)) return RecoveryFailure(Stats, TEXT("Could not observe the projected contact trial."));
								if (!Safe) Stats.AimFaces += Contacts.Discover(Trial, Pose);
							}
						}
					}
				}
			}
			if (Safe)
			{
				Accepted = MoveTemp(Trial);
				++Stats.ContactSteps;
				++Stats.AimAccepted;
				if (!Support.IsEmpty() && Energy(TrialGoals, false) > Energy(Measured, false)) ++Stats.AimYield;
				Trust = CoupledDescent ? Settings.HardBudget.Trust :
					FMath::Max(.015, FMath::Min(Settings.HardBudget.Trust, 2. * Trust * FMath::Pow(.5, Half)));
				BranchAttempt = 0;
				CoupledDescent = true;
				Contacts.SetIterationBase(Pose);
				Improved = true;
				break;
			}
		}
		if (!Improved)
		{
			Steps::Restore(Pose, Base);
			if (CoupledDescent && AddedFace && I < 2) continue;
			if (!CoupledDescent) ++BranchAttempt;
			CoupledDescent = false;
			Trust = FMath::Min(.04, Settings.HardBudget.Trust);
		}
	}
	return true;
}
// A six-vertex observation ranks directions only. It cannot certify clearance, new intersections,
// or the pose obtained after the hard solver retracts an infeasible step.
struct FCrossingProbe
{
	const FVertex* Vertices[2][3] = {};
	double Tolerance = 0., Limit = 0.;

	bool Prepare(const FObservedPair& Pair, const FWitness& Witness)
	{
		if (!Pair.Sample.Complete || Witness.Allowed || Witness.Kind != EFeature::Crossing ||
		    !Pair.Candidate[0] || !Pair.Candidate[1])
			return false;
		const auto& A=Pair.Shapes[0]; const auto& B=Pair.Shapes[1];
		if (A && B && A->ReferenceFolds && A->ReferenceFolds==B->ReferenceFolds &&
			A->ReferenceFolds->MayExempt(Witness.Point[0].Triangle,Witness.Point[1].Triangle))
			return false;
		for (int Side = 0; Side < 2; ++Side)
		{
			const auto& Shape = Pair.Shapes[Side];
			if (!Shape || Shape->Kind != ESurface::Skin)
				return false;
			const auto* Face = Shape->Faces.FindByPredicate([&](const auto& Item) {
				return Item.RenderTriangle == Witness.Point[Side].Triangle;
			});
			if (!Face)
				return false;
			for (int K = 0; K < 3; ++K)
				Vertices[Side][K] = &Shape->Vertices[Face->Vertices[K]];
		}
		Tolerance = Pair.GeometryTolerance;
		Limit = Witness.Measure + Pair.Sample.ErrorCm;
		return true;
	}

	bool Worsens(const Hard::FPlan& Plan, FGoalPose& Pose) const
	{
		FVector Origin = FVector::ZeroVector;
		FVector3f Triangles[2][3];
		for (int Side = 0; Side < 2; ++Side)
			for (int K = 0; K < 3; ++K)
			{
				FVector Point = FVector::ZeroVector;
				for (const auto& Anchor : Vertices[Side][K]->Anchors)
				{
					const int* Bone = Plan.Program->Skeleton.IndexByName.Find(Anchor.Bone);
					FTransform Transform;
					AssetEdit::FIssue Why;
					if (!Bone || !Pose.Rules.ReadComponentTransform(*Bone, Transform, Why))
						return false;
					Point += Transform.TransformPosition(Anchor.Local) * Anchor.Weight;
				}
				if (Side == 0 && K == 0)
					Origin = Point;
				Triangles[Side][K] = FVector3f(Plan.ComponentWorld.TransformVector(Point - Origin));
			}
		return AnimationSurface::FSurface::InteriorCrossing(Triangles, Tolerance) > Limit;
	}
};
} // namespace
bool PreservesPair(TConstArrayView<FObservedPair> Base, const FObservedPair &Trial)
{
	const auto *Old = Base.FindByPredicate([&](const FObservedPair &Y) { return SamePair(Trial, Y); });
	if (!Trial.Sample.Complete && (!Old || Old->Sample.Complete))
		return false;
	if (Penetration(Trial.Sample) > (Old ? Penetration(Old->Sample) : 0.) + Trial.Sample.ErrorCm) return false;
	return true;
}
bool PreservesPairs(TConstArrayView<FObservedPair> Base, TConstArrayView<FObservedPair> Trial)
{
	return Preserved(Base, Trial);
}
TArray<TArray<int32>> MovingChains(const Hard::FPlan &Plan, TConstArrayView<FJointCoordinates> From,
                                  TConstArrayView<FJointCoordinates> To)
{
	TSet<int32> Moving;
	TArray<int32> Ordered;
	const auto &Bones = Plan.Program->Skeleton.Bones;
	for (const auto &Variable : Plan.Graph.Variables)
	{
		const int32 Bone = Variable.Field.Bone;
		if (!Moving.Contains(Bone) && FMath::Abs(Follow::Difference(Variable, To[Bone], From[Bone], 1.)) > 1.e-7)
		{
			Moving.Add(Bone);
			Ordered.Add(Bone);
		}
	}
	TMap<int32, int32> MovingChildren;
	for (int32 Bone : Ordered)
		++MovingChildren.FindOrAdd(Bones[Bone].Parent);
	TArray<TArray<int32>> Chains;
	TArray<int32> Roots;
	for (int32 Bone : Ordered)
	{
		int32 Root = Bone;
		int32 Parent = Bones[Root].Parent;
		while (Moving.Contains(Parent) && MovingChildren.FindRef(Parent) == 1)
		{
			Root = Parent;
			Parent = Bones[Root].Parent;
		}
		const int32 Index = Roots.AddUnique(Root);
		if (Index == Chains.Num())
			Chains.AddDefaulted();
		Chains[Index].Add(Bone);
	}
	return Chains;
}
TOptional<double> AffineResidualFloor(const FGapRow &Gap, TConstArrayView<Hard::FLinearRow> Bounds)
{
	double Upper = Gap.Gap;
	TMap<int, double> Combined;
	for (const auto &C : Gap.Gradient)
		Combined.FindOrAdd(C.Column) += C.Value;
	for (const auto &C : Combined)
	{
		if (C.Value == 0.)
			continue;
		TOptional<double> Limit;
		for (const auto &B : Bounds)
		{
			if (B.A.Num() != 1 || B.A[0].Column != C.Key || B.A[0].Value == 0.)
				continue;
			if (!B.Equality && (B.A[0].Value > 0.) == (C.Value > 0.))
				continue;
			const double Contribution = C.Value * (B.B / B.A[0].Value);
			if (!FMath::IsFinite(Contribution))
				return {};
			if (!Limit || Contribution < *Limit)
				Limit = Contribution;
		}
		if (!Limit)
			return {};
		Upper += *Limit;
	}
	return FMath::IsFinite(Upper) ? TOptional<double>(FMath::Max(0., -Upper)) : TOptional<double>();
}
void FRecoveryResult::ObserveFold(const FObservedPair& Pair)
{
	const auto& F=Pair.Sample.Folds;
	if (!F || (Folds && (F->AllowedCm<Folds->AllowedCm ||
	    (F->AllowedCm==Folds->AllowedCm && F->RawCm<=Folds->RawCm)))) return;
	Folds=F;
	FoldPair=Pair.ScenePair;
	FoldOrigin=Pair.Sample.Bounds[0].GetCenter();
	for (int Side=0; Side<2; ++Side) FoldSurface[Side]=Pair.Sample.Id[Side];
}
double Penetration(const FPairSample &Sample)
{
	double Severity = 0.;
	for (const auto &W : Sample.Witnesses)
		Severity = FMath::Max(Severity, Defect(W, Sample.ErrorCm));
	return Severity;
}
FString DescribeFoldLine(const AnimationSurface::FFoldEvidence& Line, const AnimationSurface::FReferenceFolds& Index,
                         const FVector& Origin)
{
	auto Row = MakeShared<FJsonObject>();
	Row->SetStringField(TEXT("physics_asset"), Index.PhysicsAsset());
	Line.WriteWitness(*Row, Index, Origin);
	FString Encoded;
	auto Writer = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Encoded);
	return FJsonSerializer::Serialize(Row, Writer) ? Encoded : TEXT("unavailable");
}
FString DescribeRecoveryWitness(TConstArrayView<FObservedPair> Pairs, bool IncludeFold)
{
	const FPairSample* Sample = nullptr;
	const FWitness* Witness = nullptr;
	double Worst = 0.;
	for (const auto& Pair : Pairs)
		for (const auto& W : Pair.Sample.Witnesses)
			if (const double Severity = Defect(W, Pair.Sample.ErrorCm); Severity > Worst)
			{
				Sample = &Pair.Sample;
				Witness = &W;
				Worst = Severity;
			}
	if (!Witness) return {};
	auto Side = [&](int Index) {
		const auto& Id = Sample->Id[Index];
		const auto& Point = Witness->Point[Index];
		const auto Face = Point.Triangle == INDEX_NONE ? FString(TEXT("unavailable")) : FString::FromInt(Point.Triangle);
		return FString::Printf(TEXT("%s %s shape=%s region=%s lod=%d face=%s world_cm=(%.7g,%.7g,%.7g)"),
		    *Id.Instance, *Id.Asset, *Id.Shape, *Id.Region.ToString(), Id.Lod, *Face, Point.World.X, Point.World.Y, Point.World.Z);
	};
	const FString Gap = Witness->SignedGap ? FString::Printf(TEXT("%.9g"), *Witness->SignedGap) : FString(TEXT("unavailable"));
	const FString Normal = Witness->SeparationNormal ? Witness->SeparationNormal->ToString() : FString(TEXT("unavailable"));
	FString Detail = FString::Printf(TEXT("Geometry trigger %s between [%s] and [%s], native_measure=%.9g%s, effective_defect_cm=%.9g, ")
	    TEXT("geometry_error_cm=%.9g, signed_gap_cm=%s, separation_normal=%s, coverage=%s."),
	    FeatureName(Witness->Kind), *Side(0), *Side(1), Witness->Measure,
	    Witness->Kind == EFeature::Coplanar ? TEXT(" cm^2") : (Witness->Kind == EFeature::Crossing ? TEXT(" cm") : TEXT("")),
	    Worst, Sample->ErrorCm, *Gap, *Normal, Sample->Complete ? TEXT("complete") : *Sample->Coverage);
	if (IncludeFold && Witness->Kind == EFeature::Crossing)
	{
		const auto& Folds = Sample->Folds;
		if (!Folds)
			return Detail + TEXT(" reference_fold=not_recorded");
		const int A = Witness->Point[0].Triangle, B = Witness->Point[1].Triangle;
		const auto& Line = Folds->LongestEffectiveLine;
		if (!Line || !Folds->Index || !((Line->Line.Face[0] == A && Line->Line.Face[1] == B) ||
		                                (Line->Line.Face[0] == B && Line->Line.Face[1] == A)))
			return Detail + TEXT(" reference_fold=matching_line_unavailable");
		Detail += TEXT(" reference_line=") + DescribeFoldLine(*Line, *Folds->Index, Sample->Bounds[0].GetCenter());
	}
	return Detail;
}
FString DescribeRecoveryHardFailure(const Hard::FPlan& Plan, const Hard::FEvaluation& Hard)
{
	FString Reason;
	for (const auto& Row : Hard.Rows)
	{
		if (Row.Violation() <= 1.) continue;
		// A constant scalar lock also has a compiled fixed-coordinate row with the same source and residual.
		if (Row.Side == TEXT("locked") && Hard.Rows.ContainsByPredicate([&](const auto& Other) {
			return Other.Side == TEXT("lock") && Other.Source() == Row.Source() && Other.Raw == Row.Raw &&
			       Other.Tolerance == Row.Tolerance && Other.Unit == Row.Unit && Other.StructurallyFixed == Row.StructurallyFixed;
		})) continue;
		Reason += FString::Printf(TEXT(" Row %s (%s), raw=%.9g %s, tolerance=%.9g %s%s."),
		    *FString::Join(Row.Source(), TEXT(".")), *FString(Row.Side), Row.Raw, *FString(Row.Unit), Row.Tolerance, *FString(Row.Unit),
		    Row.StructurallyFixed ? TEXT(", all influencing variables fixed") : TEXT(""));
	}
	for (const auto& Proof : Hard.Proofs)
		if (!Hard.Rows.ContainsByPredicate([&](const auto& Row) {
			return Row.StructurallyFixed && Row.Violation() > 1. && Row.Source() == Proof.Source &&
			       Proof.OtherSource.IsEmpty() && Proof.Detail == Row.FixedViolationDetail();
		}))
			Reason += FString::Printf(TEXT(" Conflict %s: %s"), *FString::Join(Proof.Source, TEXT(".")), *Proof.Detail);
	for (const auto& Missing : Hard.Uncovered)
		Reason += FString::Printf(TEXT(" Missing %s: %s"), *FString::Join(Missing.Source, TEXT(".")), *Missing.Detail);
	return Reason;
}
static bool RecoverFrom(const Hard::FPlan &P, FGoalPose &Q, const Tracking::FSettings &S,
                        TArray<Tracking::FGroupMetric> &Metrics, FObserve Observe, bool Locked, bool Alternatives,
                        FRecoveryResult &Out, AssetEdit::FIssue &Issue, const FObservePairs &Selected,
                        FContactFrame* Contacts)
{
	Out = {};Out.Calls=1;
	auto Read = [&](TArray<FObservedPair> &Pairs) {
		const double Start = FPlatformTime::Seconds();
		const bool Ok = Observe(Q, Pairs, Issue);
		Out.WitnessMs += (FPlatformTime::Seconds() - Start) * 1000.;
		for (const auto &Pair : Pairs)
			if (!Pair.Sample.Complete)
				Out.Coverage = Pair.Sample.Coverage;
		return Ok;
	};
	TArray<FObservedPair> Current;
	if (!Read(Current))
		return RecoveryFailure(Out, TEXT("Could not observe the starting recovery pose."));
	Out.Pairs = Current.Num();
	Out.Before = Out.After = Cost(Current);
	double WorstInitial = 0.;
	for (const auto &Pair : Current)
	{
		const double D = Penetration(Pair.Sample);
		if (D > WorstInitial)
		{
			WorstInitial = D;
			Out.Surface[0] = Pair.Sample.Id[0];
			Out.Surface[1] = Pair.Sample.Id[1];
		}
	}
	const double Start = FPlatformTime::Seconds(), InitialWitness = Out.WitnessMs;
	auto InspectAgainst = [&](const TArray<FObservedPair>& Base, FIntPoint& Blocker, TArray<FObservedPair>& Trial, bool& Safe) {
		Safe = false;
		if (Contacts && !Contacts->PreservesApproach(Q)) { Trial.Reset(); return true; }
		auto Worse = [&](const FObservedPair& X) { return !PreservesPair(Base, X); };
		if (Selected && Blocker.X != INDEX_NONE)
		{
			FRejectMeasured Reject{Worse, [](FIntPoint)->TOptional<double>{ return {}; }};
			if (!Selected(Q, MakeArrayView(&Blocker, 1), Trial, Issue, Reject)) return false;
			if (Trial.ContainsByPredicate(Worse)) return true;
		}
		if (!Read(Trial)) return false;
		if (const auto* Failed = Trial.FindByPredicate(Worse)) Blocker = Failed->ScenePair;
		else Safe = Preserved(Base, Trial);
		return true;
	};
	// Advance from the observed incoming pose to the coordinated soft-target proposal. Continuing
	// target tracking starts at the first measured contact instead of searching for a way out
	// after several fingers have already crossed. The incoming geometry is measured in this
	// frame as well, so pre-existing intersections remain visible in the reported residual.
	bool Advanced = false;
	if (Contacts && !Locked && Out.After == 0. && Contacts->HasPressure())
	{
		const bool PressureViolated = !Contacts->PreservesPressure(Q);
		TArray<FContactFrame::FConstraint> Rows;
		FGoalEvaluation Measured;
		TSet<int> Support;
		Contacts->Linearize(Q, Rows, true);
		if (!Contacts->Classify(Q, Rows, Measured, Contacts->SeatedDrivers, Support, Issue))
			return RecoveryFailure(Out, TEXT("Could not classify the loaded pressure rows."));
		for (const auto& R : Measured.Rows)
			if (Contacts->SeatedDrivers.Contains(R.Goal)) Out.SeatedError += R.Weight*R.Error.SizeSquared();
		if (PressureViolated || (!Contacts->TracksLoadedContact() && !Contacts->SeatedDrivers.IsEmpty()))
		{
			const auto Entry = Q.Rules.GetPose();
			TArray<FObservedPair> Best = Current;
			FIntPoint Blocker(INDEX_NONE, INDEX_NONE);
			auto Inspect = [&](TArray<FObservedPair>& Trial, bool& Safe) {
				return InspectAgainst(Current, Blocker, Trial, Safe);
			};
			const bool Reusable = !PressureViolated && P.ContactRows.IsEmpty() && P.Signals.IsEmpty() && !S.Responses;
			if (Reusable) Contacts->ReadSeatedState(Q, Contacts->Stall.Emplace());
			const bool Same = Reusable && Contacts->LastStall && *Contacts->LastStall == Contacts->Stall.GetValue();
			if (!Same && !TrackAtContact(P, Q, S, Metrics, *Contacts, Inspect, Best, Out, Issue)) return false;
			Out.SeatedStatus = Same ? 2 : 1;
			if (Out.AimAccepted)
			{
				Current = MoveTemp(Best);
				Contacts->Stall.Reset();
				++Out.Steps;
				for (const auto& V : P.Graph.Variables)
					if (FMath::Abs(Follow::Difference(V, Q.Rules.GetPose()[V.Field.Bone], Entry[V.Field.Bone], 1.)) > 1.e-10)
						Out.ChangedBones.AddUnique(V.Field.Bone);
			}
		}
	}
	if (Contacts && !Locked && Out.After > 0. && Contacts->IncomingPose().Num() == Q.Rules.GetPose().Num())
	{
		const TArray<FJointCoordinates> Desired = Q.Rules.GetPose();
		const auto Incoming = Contacts->IncomingPose();
		Contacts->Discover(Current, Q);
		auto Place = [&](double Alpha, const TArray<int>* Bones = nullptr) {
			for (const auto& Var : P.Graph.Variables)
			{
				const auto Field = Var.Field;
				if (Bones && !Bones->Contains(Field.Bone))
					continue;
				auto Value = Q.Rules.GetPose()[Field.Bone];
				const auto& A = Incoming[Field.Bone];
				const auto& B = Desired[Field.Bone];
				if (Field.Component == EJointComponent::Orientation)
					Value.Orientation = FQuat::Slerp(A.Orientation, B.Orientation, Alpha).GetNormalized();
				else
				{
					const double Lo = RuleCompiler::ReadScalar(A, Field.Component);
					const double Hi = RuleCompiler::ReadScalar(B, Field.Component);
					const double X = Field.Component >= EJointComponent::ScaleX
						? Lo * FMath::Pow(Hi / Lo, Alpha) : FMath::Lerp(Lo, Hi, Alpha);
					RuleCompiler::WriteScalar(Value, Field.Component, X);
				}
				Q.Rules.SetPose(Field.Bone, Value);
			}
		};
		auto Feasible = [&]() {
			Hard::FEvaluation H;
			AssetEdit::FIssue Why;
			return P.SetFixed(Q, Why) && P.Evaluate(Q, false, H, Why) && H.NumericFeasible() &&
				H.Proofs.IsEmpty() && H.Uncovered.IsEmpty();
		};
		Place(0.);
		TArray<FObservedPair> Entry;
		const bool EntryFeasible = Feasible();
		if (EntryFeasible && !Read(Entry))
			return RecoveryFailure(Out, TEXT("Could not observe the incoming feasible pose."));
		if (EntryFeasible && !Entry.ContainsByPredicate([](const auto& X){return !X.Sample.Complete && X.Shapes[0];}))
		{
			const bool Intrudes = !Preserved(Entry, Current);
			if (Intrudes)
			{
				double Lo = 0., Hi = 1.;
				TArray<FObservedPair> Best = Entry;
				TArray<FObservedPair> FirstCrossing;
				FIntPoint Blocker(INDEX_NONE, INDEX_NONE);
				auto Inspect = [&](TArray<FObservedPair>& Trial, bool& Safe) {
					return InspectAgainst(Entry, Blocker, Trial, Safe);
				};
				for (int J = 0; J < 7; ++J)
				{
					const double Mid = .5 * (Lo + Hi);
					Place(Mid);
					TArray<FObservedPair> Trial;
					++Out.Trials;
					bool Safe = false;
					if (Feasible() && !Inspect(Trial, Safe))
						return RecoveryFailure(Out, TEXT("Could not observe the contact approach trial."));
					if (Safe)
					{
						Lo = Mid;
						Best = MoveTemp(Trial);
					}
					else
					{
						if (Input::FNativePhase::Cancelled()) return false;
						Hi = Mid;
						FirstCrossing = MoveTemp(Trial);
					}
				}
				if (!FirstCrossing.IsEmpty())
				{
					Place(Hi);
					if (Feasible()) Contacts->Discover(FirstCrossing, Q);
				}
				Place(Lo);
			if (!Contacts->Goals.IsEmpty() || Contacts->HasDrive())
				{
					TArray<FContactFrame::FConstraint> Rows;
					TSet<int> Closing, Support;
					FGoalEvaluation Measured;
					Contacts->Linearize(Q, Rows, true);
					if (!Contacts->Classify(Q, Rows, Measured, Closing, Support, Issue))
						return RecoveryFailure(Out, TEXT("Could not classify the first crossing contact rows."));
				}
				const auto Chains = MovingChains(P, Incoming, Desired);
				// A contact on one kinematic branch need not arrest other branches. Advance each
				// remaining path from the jointly accepted point and measure the combined pose.
				if (Chains.Num() > 1)
					for (const auto& Chain : Chains)
					{
						double Safe = Lo, Blocked = 1.;
						TArray<FObservedPair> Barrier;
						for (int J = 0; J < 5; ++J)
						{
							const double Alpha = J ? .5 * (Safe + Blocked) : 1.;
							Place(Alpha, &Chain);
							TArray<FObservedPair> Trial;
							++Out.Trials;
							bool Clear = false;
							if (Feasible() && Contacts->PreservesPressure(Q) && !Inspect(Trial, Clear))
								return RecoveryFailure(Out, TEXT("Could not observe the chain contact approach trial."));
							if (Clear)
							{
								Safe = Alpha;
								Best = MoveTemp(Trial);
								if (Alpha == 1.) break;
							}
							else
							{
								Blocked = Alpha;
								Barrier = MoveTemp(Trial);
							}
						}
						if (!Barrier.IsEmpty())
						{
							Place(Blocked, &Chain);
							if (Feasible()) Contacts->Discover(Barrier, Q);
						}
						Place(Safe, &Chain);
					}
				if (Feasible())
				{
					if (!TrackAtContact(P, Q, S, Metrics, *Contacts, Inspect, Best, Out, Issue)) return false;
					Out.After = Cost(Best);
					Current = MoveTemp(Best);
					++Out.Steps;
					++Out.ContactSteps;
					for (const auto& Var : P.Graph.Variables)
						if (FMath::Abs(Follow::Difference(Var, Q.Rules.GetPose()[Var.Field.Bone], Desired[Var.Field.Bone], 1.)) > 1.e-10)
							Out.ChangedBones.AddUnique(Var.Field.Bone);
					Advanced = true;
				}
			}
			else if (!Contacts->HasContacts() && Cost(Entry) > 0. && Out.After <= Cost(Entry))
			{
				// A moving target may already be improving a pre-existing overlap. Preserve its actual
				// progress and the reported residual when no traversed separating face calls for a correction.
				Advanced = true;
				Place(1.);
			}
		}
		if (!Advanced)
		{
			for (const auto& Var : P.Graph.Variables)
				Q.Rules.SetPose(Var.Field.Bone, Desired[Var.Field.Bone]);
		}
	}
	for (int Iter = 0; !Advanced && Out.After > 0. && Iter < S.HardBudget.Iterations; ++Iter)
	{
		if (Input::FNativePhase::Cancelled()) return false;
		if (Locked)
		{
			Out.Status = EClearance::FixedConflict;
			Out.Source = TEXT("Confirmed window endpoint locks both surface poses.");
			break;
		}
		struct FFeature
		{
			const FWitness *W = nullptr;
			TArray<FColumn> Columns;
			TOptional<FVector> Velocity;
			double Error = 0.;
		};
		TArray<FFeature> Features;
		TArray<FCrossingProbe> CrossingProbes;
		TSet<int> Groups;
		TArray<FContactFrame::FConstraint> Incoming;
		if (Contacts)
		{
			Contacts->Discover(Current, Q);
			Contacts->Linearize(Q, Incoming);
			Out.ContactRows += Incoming.Num();
			for (const auto& Row : Incoming)
				for (const auto& C : Row.Columns)
					Groups.Add(P.Graph.VariableGroup[C.Variable]);
		}
		for (const auto &Pair : Current)
		{
			const FWitness *Best = nullptr;
			double Worst = 0.;
			for (const auto &W : Pair.Sample.Witnesses)
			{
				const double D = Defect(W, Pair.Sample.ErrorCm);
				if (D > Worst || (D > 0. && W.SignedGap && W.SeparationNormal && Best && !Best->SeparationNormal &&
				                  D + Pair.Sample.ErrorCm >= Worst))
				{
					Worst = D;
					Best = &W;
				}
				else if (!Best && !W.Allowed && W.SignedGap && W.SeparationNormal &&
				         *W.SignedGap <= Pair.Sample.ErrorCm)
					Best = &W;
			}
			if (!Best)
				continue;
			auto &F = Features.AddDefaulted_GetRef();
			F.W = Best;
			F.Error = Pair.Sample.ErrorCm;
			if (Alternatives && Pair.RelativeVelocity && Best->SeparationNormal)
				F.Velocity = Pair.RelativeVelocity(*Best);
			if (!RelativeColumns(P, Q, Pair, *Best, F.Columns, Issue))
			{
				Out.Source = FString::Printf(TEXT("Could not form the material derivative for %s/%s, faces %d/%d."),
				    *Pair.Sample.Id[0].Region.ToString(), *Pair.Sample.Id[1].Region.ToString(),
				    Best->Point[0].Triangle, Best->Point[1].Triangle);
				return false;
			}
			if (Alternatives && !F.Columns.IsEmpty() && !Best->SeparationNormal)
			{
				FCrossingProbe Probe;
				if (Probe.Prepare(Pair, *Best))
					CrossingProbes.Add(Probe);
			}
			for (const auto &C : F.Columns)
				Groups.Add(P.Graph.VariableGroup[C.Variable]);
		}
		if (Groups.IsEmpty())
		{
			bool AllFixed = true;
			for (const auto &Pair : Current)
				if (Penetration(Pair.Sample) > 0.)
					for (int Side = 0; Side < 2; ++Side)
						if (Pair.Candidate[Side])
						{
							if (!Pair.Shapes[Side] || Pair.Shapes[Side]->VerticesByBone.IsEmpty())
							{
								AllFixed = false;
								continue;
							}
							for (const auto &A : Pair.Shapes[Side]->VerticesByBone)
							{
								const int *Id = P.Program->Skeleton.IndexByName.Find(A.Key);
								if (!Id)
								{
									AllFixed = false;
									continue;
								}
								for (int B = *Id; B != INDEX_NONE; B = P.Program->Skeleton.Bones[B].Parent)
									for (int J = 0; J < int(EJointComponent::Count); ++J)
									{
										const auto C = EJointComponent(J);
										if (P.Program->Skeleton.Bones[B].Frame.IsOpen(C) &&
										    !P.Fixed.ContainsByPredicate(
										        [&](const auto &F) { return F.Field == FRuleScalar{B, C}; }))
											AllFixed = false;
									}
							}
						}
			Out.Status = AllFixed ? EClearance::FixedConflict : EClearance::SearchBudget;
			Out.Source = AllFixed ? TEXT("Every independent coordinate carrying the observed features is fixed in the "
			                             "original hard frame.")
			                      : TEXT("No relative first-order motion on the observed material columns.");
			break;
		}
		FLocalStep Local;
		if (!BuildLocal(P, Q, S, Metrics, Groups, Local, Issue, Out.Source))
			return false;
		const int N = Local.Global.Num();
		TArray<int> Bones;
		for (int V : Local.Global)
			Bones.AddUnique(P.Graph.Variables[V].Field.Bone);
		const auto Previous = Q.Rules.GetPose(); // native candidate state, never re-seek the scene for a trial
		const double Score = Out.After;
		TArray<FIntPoint> DefectPairs;
		int Defects = 0;
		for (const auto &Pair : Current)
			if (Penetration(Pair.Sample) > 0.)
			{
				++Defects;
				if (Pair.ScenePair.X != INDEX_NONE)
					DefectPairs.Add(Pair.ScenePair);
			}
		// Compare complete skin supports. A point Jacobian alone cannot prove that a triangle pair is unchanged.
		TMap<int,FTransform> BaseTransforms;
		TMap<FIntPoint,TArray<int>> Supports;
		if(Selected)for(const auto& Pair:Current)
		{
			if(!Pair.Sample.Complete || Pair.ScenePair.X==INDEX_NONE || Penetration(Pair.Sample)<=0.)continue;
			TArray<int> BonesOfPair;bool Known=true;
			for(int Side=0;Side<2 && Known;++Side)if(Pair.Candidate[Side])
			{
				const auto& Shape=Pair.Shapes[Side];
				if(!Shape || Shape->Kind!=ESurface::Skin || Shape->VerticesByBone.IsEmpty()){Known=false;break;}
				auto Add=[&](FName Name)
				{
					const int* Bone=P.Program->Skeleton.IndexByName.Find(Name);
					if(!Bone){Known=false;return;}
					BonesOfPair.AddUnique(*Bone);
					if(!BaseTransforms.Contains(*Bone))
					{
						FTransform T;AssetEdit::FIssue Why;
						if(Q.Rules.ReadComponentTransform(*Bone,T,Why))BaseTransforms.Add(*Bone,T);else Known=false;
					}
				};
				for(const auto& W:Shape->VerticesByBone)Add(W.Key);
				Add(Shape->Id.Region);
			}
			if(Known && !BonesOfPair.IsEmpty())Supports.Add(Pair.ScenePair,MoveTemp(BonesOfPair));
		}
		FIntPoint LastWorse(INDEX_NONE,INDEX_NONE);
		struct FBaseline { double Defect; bool Complete; };
		TMap<FIntPoint, FBaseline> PreviousDefects;
		for (const auto& Pair : Current)
			if (Pair.ScenePair.X != INDEX_NONE)
				PreviousDefects.Add(Pair.ScenePair, FBaseline{Penetration(Pair.Sample), Pair.Sample.Complete});
		auto Place = [&](TConstArrayView<double> D, double Alpha) {
			Set(Previous, Bones, Q);
			for (int J = 0; J < N; ++J)
			{
				if (FMath::Abs(D[J] * Alpha) < 1.e-13)
					continue;
				auto &V = P.Graph.Variables[Local.Global[J]];
				auto Pose = Q.Rules.GetPose()[V.Field.Bone];
				if (!Increment(V, D[J] * Alpha, P.Graph.Groups[P.Graph.VariableGroup[Local.Global[J]]].LengthCm, Pose))
					return false;
				Q.Rules.SetPose(V.Field.Bone, Pose);
			}
			return true;
		};
		auto Trial = [&](TConstArrayView<double> D, double Alpha, bool Route = false) -> bool {
			if (!D.ContainsByPredicate([&](double X) { return FMath::Abs(X * Alpha) >= 1.e-13; }))
			{++Out.ZeroSteps;return false;}
			if (Input::FNativePhase::Cancelled()) return false;
			++Out.Trials;
			if (!Place(D, Alpha))
				return false;
			Hard::FEvaluation H;
			AssetEdit::FIssue Temp;
			if (!P.Evaluate(Q, false, H, Temp))
				return false;
			if (!H.NumericFeasible())
			{
				// A nonlinear retraction must not move coordinates outside the observed group.
				if (Local.Groups.Num() != 1)
					return false;
				auto Budget = S.HardBudget;
				Budget.Iterations = 3;
				Budget.OnlyGroup = Local.Groups[0];
				Budget.MaxProbeDirections = 0;
				if (Hard::Recover(P, Q, Budget, Temp).Status != Hard::EStatus::Feasible)
				{++Out.HardRejected;return false;}
			}
			else if (!H.Proofs.IsEmpty() || !H.Uncovered.IsEmpty())
				return false;
			TArray<FObservedPair> Next;
			if (Selected && !DefectPairs.IsEmpty())
			{
				auto Worse=[&](const FObservedPair& TrialPair)
				{
					const auto* Old=PreviousDefects.Find(TrialPair.ScenePair);
					if(!TrialPair.Sample.Complete || !Old || Penetration(TrialPair.Sample)<=Old->Defect+TrialPair.Sample.ErrorCm)return false;
					LastWorse=TrialPair.ScenePair;
					return true;
				};
				TMap<int,bool> Changed;
				TArray<FIntPoint> ToMeasure;
				int StaticCount=0;
				for(auto Key:DefectPairs)
				{
					bool Same=false;
					if(const auto* Support=Supports.Find(Key))
					{
						Same=true;
						for(int B:*Support)
						{
							auto* Value=Changed.Find(B);
							if(!Value)
							{
								FTransform T;AssetEdit::FIssue Why;
								const bool Resolved=Q.Rules.ReadComponentTransform(B,T,Why);
								Value=&Changed.Add(B,!Resolved || !T.Equals(BaseTransforms.FindChecked(B),0.));
							}
							if(*Value){Same=false;break;}
						}
					}
					if(Same)++StaticCount;else ToMeasure.Add(Key);
				}
				Out.UnchangedPairs+=StaticCount;
				const double StartRead = FPlatformTime::Seconds();
				const int32 First=ToMeasure.IndexOfByKey(LastWorse);
				if(First>0)ToMeasure.Swap(0,First);
				auto Limit=[&](FIntPoint Key)->TOptional<double>
				{
					const auto* Old=PreviousDefects.Find(Key);
					if(Old && Old->Complete)return Old->Defect;
					return {};
				};
				FRejectMeasured Reject{Worse,Limit};
				const bool Measured = Selected(Q, ToMeasure, Next, Temp, Reject);
				Out.WitnessMs += (FPlatformTime::Seconds() - StartRead) * 1000.;
				Out.AuditFull+=Reject.Checked; Out.AuditAgrees+=Reject.Agrees;
				Out.AuditFullSeconds+=Reject.FullSeconds; Out.AuditSubsetSeconds+=Reject.CheckedSeconds;
				Out.SubsetChecks += Reject.Checks;
				Out.SameSix += Reject.SameSix;
				Out.SubsetSeconds += Reject.Seconds;
				if (Reject.Proven.X != INDEX_NONE)
				{
					LastWorse = Reject.Proven;
					++Out.SubsetHits;
					++Out.FocusedWorse;
					return false;
				}
				bool AllUnimproved = true;
				int Known = StaticCount;
				if (Measured)
					for (const auto &X : Next)
					{
						const auto *Old = Current.FindByPredicate([&](const auto &Y) { return SamePair(X, Y); });
						if (!Old || !X.Sample.Complete || X.ScenePair.X == INDEX_NONE)
							continue;
						const double Before = Penetration(Old->Sample), After = Penetration(X.Sample);
						if (After > Before + X.Sample.ErrorCm)
						{ ++Out.FocusedWorse; return false; }
						if (Before > 0.)
						{
							++Known;
							AllUnimproved &= After >= Before;
						}
					}
				// Additional pairs only add nonnegative cost. A transverse seed may hold its cost for a step.
				if (!Route && Known == Defects && AllUnimproved)
				{++Out.FocusedFlat;if(StaticCount==Defects)++Out.UnchangedTrials;return false;}
			}
			if (!Read(Next))
				return false;
			double NextScore = Cost(Next);
			if (!(NextScore + 1.e-10 < Score) && Route && Preserved(Current, Next))
			{
				// A transverse seed can open a different escape direction before it reduces the measured overlap.
				FRecoveryResult Alternate;
				if (!RecoverFrom(P, Q, S, Metrics, Observe, false, false, Alternate, Temp, Selected, nullptr))
					return false;
				Out.Trials += Alternate.Trials;
				Out.Factors += Alternate.Factors;
				Out.Calls+=Alternate.Calls;Out.UnchangedPairs+=Alternate.UnchangedPairs;Out.UnchangedTrials+=Alternate.UnchangedTrials;
				Out.ZeroSteps+=Alternate.ZeroSteps;Out.HardRejected+=Alternate.HardRejected;
				Out.NullColumns+=Alternate.NullColumns;Out.FocusedFlat+=Alternate.FocusedFlat;Out.FocusedWorse+=Alternate.FocusedWorse;
				Out.RankedDeferred += Alternate.RankedDeferred;
				Out.RankedRetried += Alternate.RankedRetried;
				Out.AuditFull+=Alternate.AuditFull; Out.AuditAgrees+=Alternate.AuditAgrees;
				Out.AuditFullSeconds+=Alternate.AuditFullSeconds; Out.AuditSubsetSeconds+=Alternate.AuditSubsetSeconds;
				Out.SubsetChecks+=Alternate.SubsetChecks; Out.SubsetHits+=Alternate.SubsetHits;
				Out.SameSix+=Alternate.SameSix; Out.SubsetSeconds+=Alternate.SubsetSeconds;
				Out.WitnessMs += Alternate.WitnessMs;
				if (!Read(Next))
					return false;
				NextScore = Cost(Next);
			}
			if (!(NextScore + 1.e-10 < Score) || !Preserved(Current, Next) ||
				(Contacts && !Contacts->PreservesApproach(Q)))
				return false;
			for (int J = 0; J < N; ++J)
			{
				const auto &Variable = P.Graph.Variables[Local.Global[J]];
				const int B = Variable.Field.Bone;
				if (FMath::Abs(Follow::Difference(Variable, Q.Rules.GetPose()[B], Previous[B],
				                                  P.Graph.Groups[P.Graph.VariableGroup[Local.Global[J]]].LengthCm)) >
				    1.e-12)
					Out.ChangedBones.AddUnique(B);
			}
			Out.After = NextScore;
			Current = MoveTemp(Next);
			return true;
		};
		TArray<FGapRow> Rows;
		for (const auto& IncomingRow : Incoming)
		{
			FGapRow Row;
			Row.Gap = IncomingRow.Gap / Local.L;
			Row.Protect = Row.Gap >= 0.;
			for (const auto& C : IncomingRow.Columns)
			{
				const double K = IncomingRow.Normal.Dot(C.Relative) / Local.L;
				if (FMath::Abs(K) > 1.e-12)
					Row.Gradient.Add({Local.Local[C.Variable], K});
			}
			if (!Row.Gradient.IsEmpty())
				Rows.Add(MoveTemp(Row));
		}
		for (const auto &F : Features)
		{
			if (!F.W->SignedGap || !F.W->SeparationNormal)
				continue;
			auto &R = Rows.AddDefaulted_GetRef();
			R.Gap = *F.W->SignedGap / Local.L;
			R.Protect = R.Gap >= 0.;
			for (auto &C : F.Columns)
			{
				const double K = F.W->SeparationNormal->Dot(C.Relative) / Local.L;
				if (FMath::Abs(K) > 1e-12)
					R.Gradient.Add({Local.Local[C.Variable], K});
			}
		}
		bool Accepted = false;
		FStepSolution Step;
		if (!Rows.IsEmpty() && RecoveryStep(Local.Metric, N, Local.H0, Rows, S.HardBudget.Trust, 1.e-8, Step))
		{
			Out.Factors += Step.Factors;
			for (int J = 0; !Accepted && J <= S.HardBudget.Halvings; ++J)
				Accepted = Trial(Step.Delta, FMath::Pow(.5, J));
			if (Accepted && !Incoming.IsEmpty())
				++Out.ContactSteps;
		}
		if (!Accepted && Alternatives)
		{
			// An unsigned intersection supplies support points, never an invented signed gap.
			TArray<Hard::FLinearRow> EQ;
			for (auto &R : Local.H0)
				if (R.Equality)
					EQ.Add(R);
			auto Space = Hard::Reveal(N, EQ);
			TBitArray<> ProbedColumns(false, N);
			auto FeasibleDirection = [&](TConstArrayView<double> D, double Multiple) {
				for (const auto &R : Local.H0)
				{
					double V = 0.;
					for (const auto &C : R.A)
						V += (D[C.Column] * Multiple) * C.Value;
					if (!R.Equality && V < R.B - 1.e-9)
						return false;
				}
				return true;
			};
			for (const auto &F : Features)
			{
				if (Accepted)
					break;
				if (F.W->SeparationNormal)
				{
					const FVector Normal = *F.W->SeparationNormal;
					const auto Axis =
					    Normal.GetAbs().GetMin() == FMath::Abs(Normal.X)
					        ? FVector::ForwardVector
					        : (FMath::Abs(Normal.Y) <= FMath::Abs(Normal.Z) ? FVector::RightVector : FVector::UpVector);
					const auto Tangent =
					    F.Velocity ? (*F.Velocity - Normal * Normal.Dot(*F.Velocity)) : FVector::ZeroVector;
					const auto Lateral = Normal.Cross(Tangent.IsNearlyZero() ? Axis : Tangent).GetSafeNormal();
					for (double Amplitude : {.02, -.02, .05, -.05})
					{
						TArray<FGapRow> LateralRows;
						for (int K = 0; K < 3; ++K)
							for (double Sign : {-1., 1.})
							{
								auto &R = LateralRows.AddDefaulted_GetRef();
								R.Gap = -Sign * Amplitude * Lateral[K];
								for (const auto &C : F.Columns)
									R.Gradient.Add({Local.Local[C.Variable], Sign * C.Relative[K] / Local.L});
							}
						if (RecoveryStep(Local.Metric, N, Local.H0, LateralRows, S.HardBudget.Trust, 1.e-5, Step))
						{
							++Out.Probes;
							Out.Factors += Step.Factors;
							if (Trial(Step.Delta, 1., true))
							{
								Accepted = true;
								break;
							}
						}
					}
				}
				else
				{
					struct FDeferred { int Column; double Multiple; };
					TArray<FDeferred> Deferred;
					auto Direction = [&](int Column) {
						TArray<double> Tangent;
						Tangent.Init(0., N);
						Tangent[Column] = .025;
						Space.ProjectNull(Tangent);
						return Tangent;
					};
					for (const auto &C : F.Columns)
					{
						// All unsigned witnesses share this hard tangent space and the same full-pose oracle.
						const int Column = Local.Local[C.Variable];
						if (ProbedColumns[Column])
							continue;
						ProbedColumns[Column] = true;
						const TArray<double> Tangent = Direction(Column);
						if (!Tangent.ContainsByPredicate([](double X) { return FMath::Abs(2. * X) >= 1.e-13; }))
						{
							++Out.NullColumns;
							continue;
						}
						for (double Multiple : {1., -1., 2., -2.})
						{
							if (!FeasibleDirection(Tangent, Multiple))
								continue;
							if (Input::FNativePhase::Cancelled())
								return false;
							if (!CrossingProbes.IsEmpty() && Place(Tangent, Multiple) &&
							    CrossingProbes.ContainsByPredicate([&](const auto& Probe) { return Probe.Worsens(P, Q); }))
							{
								Deferred.Add({Column, Multiple});
								++Out.RankedDeferred;
								continue;
							}
							++Out.Probes;
							if (Trial(Tangent, Multiple))
							{
								Accepted = true;
								break;
							}
						}
						if (Accepted)
							break;
					}
					// Stable partition: same candidates and tie order. Deferred directions still get
					// the original full trial when no preferred direction is accepted.
					for (const auto& Candidate : Deferred)
					{
						if (Accepted)
							break;
						++Out.Probes;
						++Out.RankedRetried;
						Accepted = Trial(Direction(Candidate.Column), Candidate.Multiple);
					}
				}
			}
		}
		if (!Accepted)
		{
			Set(Previous, Bones, Q);
			Out.Status = EClearance::SearchBudget;
			Out.Source = TEXT("No measured improvement on both surfaces within the trust and directional trials.");
			break;
		}
		++Out.Steps;
	}
    Out.After = Cost(Current);
	for (const auto& Pair : Current) Out.ObserveFold(Pair);
	if (Out.After > 0. && Out.Status == EClearance::ClearSamples)
		Out.Status = EClearance::Residual;
	if (!Out.Coverage.IsEmpty() && Out.Status == EClearance::ClearSamples)
		Out.Status = EClearance::MissingCoverage;
	Out.SolveMs = (FPlatformTime::Seconds() - Start) * 1000. - (Out.WitnessMs - InitialWitness);
	return true;
}
bool Recover(const Hard::FPlan &P, FGoalPose &Q, const Tracking::FSettings &S, TArray<Tracking::FGroupMetric> &Metrics,
             FObserve Observe, bool Locked, FRecoveryResult &Out, AssetEdit::FIssue &Issue, FObservePairs Selected,
             FContactFrame* Contacts)
{
	return RecoverFrom(P, Q, S, Metrics, Observe, Locked, true, Out, Issue, Selected, Contacts);
}
} // namespace UE::UAI::BoneAuthoring::Collision
