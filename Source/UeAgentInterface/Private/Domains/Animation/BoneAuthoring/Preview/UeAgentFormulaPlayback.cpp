#include "Domains/Animation/BoneAuthoring/Preview/UeAgentFormulaPlayback.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentJointProjection.h"
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentMotionMath.h"

namespace UE::UAI::BoneAuthoring::Preview
{
using namespace Solve;
namespace
{
// All ordinary curves share the same local prediction, including frames
// where an unrelated branch is being positioned by IK.
bool FormulaCurves(const Hard::FPlan& Plan, const Hard::FFrame& Frame, TConstArrayView<FGoalSample> Samples, FGoalPose& Pose,
	const Solve::Follow::FHistory& History, const Solve::Follow::FParameters& Params,
	const Tracking::FSettings& Settings, Hard::FEvaluation& Checked, bool& Direct, FNativeClip& Clip,
	Follow::FAccepted& Prediction, const Tracking::FCurveGuide& Guide)
{
	const int Locks = Plan.Samples.Num();
	if (!Params.ModelPrediction.IsEmpty() ||
	    !Params.DriveTargets.IsEmpty() || Params.DefaultGravityScale != 0. || !Params.GravityScale.IsEmpty() ||
	    !Plan.Missing.IsEmpty() || Locks + Samples.Num() != Plan.Graph.Goals.Num()) return false;
	// Simple holonomic contacts are hard rows in the same curve solve.
	// Keep measured surfaces, impulses and velocity terms on their own path.
	if (Locks)
	{
		if (Samples.IsEmpty() || Plan.HasMaterialBlend || !Plan.Footprints.IsEmpty() ||
		    Plan.ContactRows.ContainsByPredicate([](const auto& Row) {
			    return Row.Soft || Row.Impact || Row.Support != INDEX_NONE || Row.PointTerms != 1;
		    })) return false;
		Direct = false;
	}
	if (Settings.Responses)
		for (const auto& Pair : *Settings.Responses)
			if (Pair.Value.Rates.Status != Solve::Follow::EResponseStatus::Calibrated &&
			    Pair.Value.Rates.Status != Solve::Follow::EResponseStatus::Inactive) return false;
	const auto& Tree = Pose.Program.Skeleton;
	auto X = Pose.Rules.GetPose();
	TArray<uint8> Active;
	Active.Init(0, X.Num());
	// A local aim on the same chain as a rigid control is a soft observation.
	// Restarting it at the absolute FK request each tick undoes the correction
	// just made by IK, magnifying a small angular residual at a distant marker.
	// Transport the previous solved offset as a seed only. Uncoupled FK and
	// new actions still start from their own samples.
	constexpr uint8 Coupled = 4;
	if (History.Previous)
		for (int J : Guide.FramePositions)
			for (int K : Plan.Graph.Layout[Locks + J].Possible)
				Active[Plan.Graph.Variables[K].Field.Bone] |= Coupled;
	FString Why;
	for (int J = 0; J < Samples.Num(); ++J)
	{
		const auto& Goal = Plan.Graph.Goals[Locks + J];
		const auto& Sample = Samples[J];
		const int B = Goal.Bone;
		const auto& Joint = Tree.Bones[B];
		const bool Position = Goal.Channel == EGoalChannel::Position;
		const uint8 Channel = Position ? 1 : 2;
		if (!Goal.IsFormulaCurve()) return false;
		if (Goal.IsDirection() || Goal.IsProjection())
		{
			// These constrain only a subspace. Never assign the samples to local translation.
			Direct = false;
			continue;
		}
		FTransform Local;
		if (!BuildLocalPose(Joint.Frame, X[B], Local, Why)) return false;
		if ((Active[B] & Channel) || (Position && Joint.Frame.SlideAxes != 7) ||
		    !Tracking::SetParentChannel(Goal, Joint.Parent, Sample.Expected.Value, Sample.FrozenReferenceWorld,
		                                Plan.ComponentWorld, Pose, Local))
		{
			Direct = false;
			continue;
		}
		if (!Position && Joint.Parent != INDEX_NONE && (Active[B] & Coupled) && Sample.PreviousRotationError)
		{
			Local.SetRotation((FQuat::MakeFromRotationVector(*Sample.PreviousRotationError) *
			                   Local.GetRotation()).GetNormalized());
			Direct = false;
		}
		FJointCoordinates New;
		FPoseResidual Residual;
		if (!ReadLocalPose(Joint.Frame, Local, New, Residual, Why, &X[B])) return false;
		Active[B] |= Channel;
		X[B] = New;
	}
	// A free child follows its parent through FK. At release the incoming
	// local velocity is retained and the offset from rest decays smoothly.
	// Evolve each released coordinate in its local chart, including SO(3).
	// The response is a per-field choice, never a switch for unrelated branches.
	if (History.Previous)
	{
		const auto& Previous = History.Previous.GetValue();
		const auto& Last = History.Before ? History.Before.GetValue() : Previous;
		const double Dt = Settings.Seconds;
		const double PreviousDt = History.Before ? Previous.Time.AsDouble() - Last.Time.AsDouble() : Dt;
		if (Dt <= 0. || PreviousDt <= 0.) return false;
		for (const auto& Var : Plan.Graph.Variables)
		{
			const auto Field = Var.Field;
			const int B = Field.Bone;
			const auto C = Field.Component;
			if ((C == EJointComponent::Orientation && Var.Axis != 0) || (C <= EJointComponent::Orientation && (Active[B] & 2)) ||
			    (C >= EJointComponent::SlideX && C < EJointComponent::ScaleX && (Active[B] & 1))) continue;
			const auto& Q = Previous.Local[B];
			const auto& Old = Last.Local[B];
			const auto* Override = Settings.Stiffness.Find(Field);
			const double Stiffness = Override ? *Override : Settings.DefaultStiffness;
			const auto* Response = Settings.Responses ? Settings.Responses->Find(Field) : nullptr;
			const double Omega = Response ? .5 * Response->Rates.LinearD : Settings.Omega * FMath::Sqrt(Stiffness);
			const double Decay = FMath::Exp(-Omega * Dt);
			// Exact exp(A dt) for x'' + 2 omega x' + K x = 0. Use the
			// calibrated continuous poles, not backward-Euler coefficients.
			const auto Advance = [&](const auto& X0, const auto& V0, auto& X1, auto& V1) {
				if (Response && Stiffness > 0. && Response->Key.Spec.PeakRatio > 0.)
				{
					const double W = 2. * UE_DOUBLE_PI * (Stiffness / Response->Key.Spec.Seconds);
					const double C0 = FMath::Cos(W * Dt), S0 = FMath::Sin(W * Dt) / W;
					X1 = (X0 * C0 + (V0 + X0 * Omega) * S0) * Decay;
					V1 = (V0 * C0 - (V0 * Omega + X0 * Response->Rates.LinearK) * S0) * Decay;
				}
				else
				{
					const auto Slope = V0 + X0 * Omega;
					X1 = (X0 + Slope * Dt) * Decay;
					V1 = (V0 - Slope * (Omega * Dt)) * Decay;
				}
			};
			const FJointCoordinates Rest = Params.Rest.FindRef(Field);
			const FVector* Carried = Previous.Rates.Find(Field);
			if (C == EJointComponent::Orientation)
			{
				const FQuat Base = Rest.Orientation;
				auto Log = [](FQuat R) {
					R.EnforceShortestArcWith(FQuat::Identity);
					return R.ToRotationVector();
				};
				const FVector Angular = Carried ? *Carried : Log(Q.Orientation * Old.Orientation.Inverse()) / PreviousDt;
				if (Omega == 0.)
				{
					X[B].Orientation = (FQuat::MakeFromRotationVector(Angular * Dt) * Q.Orientation).GetNormalized();
					Prediction.Rates.Add(Field, Angular);
					continue;
				}
				const FVector Delta = Log(Q.Orientation * Base.Inverse());
				const FVector Rate = Motion::Math::RotationDerivative(Delta, Angular, true);
				FVector Next, OutRate;
				Advance(Delta, Rate, Next, OutRate);
				X[B].Orientation = (FQuat::MakeFromRotationVector(Next) * Base).GetNormalized();
				Prediction.Rates.Add(Field, Motion::Math::RotationDerivative(Next, OutRate, false));
			}
			else
			{
				const bool Scale = C >= EJointComponent::ScaleX;
				const auto Scalar = [C, Scale](const FJointCoordinates& V) {
					const double Value = RuleCompiler::ReadScalar(V, C);
					return Scale ? FMath::Loge(Value) : Value;
				};
				const double Base = Scalar(Rest);
				const double Units = C < EJointComponent::SlideX ? UE_DOUBLE_PI / 180. : 1.;
				const double Delta = Scalar(Q) - Base;
				const double Rate = Carried ? (*Carried)[Var.Axis] / Units : (Scalar(Q) - Scalar(Old)) / PreviousDt;
				double Offset, Velocity;
				Advance(Delta, Rate, Offset, Velocity);
				const double Next = Base + Offset;
				RuleCompiler::WriteScalar(X[B], C, Scale ? FMath::Exp(Next) : Next);
				FVector OutRate = FVector::ZeroVector;
				OutRate[Var.Axis] = Velocity * Units;
				Prediction.Rates.Add(Field, OutRate);
			}
		}
	}
	if (!Prediction.Rates.IsEmpty()) Prediction.Local = X;
	AssetEdit::FIssue Trial;
	double MaxError;
	if (!RuleCompiler::ProjectJointLimits(Pose.Program, Pose.Rules, X, MaxError, Trial)) return false;
	Tracking::FCurveGuide Aligned;
	if (Locks)
	{
		// The graph prefixes contact rows to the authored channels. Keep the
		// temporal guide indexed by the original channel on both passes.
		Aligned = Guide;
		if (!Aligned.Errors.IsEmpty()) Aligned.Errors.InsertDefaulted(0, Locks);
		for (int32& J : Aligned.AutoFrameTurns) J += Locks;
		// A direct local pose may be far outside the locked manifold.
		// First fit the active chain and its markers together using the
		// same calibrated joints. No candidate from this predictor can be
		// published without the original contact plan below.
		TArray<FGoal> FitGoals(Plan.Graph.Goals.GetData(), Plan.Graph.Goals.Num());
		for (int J = 0; J < Locks; ++J)
		{
			const auto& Group = Plan.Graph.Groups[Plan.Graph.Layout[J].Group];
			for (int G : Group.Goals) FitGoals[J].Weight = FMath::Max(FitGoals[J].Weight, FitGoals[G].Weight);
		}
		auto FitSamples = Plan.Samples;
		FitSamples.Append(Samples.GetData(), Samples.Num());
		Hard::FFrame FitFrame = Frame;
		FitFrame.Contacts.Reset();
		Hard::FPlan Fit;
		Hard::FEvaluation Estimate;
		if (!Hard::FPlan::Compile(Pose.Program, FitFrame, Pose, MoveTemp(FitGoals), Fit, Trial) ||
		    !Fit.Samples.IsEmpty() || !Tracking::ConstrainCurve(Fit, Pose, Settings, Estimate, Clip.FK, true) ||
		    !Tracking::TrackCurves(Fit, FitSamples, Pose, Settings, Estimate, Clip.Iterations, Clip.FK, Aligned,
		                           History.Previous.IsSet())) return false;
		Plan.ApplyRuleInputs(Pose.Rules);
	}
	if (!Tracking::ConstrainCurve(Plan, Pose, Settings, Checked, Clip.FK, true)) return false;
	return Direct || Tracking::TrackCurves(Plan, Samples, Pose, Settings, Checked, Clip.Iterations, Clip.FK, Locks ? Aligned : Guide,
	                                      History.Previous.IsSet());
}

// Transport the accepted velocity, removing only the part pointing out of the
// feasible tangent cone. Restrict the QP to coordinates on touching faces.
void CarryTangent(const Hard::FPlan& Plan, FGoalPose& Pose, const Hard::FEvaluation& Checked,
                  const Follow::FAccepted& Previous, Follow::FAccepted& Next, const Tracking::FSettings& Settings)
{
	const double Dt = Next.Time.AsDouble() - Previous.Time.AsDouble();
	if (!(Dt > 0.) || !Checked.Rows.ContainsByPredicate([](const auto& R) {
		return !R.Equality && R.Normalized() <= 1.;
	})) return;
	Hard::FEvaluation Faces;
	AssetEdit::FIssue Trial;
	if (!Plan.Evaluate(Pose, true, Faces, Trial)) return;
	TArray<int32> Columns, Index;
	Index.Init(INDEX_NONE, Plan.Graph.Variables.Num());
	TArray<Hard::FLinearRow> Rows;
	for (const auto& R : Faces.Rows)
	{
		if ((!R.Equality && R.Normalized() > 1.) || R.Jacobian.IsEmpty()) continue;
		Hard::FLinearRow Row;
		Row.Equality = R.Equality;
		for (const auto& C : R.Jacobian)
		{
			if (C.Value == 0.) continue;
			if (Index[C.Column] == INDEX_NONE) Index[C.Column] = Columns.Add(C.Column);
			Row.A.Add({Index[C.Column], C.Value});
		}
		if (!Row.A.IsEmpty()) Rows.Add(MoveTemp(Row));
	}
	if (Columns.IsEmpty()) return;
	TArray<double> Unit, Zero, Gradient, Units;
	Unit.Init(1., Columns.Num());
	Zero.Init(0., Columns.Num());
	TMap<FRuleScalar,FVector> Measured;
	for (int K : Columns)
	{
		const auto& V = Plan.Graph.Variables[K];
		const auto C = V.Field.Component;
		const auto& A = Previous.Local[V.Field.Bone];
		const auto& B = Next.Local[V.Field.Bone];
		const double Scale = C >= EJointComponent::SlideX && C < EJointComponent::ScaleX ?
			Plan.Graph.Groups[Plan.Graph.VariableGroup[K]].LengthCm : 1.;
		FVector& Rate = Measured.FindOrAdd(V.Field, FVector::ZeroVector);
		if (const auto* Saved = Next.Rates.Find(V.Field)) Rate = *Saved;
		else if (C == EJointComponent::Orientation)
		{
			FQuat Delta = B.Orientation * A.Orientation.Inverse();
			Delta.EnforceShortestArcWith(FQuat::Identity);
			Rate = Delta.ToRotationVector() / Dt;
		}
		else
		{
			const double X = RuleCompiler::ReadScalar(A, C), Y = RuleCompiler::ReadScalar(B, C);
			Rate[V.Axis] = (C >= EJointComponent::ScaleX ? FMath::Loge(Y/X) :
				(Y-X) * (C < EJointComponent::SlideX ? UE_DOUBLE_PI / 180. : 1.)) / Dt;
		}
		Units.Add(Scale);
		Gradient.Add(-Rate[V.Axis] / Scale);
	}
	bool Outside = false;
	for (const auto& Row : Rows)
	{
		double V = 0.;
		for (const auto& A : Row.A) V -= Gradient[A.Column] * A.Value;
		if ((Row.Equality ? -FMath::Abs(V) : V) < -1.e-9) { Outside = true; break; }
	}
	Hard::FQPSolution Projected;
	if (!Outside || Hard::ActiveSet(Unit, Gradient, Rows, Zero, Settings.HardBudget.ActiveChanges, Projected)
	    != Hard::EQP::Optimal) return;
	for (int I = 0; I < Columns.Num(); ++I)
	{
		const auto& V = Plan.Graph.Variables[Columns[I]];
		Measured.FindChecked(V.Field)[V.Axis] = Projected.X[I] * Units[I];
	}
	for (const auto& R : Measured) Next.Rates.Add(R.Key, R.Value);
}
}


FFormulaPlayback::FFormulaPlayback(const Trajectory::FNativeLayout& In, TOptional<FTransform> Cycle)
	: Layout(In), Pose(*In.Program), Period(MoveTemp(Cycle))
{
	Owned.Init(0, Pose.Program.Skeleton.Bones.Num());
	for (int B = 0; B < Owned.Num(); ++B) Bones.Add(B);
	for (const auto& D : Pose.Program.Derived)
		Owned[D.Target.Bone] |= uint16(1) << int(D.Target.Component);
}

void FFormulaPlayback::MarkPeriodic(const Solve::FGoal& Goal)
{
	if (Goal.Weight > 0. && !Goal.Spec.bMissing && !Goal.Spec.bOccluded)
		PeriodicChannels.FindOrAdd(Goal.Bone) |= Goal.IsMarker() ? 1 : 2;
}

// Closed parent-local curves already carry velocity through the seam.
// Leave the end fit for partial actions, follow and coupled IK.
void FFormulaPlayback::FitSeam(const Hard::FPlan& Plan, const FNativeClip& Clip, Hard::FEvaluation& Checked, bool Direct)
{
	const auto& A = Opening[0];
	const auto& B = Opening[1];
	const double H = B.Time.AsDouble() - A.Time.AsDouble();
	const double Span = Clip.Window.End.AsDouble() - A.Time.AsDouble();
	const double Left = Clip.Window.End.AsDouble() - Plan.At.AsDouble();
	if (H <= 0. || Span < 3. * H || Left < 0.) return;
	// Limit the prediction horizon, not the displacement of earlier samples.
	// A reciprocal time factor makes a limb reverse just before the last step.
	const double Tail = FMath::Min(Span * .5, FMath::Clamp(Span * .125, 3. * H, 6. * H));
	if (Left >= Tail) return;
	const double U = FMath::Clamp((Tail - Left) / (Tail - H), 0., 1.);
	const double Weight = U * U * U * (10. + U * (6. * U - 15.));
	// Extrapolate the opening velocity at the actual sample times. Weight
	// tapers the correction to zero with two continuous derivatives.
	const double Back = Left / H;
	auto Start = A.Local, Next = B.Local;
	const auto Current = Pose.Rules.GetPose();
	auto X = Current;
	for (int Bone : Bones)
	{
		const auto& Joint = Pose.Program.Skeleton.Bones[Bone];
		if (Joint.Parent != INDEX_NONE) continue;
		auto Convert = [&](const Solve::Follow::FAccepted& Sample, FJointCoordinates& Out) {
			const FTransform Target = (Sample.World.FindChecked(Bone) * *Period).GetRelativeTransform(Plan.ComponentWorld);
			FString Why;
			FPoseResidual Residual;
			return ReadLocalPose(Joint.Frame, Target, Out, Residual, Why, &Current[Bone]);
		};
		if (!Convert(A, Start[Bone]) || !Convert(B, Next[Bone])) return;
	}
	for (const auto& V : Plan.Graph.Variables)
	{
		const int I = V.Field.Bone;
		const auto C = V.Field.Component;
		if (Direct)
		{
			const uint8 Mask = PeriodicChannels.FindRef(I);
			if ((C <= EJointComponent::Orientation && (Mask & 2)) ||
			    (C >= EJointComponent::SlideX && C < EJointComponent::ScaleX && (Mask & 1))) continue;
		}
		if (C == EJointComponent::Orientation)
		{
			if (V.Axis != 0) continue;
			auto D = Next[I].Orientation * Start[I].Orientation.Inverse();
			D.EnforceShortestArcWith(FQuat::Identity);
			const auto Target = FQuat::MakeFromRotationVector(-Back * D.ToRotationVector()) * Start[I].Orientation;
			X[I].Orientation = FQuat::Slerp(Current[I].Orientation, Target, Weight).GetNormalized();
			continue;
		}
		const bool Scale = C >= EJointComponent::ScaleX;
		auto Read = [&](const FJointCoordinates& Q) {
			const double Value = RuleCompiler::ReadScalar(Q, C);
			return Scale ? FMath::Loge(Value) : Value;
		};
		const double Goal = Read(Start[I]) + Back * (Read(Start[I]) - Read(Next[I]));
		const double Value = FMath::Lerp(Read(Current[I]), Goal, Weight);
		RuleCompiler::WriteScalar(X[I], C, Scale ? FMath::Exp(Value) : Value);
	}
	AssetEdit::FIssue Trial;
	Hard::FEvaluation Test;
	double Error;
	if (RuleCompiler::ProjectJointLimits(Pose.Program, Pose.Rules, X, Error, Trial) &&
	    Plan.SetFixed(Pose, Trial) && Plan.Evaluate(Pose, false, Test, Trial) &&
	    Test.NumericFeasible() && Test.Uncovered.IsEmpty() && Test.Proofs.IsEmpty())
	{
		Checked = MoveTemp(Test);
		return;
	}
	for (int I : Bones) Pose.Rules.SetPose(I, Current[I]);
}

bool FFormulaPlayback::Step(Hard::FFrame& F, const Input::FFrozenPose& Native,
	TArray<FGoal> Goals, TConstArrayView<FGoalSample> Samples, Models::FFollowProfile& Follow,
	Models::FBatch& Batch, FNativeClip& Clip, bool Emit, AssetEdit::FIssue& Issue)
{
	const auto& Program = Pose.Program;
	const auto& Tree = Program.Skeleton;
	const auto Begin = History.Previous ? History.Previous->Time : F.At;
	const double Start = FPlatformTime::Seconds();
	const auto Fail = [&](const FString& Why, TArray<FString> Key = {}) {
		if (Key.IsEmpty()) Key = {TEXT("bone_animation"), Clip.Alias};
		Issue = {TEXT("animation_formula_input"), FString::Printf(TEXT("%s at %.9g s. %s"),
			*Clip.Alias, F.At.AsDouble(), *Why), MoveTemp(Key)};
		Issue.File = TEXT("animation.hjson");
		return false;
	};
	if (Input::FNativePhase::Cancelled()) return false;
	if (!History.Previous)
	{
		if (!Layout.Binding->bReferenceBase)
		{
			TArray<Trajectory::FNativeRemainder> Residuals;
			if (!Layout.Read(Native, Pose, Residuals, Issue)) return false;
		}
		else for (int B : Bones)
		{
			FJointCoordinates Rest;
			FPoseResidual Residual;
			FString Why;
			const auto& Joint = Tree.Bones[B].Frame;
			if (!ReadLocalPose(Joint, Joint.ReferenceLocal, Rest, Residual, Why)) return Fail(Why);
			Pose.Rules.SetPose(B, Rest);
		}
	}
	Tracking::FSettings Settings;
	if (History.Previous) Settings.Seconds = F.At.AsDouble() - Begin.AsDouble();
	else Settings.Seconds = Clip.Rate.AsInterval();
	Solve::Follow::FParameters Params;
	if (!Follow.Sample(Batch, Begin, F.At, History, Settings, Params, F.Influence.MovingBones, Issue)) return false;
	Solve::Follow::SeedInfluence(Program, Pose, F.ComponentWorld, Settings, Params, History, F.Influence);
	Hard::FPlan Plan;
	if (!Hard::FPlan::Compile(Program, F, Pose, MoveTemp(Goals), Plan, Issue)) return false;
	if (Plan.CertifiedLockConflict)
	{
		const auto& Proof = *Plan.CertifiedLockConflict;
		Fail(Proof.Detail + TEXT(" / ") + FString::Join(Proof.OtherSource, TEXT(".")), Proof.Source);
		Issue.Code = TEXT("animation_bone_hard_conflict");
		return false;
	}
	for (const auto& Offset : Plan.CapturedKeep)
		F.Contacts[Offset.Key].AcceptedEntryOffset = Offset.Value;
	for (const auto& V : Plan.Graph.Variables)
		Owned[V.Field.Bone] |= uint16(1) << int(V.Field.Component);
	for (const auto& Fix : Plan.Fixed)
		Owned[Fix.Field.Bone] |= uint16(1) << int(Fix.Field.Component);
	Plan.ApplyRuleInputs(Pose.Rules);
	Tracking::FResult State;
	const auto Entry = Pose.Rules.GetPose();
	bool Direct = true;
	Solve::Follow::FAccepted Prediction;
	const bool Formula = FormulaCurves(Plan, F, Samples, Pose, History, Params, Settings, State.Hard, Direct, Clip, Prediction, CorrectionGuide);
	if (!Formula)
	{
		Prediction.Rates.Reset();
		Direct = false;
		for (int B : Bones) Pose.Rules.SetPose(B, Entry[B]);
		if (History.Previous && !Solve::Follow::Seed(Plan, Pose, Settings, History, Issue)) return false;
		const auto Seeds = History.Previous ? MakeArrayView(&History.Previous->Local, 1) : TArrayView<TArray<FJointCoordinates>>();
		if (!Tracking::Track(Plan, Samples, Pose, Settings, State, Issue, Seeds)) return false;
		if (State.Status != Hard::EStatus::Feasible)
		{
			// Only the lock certificates above prove an impossible request. A
			// failed local trial can still be recovered from other entry poses.
			if (!State.Hard.Proofs.IsEmpty())
			{
				const auto& Row = State.Hard.Proofs[0];
				Fail(Row.Detail, Row.Source);
			}
			else if (!State.Hard.Uncovered.IsEmpty())
			{
				const auto& Missing = State.Hard.Uncovered[0];
				Fail(Missing.Detail, Missing.Source);
			}
			else Fail(FString::Printf(TEXT("Unresolved hard row (ratio %.6g). No infeasibility proof."), State.Hard.MaxViolation));
			Issue.bPreparationIncomplete = true;
			return false;
		}
		if (History.Previous)
		{
			TArray<Solve::Follow::FStatistics> Stats;
			if (!Solve::Follow::Optimize(State, Pose, Settings, Params, History, Stats, Issue)) return false;
		}
	}
	else if (Direct) ++LocalSamples;
	if (Period && Opening.Num() == 2) FitSeam(Plan, Clip, State.Hard, Direct);
	Solve::Follow::FAccepted Next;
	if (!Solve::Follow::Capture(Pose, F.ComponentWorld, F.At, Bones, Next, Issue)) return false;
	// Preserve the terminal derivative, not the average over the last
	// interval. IK, limits and the seam may have changed individual fields.
	// Those fields resume from the actually accepted motion instead.
	for (const auto& Rate : Prediction.Rates)
	{
		const auto C = Rate.Key.Component;
		const auto& A = Prediction.Local[Rate.Key.Bone];
		const auto& B = Next.Local[Rate.Key.Bone];
		const bool Unchanged = C == EJointComponent::Orientation ? A.Orientation.Equals(B.Orientation, 1.e-10)
			: FMath::IsNearlyEqual(RuleCompiler::ReadScalar(A, C), RuleCompiler::ReadScalar(B, C), 1.e-10);
		if (Unchanged) Next.Rates.Add(Rate.Key, Rate.Value);
	}
	if (Formula && History.Previous)
		CarryTangent(Plan, Pose, State.Hard, History.Previous.GetValue(), Next, Settings);
	if (Period && Emit && Opening.Num() < 2) Opening.Add(Next);
	History.Push(MoveTemp(Next));

	if (Emit)
	{
		FString Why;
		for (int J = 0; J < Layout.ToProgram.Num(); ++J)
		{
			const int B = Layout.ToProgram[J];
			FTransform M;
			if (!BuildLocalPose(Tree.Bones[B].Frame, Accepted().Local[B], M, Why)) return Fail(Why);
			auto& T = Clip.Tracks[J];
			FQuat4f Q(M.GetRotation());
			if (!T.Rotations.IsEmpty()) Q.EnforceShortestArcWith(T.Rotations.Last());
			T.Rotations.Add(Q);
			T.Positions.Add(FVector3f(M.GetTranslation()));
			T.Scales.Add(FVector3f(M.GetScale3D()));
			T.Owned.Add(Owned[B]);
		}
		if (!Clip.SolvedSamples) Clip.NativeStart = F.At;
		++Clip.SolvedSamples;
	}
	++Clip.WindowFrames;
	Clip.MaxVariables = FMath::Max(Clip.MaxVariables, Plan.Graph.Variables.Num());
	for (const auto& G : State.Groups)
	{
		Clip.Iterations += G.Iterations;
		Clip.FK += G.FK;
	}
	if (Clip.PreviewCoverage)
	{
		auto& Scope = Clip.PreviewCoverage.GetValue();
		Scope.MaxHard = FMath::Max(Scope.MaxHard, State.Hard.MaxViolation);
		Scope.SolvingBones = FMath::Max(Scope.SolvingBones, int32(Plan.Graph.BoneVariables.Num()));
		Scope.UpdatedBones = 0;
		for (uint16 Bits : Owned) if (Bits) ++Scope.UpdatedBones;
	}
	Clip.SolveMs += (FPlatformTime::Seconds() - Start) * 1000.;
	return true;
}
}
