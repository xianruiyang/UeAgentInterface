#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneMotionSummary.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneGoalRelation.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentHardDomain.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationInput.h"

namespace UE::UAI::BoneAuthoring::Diagnostics
{
namespace
{
using Solve::Hard::FContact;

struct FExtremum
{
	int32 Count = 0;
	double Rank = 0.;
	TSharedPtr<FJsonObject> Row;

	void Add(double Score, double Value, const FString& Source, const FString& Other, FRational At,
	         double Fps, int32 Index = INDEX_NONE)
	{
		if (!FMath::IsFinite(Score)) return;
		if (++Count > 1 && Score <= Rank) return;
		Rank = Score;
		Row = MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("source"), Source);
		if (!Other.IsEmpty()) Row->SetStringField(TEXT("against"), Other);
		Row->SetNumberField(TEXT("value"), Value);
		Row->SetNumberField(TEXT("frame"), At.AsDouble() * Fps);
		if (Index != INDEX_NONE) Row->SetNumberField(TEXT("key"), Index);
	}

	void Write(FJsonObject& Out, const TCHAR* Label) const
	{
		if (!Row) return;
		Row->SetNumberField(TEXT("observations"), Count);
		Out.SetObjectField(Label, Row);
	}
};

bool SameReference(const Input::FReference& A, const Input::FReference& B)
{
	return A.Kind == B.Kind && A.Bone == B.Bone && A.Binding == B.Binding && A.Anchor.Equals(B.Anchor, 0.);
}

// This upper bound deliberately assumes a unit-scale component. Its world scale is not in a draft.
// Reject the estimate for any scalable ancestor, non-unit bind scale, movable link or non-ancestor reference.
TOptional<double> ChainLength(const FCompiledSkeletonDefinition& Tree, int32 Bone,
                             const Source::FInputSelection& Selection)
{
	const auto& Ref = Selection.Reference;
	int32 Stop = INDEX_NONE;
	if (Ref.Kind == Input::EReferenceKind::SameTreeBone)
	{
		const int32* Index = Tree.IndexByName.Find(Ref.Bone);
		if (!Index) return {};
		Stop = *Index;
	}
	else if (Ref.Kind != Input::EReferenceKind::Component) return {};
	double Length = Ref.Anchor.GetTranslation().Size() + Selection.Anchor.GetTranslation().Size();
	bool Reached = false;
	for (int32 I = Bone; I != INDEX_NONE; I = Tree.Bones[I].Parent)
	{
		const auto& Frame = Tree.Bones[I].Frame;
		if (Frame.ScaleAxes || Frame.ZeroLocal.GetScale3D() != FVector::OneVector) return {};
		if (I == Stop) Reached = true;
		if (Reached) continue;
		if (Frame.SlideAxes) return {};
		Length += Frame.ZeroLocal.GetTranslation().Size();
	}
	if (!Reached && Stop != INDEX_NONE) return {};
	return Length;
}

double AngularSeparation(const FQuat& A, const FQuat& B)
{
	return FMath::RadiansToDegrees(A.AngularDistance(B));
}

struct FCompetition
{
	FExtremum Position, Orientation;
	int32 AwaitEntry = 0;

	void Compare(const FString& Source, const FContact& Lock, const FTransform& Target, uint8 Axes, bool Angular,
	             bool Unknown, FRational At, double Fps, int32 Index = INDEX_NONE)
	{
		const uint8 Shared = Axes & Lock.Axes;
		if (!Shared && !(Angular && Lock.Orientation)) return;
		if (Lock.Keep || Unknown)
		{
			++AwaitEntry;
			return;
		}
		const auto Other = FString::Join(Lock.Source, TEXT("."));
		if (Shared)
		{
			FVector D = Target.GetTranslation() - Lock.Offset.GetTranslation();
			for (int32 I = 0; I < 3; ++I)
				if (!(Shared & (1 << I))) D[I] = 0.;
			Position.Add(D.Size(), D.Size(), Source, Other, At, Fps, Index);
		}
		if (Angular && Lock.Orientation)
		{
			const double D = AngularSeparation(Target.GetRotation(), Lock.Offset.GetRotation());
			Orientation.Add(D, D, Source, Other, At, Fps, Index);
		}
	}
};
} // namespace

void DraftGeometry(const FConstraintProgram& P, TConstArrayView<FActionView> Actions,
                   TConstArrayView<FContact> Contacts, const FFocus& Focus, FSnapshot& Snapshot)
{
	const double Fps = Snapshot.Display.AsDecimal();
	const auto& Tree = P.Skeleton;
	FCompetition Hard, Goal;
	FExtremum Reach, Chart, Nearest, Outside, Self;
	int32 Unmapped = 0;
	TMap<int32, TArray<const FNumericConstraint*>> Limits;
	for (const auto& R : P.Rules)
		if (R.Group == INDEX_NONE && R.Unit == ERuleUnit::Degrees && P.Expressions.IsValidIndex(R.Measured))
		{
			const auto& M = P.Expressions[R.Measured];
			if (M.Op == ERuleOp::Scalar) Limits.FindOrAdd(M.Scalar.Bone).Add(&R);
		}

	for (int32 I = 0; I < Contacts.Num(); ++I)
	{
		const auto& A = Contacts[I];
		if (!A.ExplicitLock || (Focus.Local && Focus.Bone != A.Bone)) continue;
		for (int32 J = 0; J < I; ++J)
		{
			const auto& B = Contacts[J];
			const FTimeWindow W{FMath::Max(A.Window.Begin, B.Window.Begin), FMath::Min(A.Window.End, B.Window.End)};
			if (!B.ExplicitLock || !(W.Begin < W.End) || !Focus.Includes(W) || A.Bone != B.Bone ||
			    !A.From.Equals(B.From, 0.) || !SameReference(A.Reference, B.Reference)) continue;
			Hard.Compare(FString::Join(A.Source, TEXT(".")), B, A.Offset, A.Axes, A.Orientation, A.Keep,
			             Focus.At.Get(W.Begin), Fps);
		}
	}

	for (const auto& Action : Actions)
	{
		const auto& A = *Action.Operation;
		const auto& Selection = *Action.DraftInput;
		const auto& Ref = Selection.Reference;
		const auto* Bone = Tree.IndexByName.Find(A.Use.Bone);
		if (!Bone || Input::Relation::Missing(Action.Goal)) continue;
		const auto& Node = Tree.Bones[*Bone];
		const bool Direct = Ref.Kind == Input::EReferenceKind::Component ? Node.Parent == INDEX_NONE :
		    Ref.Kind == Input::EReferenceKind::SameTreeBone && Tree.Bones.IsValidIndex(Node.Parent) &&
		    Tree.Bones[Node.Parent].Frame.Name == Ref.Bone;
		const bool SameBone = Ref.Kind == Input::EReferenceKind::SameTreeBone && Ref.Bone == A.Use.Bone;
		const bool Exact = Action.Goal.Mode == Input::EGoalMode::Exact;
		const bool Rotation = Exact && A.Use.Channel == TEXT("orientation");
		const bool Position = Exact && A.Use.Channel == TEXT("position");
		const bool Distance = Action.Goal.Mode == Input::EGoalMode::Distance;
		if (!Rotation && !Position && !Distance) continue;
		const auto Path = FString::Join(A.Use.Source, TEXT("."));
		const auto Length = ChainLength(Tree, *Bone, Selection);
		for (int32 I = 0; I < A.Keys.Num(); ++I)
		{
			const auto& K = A.Keys[I];
			if (!K.LockedTime || (Focus.At && *Focus.At != *K.LockedTime)) continue;
			const auto T = *K.LockedTime;
			const auto& V = K.Value;
			FTransform Target = FTransform::Identity;
			if (Rotation) Target.SetRotation(FQuat(V.X, V.Y, V.Z, V.W).GetNormalized());
			else Target.SetTranslation(FVector(V));
			if (Rotation || Position)
				for (const auto& Lock : Contacts)
					if (Lock.ExplicitLock && Lock.Bone == A.Use.Bone && Lock.Window.Begin <= T && T <= Lock.Window.End &&
					    A.Use.Range.Begin < Lock.Window.End && Lock.Window.Begin < A.Use.Range.End &&
					    SameReference(Ref, Lock.Reference) && Selection.Anchor.Equals(Lock.From, 0.))
						Goal.Compare(Path, Lock, Target, Position ? A.Axes : 0, Rotation, false, T, Fps, I);

			if (!Rotation)
			{
				if (!Length) continue;
				FVector D(V);
				for (int J = 0; J < 3; ++J) if (!(A.Axes & (1 << J))) D[J] = 0.;
				const double Excess = (Distance ? V.X : D.Size()) - *Length;
				Reach.Add(Excess, Excess, Path, {}, T, Fps, I);
				continue;
			}
			const FQuat LocalRotation = (Ref.Anchor.GetRotation() * Target.GetRotation() *
			                             Selection.Anchor.GetRotation().Inverse()).GetNormalized();
			if (SameBone)
			{
				const double Angle = AngularSeparation(LocalRotation, FQuat::Identity);
				Self.Add(Angle, Angle, Path, {}, T, Fps, I);
			}
			if (!Direct) continue;
			FTransform Local = Node.Frame.ZeroLocal;
			Local.SetRotation(LocalRotation);
			FJointCoordinates Q;
			FPoseResidual Residual;
			FString Why;
			if (!ReadLocalPose(Node.Frame, Local, Q, Residual, Why))
			{
				++Unmapped;
				continue;
			}
			if (Node.Frame.Rotation == EJointRotation::Fixed || Node.Frame.Rotation == EJointRotation::Hinge)
				Chart.Add(Residual.RotationDegrees, Residual.RotationDegrees, Path, {}, T, Fps, I);
			const auto* Rules = Limits.Find(*Bone);
			if (!Rules) continue;
			for (const auto* Rule : *Rules)
			{
				const auto Field = P.Expressions[Rule->Measured].Scalar;
				if (Field.Component >= EJointComponent::Orientation) continue;
				if (!Focus.Component.IsNone() && ComponentName(Field.Component) != Focus.Component) continue;
				const double X = RuleCompiler::ReadScalar(Q, Field.Component);
				for (bool Lower : {true, false})
				{
					const int32 Id = Lower ? Rule->Lower : Rule->Upper;
					if (!P.Expressions.IsValidIndex(Id) || P.Expressions[Id].Op != ERuleOp::Constant) continue;
					const double Delta = Lower ? X - P.Expressions[Id].Number : P.Expressions[Id].Number - X;
					const auto Source = FString::Join(Rule->Source, TEXT(".")) + (Lower ? TEXT(".lower") : TEXT(".upper"));
					Nearest.Add(-FMath::Abs(Delta), Delta, Path, Source, T, Fps, I);
					if (Delta < 0.) Outside.Add(-Delta, -Delta, Path, Source, T, Fps, I);
				}
			}
		}
	}
	auto Report = MakeShared<FJsonObject>();
	Hard.Position.Write(*Report, TEXT("lock_pair_separation_cm"));
	Hard.Orientation.Write(*Report, TEXT("lock_pair_separation_deg"));
	Goal.Position.Write(*Report, TEXT("key_to_lock_cm"));
	Goal.Orientation.Write(*Report, TEXT("key_to_lock_deg"));
	if (Hard.AwaitEntry + Goal.AwaitEntry)
		Report->SetNumberField(TEXT("comparisons_pending_keep_entry"), Hard.AwaitEntry + Goal.AwaitEntry);
	Reach.Write(*Report, TEXT("requested_minus_unit_scale_chain_bound_cm"));
	Self.Write(*Report, TEXT("same_bone_orientation_error_deg"));
	Chart.Write(*Report, TEXT("fixed_or_hinge_reconstruction_deg"));
	Nearest.Write(*Report, TEXT("nearest_static_limit_signed_margin_deg"));
	Outside.Write(*Report, TEXT("largest_local_coordinate_excess_deg"));
	if (Unmapped) Report->SetNumberField(TEXT("unmapped_joint_keys"), Unmapped);
	if (Report->Values.IsEmpty()) return;
	Report->SetStringField(TEXT("scope"), TEXT("Timed keys only. Static limits use the direct parent chart. Chain bound assumes unit component scale. Separations precede solver tolerances."));
	Snapshot.Summary->SetObjectField(TEXT("draft_geometry"), Report);
}
} // namespace UE::UAI::BoneAuthoring::Diagnostics
