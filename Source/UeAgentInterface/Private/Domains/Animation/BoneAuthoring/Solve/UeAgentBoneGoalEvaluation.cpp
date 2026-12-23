#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneGoalSystem.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentMotionMath.h"
#include "Algo/BinarySearch.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneGoalRelation.h"
#include <cmath>

namespace UE::UAI::BoneAuthoring::Solve
{
namespace
{
constexpr double Rad = UE_DOUBLE_PI / 180.;
FVector Axis(int32 I)
{
	FVector V = FVector::ZeroVector;
	V[I] = 1.;
	return V;
}
FVector Select(FVector V, uint8 Axes)
{
	for (int32 I = 0; I < 3; ++I)
		if (!(Axes & (1 << I)))
			V[I] = 0.;
	return V;
}
FVector LogRotation(FQuat Q, const TOptional<FVector> &Previous)
{
	Q.Normalize();
	if (Q.W < 0.)
		Q = Q * -1.;
	FVector V(Q.X, Q.Y, Q.Z);
	const double L = V.Length();
	if (L < 1.e-15)
		return 2. * V;
	const double Angle = 2. * FMath::Atan2(L, Q.W);
	const FVector Direction = V / L;
	FVector Result = Direction * Angle;
	if (FMath::Abs(Angle - UE_DOUBLE_PI) < .002 || (Previous && Previous->Size() > UE_DOUBLE_PI))
	{
		const FVector Alt = Direction * (Angle - 2. * UE_DOUBLE_PI);
		if (Previous)
		{
			if (FVector::DistSquared(Alt, *Previous) < FVector::DistSquared(Result, *Previous))
				Result = Alt;
		}
		else if (FMath::Abs(Q.W) < 1.e-12)
		{
			const int32 Major = FMath::Abs(V.X) >= FMath::Abs(V.Y) && FMath::Abs(V.X) >= FMath::Abs(V.Z) ? 0
			                    : FMath::Abs(V.Y) >= FMath::Abs(V.Z)                                     ? 1
			                                                                                             : 2;
			if (Direction[Major] < 0.)
				Result = Alt;
		}
	}
	return Result;
}
bool Invalid(AssetEdit::FIssue &I, const FGoal *T, FString Why)
{
	I = {TEXT("animation_goal_evaluation_invalid"), MoveTemp(Why), T ? T->Source : TArray<FString>{}};
	I.File = TEXT("animation.hjson");
	return false;
}
enum EScaleFlags : uint8
{
	Uniform = 0,
	Nonuniform = 1,
	Nonpositive = 2
};
uint8 Flags(FVector S)
{
	const double T = 1e-10 * FMath::Max(1., S.GetAbsMax());
	return (S.X <= 0 || S.Y <= 0 || S.Z <= 0 ? Nonpositive : 0) |
	       (FMath::Abs(S.X - S.Y) > T || FMath::Abs(S.Y - S.Z) > T ? Nonuniform : 0);
}
struct FWorld
{
	const FInfluenceGraph &Graph;
	FRuleCandidate &Candidate;
	const FTransform &Component;
	TArray<FTransform> Cached;
	TArray<int32> Epoch;
	int32 Generation = 1;
	TArray<uint8> ScaleFlags;
	FWorld(const FInfluenceGraph &G, FRuleCandidate &C, const FTransform &W) : Graph(G), Candidate(C), Component(W)
	{
		const int32 N = G.Program->Skeleton.Bones.Num();
		Cached.SetNum(N);
		Epoch.Init(0, N);
		ScaleFlags.Init(255, N);
	}
	bool Get(int32 Bone, FTransform &Out, AssetEdit::FIssue &I)
	{
		if (Bone == INDEX_NONE)
		{
			Out = Component;
			return true;
		}
		if (Epoch[Bone] != Generation)
		{
			if (!Candidate.ReadComponentTransform(Bone, Cached[Bone], I))
				return false;
			Cached[Bone] = FCompiledSkeletonDefinition::ToWorld(Cached[Bone], Component);
			Epoch[Bone] = Generation;
		}
		Out = Cached[Bone];
		return true;
	}
	uint8 Scales(int32 B)
	{
		if (B == INDEX_NONE)
			return Flags(Component.GetScale3D());
		if (ScaleFlags[B] == 255)
		{
			const auto &Bone = Graph.Program->Skeleton.Bones[B];
			ScaleFlags[B] =
			    Scales(Bone.Parent) | Flags(Bone.Frame.ZeroLocal.GetScale3D() * Candidate.GetPose()[B].Scale);
		}
		return ScaleFlags[B];
	}
};
struct FMeasured
{
	FTransform Target, Ref;
	FQuat RelativeQ = FQuat::Identity;
	FVector Relative = FVector::ZeroVector, Error = FVector::ZeroVector;
	FVector4d Actual = FVector4d(0, 0, 0, 0);
	bool bMissing = false;
};
// Internal quadrature queries are world translations at a static local
// offset. They have no goal projection, animated reference or angular
// channel. Evaluate the very same frame multiplication for regular
// queries and for each side of a measured material derivative.
bool MaterialPoint(FWorld& W,const FGoal& T,FVector& Result,AssetEdit::FIssue& I)
{
	FTransform Frame;
	if (!W.Get(T.Bone,Frame,I)) return false;
	const auto At=T.Anchor*Frame;
	if (!At.IsValid()) return Invalid(I,&T,TEXT("The candidate's anchor or reference transform is not finite and normalized."));
	Result=At.GetTranslation();
	return true;
}
bool Measure(FWorld &W, const FGoal &T, const FGoalSample &S, const TOptional<FVector> &Previous, FMeasured &M,
             AssetEdit::FIssue &I)
{
	FTransform BW;
	if (!W.Get(T.Bone, BW, I))
		return false;
	M.Target = T.Anchor * BW;
	if (T.ReferenceBone == INDEX_NONE)
		M.Ref = S.FrozenReferenceWorld;
	else
	{
		if (!W.Get(T.ReferenceBone, BW, I))
			return false;
		M.Ref = T.ReferenceAnchor * BW;
	}
	if (!M.Ref.IsValid() || !M.Target.IsValid())
		return Invalid(I, &T, TEXT("The candidate's anchor or reference transform is not finite and normalized."));
	const auto V = S.Expected.Value;
	const auto R = M.Ref.GetRotation();
	switch (T.Channel)
	{
	case EGoalChannel::Position:
	{
		auto Desired=V;
		M.bMissing=Input::Relation::Observe(T.Spec,M.Target,M.Ref,M.Actual,&M.Relative)!=nullptr ||
		           !Input::Relation::Normalize(T.Spec,Desired);
		if (!M.bMissing) M.Error=Select(Input::Relation::Residual(T.Spec,M.Actual,Desired),T.Axes);
	}
		break;
	case EGoalChannel::Orientation: {
		FQuat Desired(V.X, V.Y, V.Z, V.W);
		if (!Desired.IsNormalized() || Desired.ContainsNaN())
			return Invalid(I, &T, TEXT("Expected a finite unit target orientation."));
		M.RelativeQ = (R.Inverse() * M.Target.GetRotation()).GetNormalized();
		const auto Q = M.RelativeQ;
		M.Actual = FVector4d(Q.X, Q.Y, Q.Z, Q.W);
		M.Error = LogRotation(Q * Desired.Inverse(), Previous);
		break;
	}
	case EGoalChannel::Scale:
		for (int32 J = 0; J < 3; ++J)
		{
			const double A = M.Ref.GetScale3D()[J], B = M.Target.GetScale3D()[J], Ratio = A != 0. ? B / A : 0.;
			M.Actual[J] = Ratio;
			if (!(T.Axes & (1 << J)))
				continue;
			if (!(Ratio > 0.) || !FMath::IsFinite(Ratio) || !(V[J] > 0.) || !FMath::IsFinite(V[J]))
				return Invalid(I, &T,
				               FString::Printf(TEXT("Axis %c needs a positive representable target/reference scale "
				                                    "quotient and expected multiplier."),
				                               TEXT("xyz")[J]));
			M.Relative[J] = std::log(Ratio);
			M.Error[J] = M.Relative[J] - std::log(V[J]);
		}
		break;
	}
	return !M.Error.ContainsNaN() || Invalid(I, &T, TEXT("The target residual is non-finite."));
}
struct FDofMotion
{
	FVector Axis = FVector::ZeroVector, Origin = FVector::ZeroVector;
	bool Rotation = false;
};
bool Dof(FWorld &W, const FVariable &V, double Length, FDofMotion &D, AssetEdit::FIssue &I)
{
	const int32 B = V.Field.Bone;
	const auto C = V.Field.Component;
	const auto &Bone = W.Graph.Program->Skeleton.Bones[B];
	const auto &F = Bone.Frame;
	FTransform Parent, Joint;
	if (!W.Get(Bone.Parent, Parent, I) || !W.Get(B, Joint, I))
		return false;
	const FQuat Basis = F.ZeroLocal.GetRotation() * F.Basis;
	const auto &Pose = W.Candidate.GetPose()[B];
	FVector A = Axis(V.Axis);
	D.Origin = Joint.GetTranslation();
	if (C >= EJointComponent::SlideX)
	{
		FVector Shift = Basis.RotateVector(A * Length);
		if (Bone.Parent != INDEX_NONE)
		{
			FTransform NativeParent;
			if (!W.Candidate.ReadComponentTransform(Bone.Parent, NativeParent, I))
				return false;
			Shift = NativeParent.TransformVector(Shift);
		}
		// Preserve the native component-then-world association under rotated nonuniform scale.
		D.Axis = W.Component.TransformVector(Shift);
		return true;
	}
	D.Rotation = true;
	if (F.Rotation == EJointRotation::RotationVector)
		A = Motion::Math::RotationDerivative(Pose.Rotation * Rad, A, false);
	else if (F.Rotation == EJointRotation::Ball)
	{
		const FVector Swing(0., Pose.Rotation.Y * Rad, Pose.Rotation.Z * Rad);
		A = C == EJointComponent::Twist ? FQuat::MakeFromRotationVector(Swing).RotateVector(A)
		                                : Motion::Math::RotationDerivative(Swing, A, false);
	}
	D.Axis = Parent.GetRotation().RotateVector(Basis.RotateVector(A));
	return true;
}
bool Nonzero(FVector V)
{
	return V.GetAbsMax() > 2e-9;
}
void Append(FGoalRow &R, int32 Variable, FVector Residual, FVector Motion, EDerivative Kind, FGoalEvaluation &E,
            int8 Sides = 0)
{
	if (Nonzero(Residual) || Nonzero(Motion))
		R.Columns.Add({Variable, Residual, Motion, Kind, Sides});
	else
		++E.CancelledPairs;
}
struct FDifference
{
	int32 Goal;
	EDerivative Kind;
};
void Tally(const FRuleCandidate &C, FGoalEvaluation &E)
{
	E.FK += C.EvaluatedFK;
	E.EvaluatedRules += C.EvaluatedRules;
	E.EvaluatedDerived += C.EvaluatedDerived;
}
} // namespace
bool Increment(const FVariable &V, double Step, double Length, FJointCoordinates &P)
{
	if (!FMath::IsFinite(Step) || !(Length > 0.) || !FMath::IsFinite(Length))
		return false;
	const auto C = V.Field.Component;
	if (C == EJointComponent::Orientation)
	{
		P.Orientation = (FQuat::MakeFromRotationVector(Axis(V.Axis) * Step) * P.Orientation).GetNormalized();
		return !P.Orientation.ContainsNaN();
	}
	const double Value = RuleCompiler::ReadScalar(P, C);
	const double Next = C >= EJointComponent::ScaleX
	                        ? Value * std::exp(Step)
	                        : Value + Step * (C >= EJointComponent::SlideX ? Length : 1. / Rad);
	if (!FMath::IsFinite(Next) || (C >= EJointComponent::ScaleX && Next <= 0.))
		return false;
	RuleCompiler::WriteScalar(P, C, Next);
	return true;
}
bool Evaluate(const FInfluenceGraph &G, FGoalPose &Pose, const FTransform &CW, TConstArrayView<FGoalSample> S,
              bool Derivatives, FGoalEvaluation &Output, AssetEdit::FIssue &Issue)
{
	if (S.Num() != G.Goals.Num())
		return Invalid(Issue, nullptr, TEXT("One sample per target is required."));
	return EvaluateGoalPrefix(G, Pose, CW, S, Derivatives, Output, Issue);
}
template <typename TQuery>
static bool EvaluateBatch(const FInfluenceGraph &G, FGoalPose &Pose, const FTransform &CW, int Count, TQuery &&Query,
                          bool Derivatives, FGoalEvaluation &Output, AssetEdit::FIssue &Issue, bool AllowUnknownRules)
{
	if (!G.Program || G.Program != &Pose.Program || !CW.IsValid())
		return Invalid(Issue, nullptr, TEXT("Use one compiled program, its candidate and one sample per target."));
	auto &C = Pose.Rules;
	auto Refresh = [&](AssetEdit::FIssue &Error) {
		return AllowUnknownRules ? C.EvaluateKnown(Error) : C.Evaluate(Error);
	};
	for (int32 I = 0; I < G.ActiveRuleGroups.Num(); ++I)
		C.SetGroup(I, G.ActiveRuleGroups[I]);
	FGoalEvaluation E;
	// No active queries still requires the rule update and the group-sized
	// result, but no world transforms or per-variable differential tables.
	if (!Count)
	{
		if (!Refresh(Issue)) return false;
		E.GroupEnergy.Init(0.,G.Groups.Num());
		Tally(C,E);
		Output=MoveTemp(E);
		return true;
	}
	FWorld W(G, C, CW);
	E.Rows.SetNum(Count);
	E.GroupEnergy.Init(0., G.Groups.Num());
	TArray<double> Weights;
	Weights.Init(0., G.Groups.Num());
	// Keep the general goal chart for mixed batches. The inertia stencil
	// and its parent transport only need a vector per point, not three
	// copies of two transforms per quadrature node.
	bool Material=Query(0).bMaterialPoint;
	for (int I=0; I<Count && Material; ++I)
	{
		const auto& Q=Query(I);
		const auto& T=*Q.Target;
		Material=Q.bMaterialPoint && T.Channel==EGoalChannel::Position &&
			T.ReferenceBone==INDEX_NONE && T.Spec.Mode==Input::EGoalMode::Exact && T.Axes==7 &&
			Q.Sample->FrozenReferenceWorld.Equals(FTransform::Identity,0.) &&
			Q.Sample->Expected.Value==FVector4d(0.,0.,0.,0.);
	}
	TArray<FMeasured> Base;
	if (!Material) Base.SetNum(Count);
	FMeasured Position;
	TArray<TArray<FDifference>> Numeric;
	if (Derivatives)
		Numeric.SetNum(G.Variables.Num());
	TArray<FDofMotion> Units;
	TArray<const FGoalColumns*> RigidLayouts;
	TBitArray<> HasUnit(false, Derivatives ? G.Variables.Num() : 0);
	if (Derivatives)
		Units.SetNum(G.Variables.Num());
	if (!Refresh(Issue))
		return false;
	for (int32 I = 0; I < Count; ++I)
	{
		const auto &T = *Query(I).Target;
		const auto &Plan = *Query(I).Layout;
		const int32 Group = Plan.Group;
		const double L = G.Groups[Group].LengthCm;
		const auto Ch = T.Channel;
		const bool MetricIsUnitless = Ch==EGoalChannel::Position && Input::Relation::Unitless(T.Spec.Mode);
		const double Normalize = Ch == EGoalChannel::Position && !MetricIsUnitless ? 1. / L : 1.;
		auto &M = Material ? Position : Base[I];
		if (Material)
		{
			if (!MaterialPoint(W,T,M.Relative,Issue)) return false;
			M.Target.SetTranslation(M.Relative);
			M.Error=M.Relative;
			M.Actual=FVector4d(M.Relative,0.);
		}
		else if (!Measure(W, T, *Query(I).Sample, Query(I).Sample->PreviousRotationError, M, Issue))
			return false;
		auto &R = E.Rows[I];
		R.Goal = Query(I).Id;
		R.Group = Group;
		R.Weight = T.Weight;
		R.Actual = M.Actual;
		R.RelativePoint=M.Relative;
		R.bMissing = M.bMissing;
		R.Error = M.Error * Normalize;
		R.DisplayError = M.Error;
		if (Ch == EGoalChannel::Orientation)
			R.DisplayError /= Rad;
		if (Ch == EGoalChannel::Scale)
			for (int32 J = 0; J < 3; ++J)
				R.DisplayError[J] = 100. * std::expm1(M.Error[J]);
		const double RateUnit = Ch == EGoalChannel::Orientation ? Rad : Normalize;
		R.ExpectedVelocity = Select(Query(I).Sample->Expected.Velocity, T.Axes) * RateUnit;
		R.ExpectedAcceleration = Select(Query(I).Sample->Expected.Acceleration, T.Axes) * RateUnit;
		if (R.ExpectedVelocity.ContainsNaN() || R.ExpectedAcceleration.ContainsNaN())
			return Invalid(Issue, &T, TEXT("A target derivative is non-finite."));
		R.Tolerance = MetricIsUnitless ? .005 : Ch == EGoalChannel::Position ? FMath::Clamp(.005 * L, .02, .20) / L
		              : Ch == EGoalChannel::Orientation ? .25 * Rad
		                                                : std::log(1.005);
		// An unavailable observation is diagnostic state, never a successful
		// zero-residual observation.  Keep its row for readback, but do not
		// manufacture effort or Jacobian columns from it.
		if (M.bMissing)
		{
			R.Error = FVector::ZeroVector;
			R.DisplayError = FVector::ZeroVector;
			continue;
		}
		Weights[Group] += T.Weight;
		E.GroupEnergy[Group] += .5 * T.Weight * R.Error.SizeSquared();
		if (!Derivatives)
			continue;
		// Keep the normal base measurement, validation, and ordered batch of
		// +/- probes. A material row with *any* numerical support participates
		// in side selection even when every numerical entry cancelled.
		if (auto* Old=Query(I).MaterialDerivative; Old && !Old->bNumericSupport && !Old->bMissing &&
		    !Query(I).bValidateOnly && Old->Group==Group && Old->Actual==R.Actual &&
		    Old->RelativePoint==R.RelativePoint && Old->Error==R.Error)
		{
			R.Columns=MoveTemp(Old->Columns);
			R.bRigidMaterial=Old->bRigidMaterial;
			++E.ReusedAnalyticRows;
			continue;
		}
		const auto QR = M.Ref.GetRotation();
		const FVector Arm = M.Target.GetTranslation() - M.Ref.GetTranslation();
		const uint8 ScalePath =
		    W.Scales(T.Bone) | Flags(T.Anchor.GetScale3D()) |
		    (T.ReferenceBone != INDEX_NONE ? (W.Scales(T.ReferenceBone) | Flags(T.ReferenceAnchor.GetScale3D())) : 0);
		const bool ValidateOnly=Query(I).bValidateOnly;
		if (!ValidateOnly) R.Columns.Reserve(Plan.Possible.Num());
		// A material frame has one screw per supporting joint, shared by
		// all of its quadrature points. Resolve this basis once per layout
		// and pose, preserving point order and the usual small-column cut.
		if (Query(I).bMaterialPoint && T.Bone!=INDEX_NONE && Ch==EGoalChannel::Position &&
		    T.Spec.Mode==Input::EGoalMode::Exact && T.ReferenceBone==INDEX_NONE && T.Axes==7 &&
		    QR==FQuat::Identity && ScalePath==Uniform)
		{
			if (RigidLayouts.IsEmpty()) RigidLayouts.Init(nullptr,G.Preorder.Num());
			auto& Layout=RigidLayouts[T.Bone];
			if (Layout!=&Plan && !Plan.Possible.ContainsByPredicate([&](int K) {
				const auto& F=G.Variables[K].Field;
				return (F.Component>=EJointComponent::ScaleX || !G.Ancestor(F.Bone,T.Bone)) &&
				       Algo::BinarySearch(Plan.ViaDerived,K)==INDEX_NONE;
			}))
			{
				for (int K : Plan.Possible) if (!HasUnit[K] && (Plan.ViaDerived.IsEmpty() || Algo::BinarySearch(Plan.ViaDerived,K)==INDEX_NONE))
				{
					if (!Dof(W,G.Variables[K],L,Units[K],Issue)) return false;
					HasUnit[K]=true;
				}
				Layout=&Plan;
			}
			if (Layout==&Plan)
			{
				// A derived dependency affects its own columns only. Keep its
				// ordered +/- measurements in the same validation batch.
				R.bRigidMaterial=Plan.ViaDerived.IsEmpty();
				E.AnalyticPairs+=Plan.Possible.Num();
				for (int K : Plan.Possible)
				{
					if (!R.bRigidMaterial && Algo::BinarySearch(Plan.ViaDerived,K)!=INDEX_NONE)
					{
						R.bNumericSupport=true;
						Numeric[K].Add({I,EDerivative::NumericDerived});
						++E.NumericPairs;
						--E.AnalyticPairs;
						continue;
					}
					if (ValidateOnly) continue;
					const auto& D=Units[K];
					const auto Velocity=(D.Rotation ? D.Axis.Cross(M.Target.GetTranslation()-D.Origin) : D.Axis)*Normalize;
					Append(R,K,Velocity,Velocity,EDerivative::Rigid,E);
				}
				continue;
			}
		}
		for (int32 K : Plan.Possible)
		{
			const auto &V = G.Variables[K];
			const bool B = G.Ancestor(V.Field.Bone, T.Bone), A = G.Ancestor(V.Field.Bone, T.ReferenceBone);
			const bool Scale = V.Field.Component >= EJointComponent::ScaleX,
			           Slide = V.Field.Component >= EJointComponent::SlideX && !Scale;
			const bool Derived = Algo::BinarySearch(Plan.ViaDerived, K) != INDEX_NONE;
			if (!Derived &&
			    ((Ch == EGoalChannel::Scale && !Scale) || (Ch == EGoalChannel::Orientation && (Scale || Slide))) &&
			    !(ScalePath & Nonpositive))
			{
				++E.CancelledPairs;
				continue;
			}
			const bool NumericScale = (ScalePath & Nonpositive) ||
			                          (Ch == EGoalChannel::Position && (Scale || (!Slide && (ScalePath & Nonuniform))));
			const bool Chart = Ch == EGoalChannel::Orientation && M.Error.Size() > 2. * UE_DOUBLE_PI - .01;
			if (Derived || NumericScale || Chart)
			{
				R.bNumericSupport=true;
				Numeric[K].Add({I, Derived ? EDerivative::NumericDerived
				                   : Chart ? EDerivative::NumericChart
				                           : EDerivative::NumericScale});
				++E.NumericPairs;
				continue;
			}
			++E.AnalyticPairs;
			if (Ch == EGoalChannel::Scale)
			{
				if (ValidateOnly) continue;
				const auto D = Select(Axis(V.Axis) * (int32(B) - int32(A)), T.Axes);
				Append(R, K, D, D, EDerivative::LogScale, E);
				continue;
			}
			if (!HasUnit[K])
			{
				if (!Dof(W, V, L, Units[K], Issue))
					return false;
				HasUnit[K] = true;
			}
			if (ValidateOnly) continue;
			const auto &D = Units[K];
			FVector Motion=FVector::ZeroVector;
			if (Ch==EGoalChannel::Orientation)
				Motion=QR.UnrotateVector(D.Axis*double(int32(B)-int32(A)));
			else
			{
				const auto DB=B ? (D.Rotation ? D.Axis.Cross(M.Target.GetTranslation()-D.Origin) : D.Axis) : FVector::ZeroVector;
				const auto DA=A ? (D.Rotation ? D.Axis.Cross(M.Ref.GetTranslation()-D.Origin) : D.Axis) : FVector::ZeroVector;
				const auto Spin=A && D.Rotation ? D.Axis.Cross(Arm) : FVector::ZeroVector;
				const auto RelativeSpin=D.Rotation ? QR.UnrotateVector(D.Axis*double(int32(B)-int32(A))) : FVector::ZeroVector;
				const FVector DP=QR.UnrotateVector(DB-DA-Spin);
				Motion=Select(Input::Relation::Differential(T.Spec,M.Relative,FVector(M.Actual),DP,RelativeSpin),T.Axes)*Normalize;
			}
			const auto J=Ch==EGoalChannel::Orientation ? BoneAuthoring::Motion::Math::RotationDerivative(M.Error,Motion,true) :
			             Input::Relation::InRange(T.Spec,M.Actual.X) ? FVector::ZeroVector : Motion;
			Append(R,K,J,Motion,EDerivative::Rigid,E);
		}
	}
	Tally(C, E);
	for (int32 I = 0; I < Weights.Num(); ++I)
		if (Weights[I] > 0.)
			E.GroupEnergy[I] /= Weights[I];
	// A borrowed native pose can supply a *complete* measured stencil.
	// Reuse only if all numerical queries (including parent points) have
	// that exact donor. Partial reuse can change the valid +/- side of
	// another query or the order in which locals get reconstructed.
	if (Derivatives && Material && AllowUnknownRules)
	{
		bool Complete=true;
		for (const auto& Batch : Numeric)
		for (const auto& Job : Batch)
		{
			const auto& Q=Query(Job.Goal);
			const auto* Old=Q.MaterialDerivative;
			const auto& R=E.Rows[Job.Goal];
			if (!Old || !Old->bNumericSupport || Old->bMissing || Q.bValidateOnly ||
				Old->Group!=R.Group || Old->Actual!=R.Actual || Old->Error!=R.Error)
			{ Complete=false; break; }
		}
		if (Complete)
		{
			for (int I=0; I<Count; ++I)
				if (E.Rows[I].bNumericSupport)
					E.Rows[I].Columns=MoveTemp(Query(I).MaterialDerivative->Columns);
			Numeric.Reset();
		}
	}
	TArray<FMeasured> Plus, Minus;
	TArray<FVector> HighPoints,LowPoints;
	for (int32 K = 0; K < Numeric.Num(); ++K)
	{
		const auto &Work = Numeric[K];
		if (Work.IsEmpty())
			continue;
		const auto &V = G.Variables[K];
		const int32 B = V.Field.Bone;
		const double L = G.Groups[G.VariableGroup[K]].LengthCm;
		const auto Original = C.GetPose()[B];
		constexpr double Step = 1.e-5;
		if (Material)
		{
			HighPoints.SetNumUninitialized(Work.Num(),EAllowShrinking::No);
			LowPoints.SetNumUninitialized(Work.Num(),EAllowShrinking::No);
		}
		else
		{
			Plus.Reset(Work.Num());
			Minus.Reset(Work.Num());
			Plus.SetNum(Work.Num());
			Minus.SetNum(Work.Num());
		}
		auto Side = [&](double H, TArray<FMeasured> &Targets,TArray<FVector>& Positions, AssetEdit::FIssue &Error) {
			auto Q = Original;
			if (!Increment(V, H, L, Q))
				return false;
			C.SetPose(B, Q);
			++W.Generation;
			++E.Perturbations;
			if (!Refresh(Error))
				return false;
			for (int32 J = 0; J < Work.Num(); ++J)
			{
				const int32 I = Work[J].Goal;
				if (Material)
				{
					if (!MaterialPoint(W,*Query(I).Target,Positions[J],Error)) return false;
				}
				else if (!Measure(W, *Query(I).Target, *Query(I).Sample, Base[I].Error, Targets[J], Error))
					return false;
			}
			Tally(C, E);
			return true;
		};
		AssetEdit::FIssue PlusIssue, MinusIssue;
		const bool HasPlus = Side(Step, Plus, HighPoints, PlusIssue), HasMinus = Side(-Step, Minus, LowPoints, MinusIssue);
		C.SetPose(B, Original);
		++W.Generation;
		if (!Refresh(Issue))
			return false;
		Tally(C, E);
		if (!HasPlus && !HasMinus)
		{
			Issue = PlusIssue.Code.IsEmpty() ? MinusIssue : PlusIssue;
			return Issue.Code.IsEmpty() ? Invalid(Issue, nullptr, TEXT("Neither perturbation is representable."))
			                            : false;
		}
		const double H = (int32(HasPlus) + int32(HasMinus)) * Step;
		for (int32 J = 0; J < Work.Num(); ++J)
		{
			const int32 I = Work[J].Goal;
			if (Query(I).bValidateOnly) continue;
			if (Material)
			{
				auto& Row=E.Rows[I];
				const FVector& High=HasPlus ? HighPoints[J] : Row.RelativePoint;
				const FVector& Low=HasMinus ? LowPoints[J] : Row.RelativePoint;
				const FVector D=(High-Low)*((1./L)/H);
				Append(Row,K,D,D,Work[J].Kind,E,HasPlus && HasMinus ? 2 : HasPlus ? 1 : -1);
				continue;
			}
			const auto &T = *Query(I).Target;
			const auto &P = HasPlus ? Plus[J] : Base[I];
			const auto &M = HasMinus ? Minus[J] : Base[I];
			const bool Relation=T.Channel==EGoalChannel::Position && T.Spec.Mode!=Input::EGoalMode::Exact;
			const double Normalize=T.Channel==EGoalChannel::Position && !Input::Relation::Unitless(T.Spec.Mode) ? 1./L : 1.;
			// A perturbation can cross the focal plane. Keep the valid base
			// observation, differentiating on its measured side only.
			const bool A=HasPlus && !P.bMissing,Both=HasMinus && !M.bMissing;
			if (!A && !Both) continue;
			const auto& High=A ? P : Base[I];
			const auto& Low=Both ? M : Base[I];
			const double H0=A && Both ? H : Step;
			const FVector D=(High.Error-Low.Error)*(Normalize/H0);
			const FVector Y=T.Channel==EGoalChannel::Orientation ? LogRotation(High.RelativeQ*Low.RelativeQ.Inverse(),{})/H0 :
				Select(Relation ? FVector(High.Actual)-FVector(Low.Actual) : High.Relative-Low.Relative,T.Axes)*(Normalize/H0);
			Append(E.Rows[I],K,D,Y,Work[J].Kind,E,A && Both ? 2 : A ? 1 : -1);
		}
	}
	if (Derivatives)
		for (auto &R : E.Rows)
			for (int J=1; J<R.Columns.Num(); ++J)
				if (R.Columns[J-1].Variable>=R.Columns[J].Variable)
				{
					R.Columns.Sort([](const auto &A, const auto &B) { return A.Variable < B.Variable; });
					break;
				}
	Output = MoveTemp(E);
	return true;
}
bool EvaluateGoalPrefix(const FInfluenceGraph &G, FGoalPose &Pose, const FTransform &CW, TConstArrayView<FGoalSample> S,
                        bool D, FGoalEvaluation &O, AssetEdit::FIssue &I, bool Allow)
{
	if (S.Num() > G.Goals.Num())
		return Invalid(I, nullptr, TEXT("Target prefix exceeds the compiled graph."));
	return EvaluateBatch(
	    G, Pose, CW, S.Num(), [&](int J) { return FGoalQuery{&G.Goals[J], &G.Layout[J], &S[J], J}; }, D, O, I, Allow);
}
bool EvaluateQueries(const FInfluenceGraph &G, FGoalPose &Pose, const FTransform &CW, TConstArrayView<FGoalQuery> Q,
                     bool D, FGoalEvaluation &O, AssetEdit::FIssue &I, bool Allow)
{
	return EvaluateBatch(G, Pose, CW, Q.Num(), [&](int J) -> const FGoalQuery & { return Q[J]; }, D, O, I, Allow);
}
} // namespace UE::UAI::BoneAuthoring::Solve
