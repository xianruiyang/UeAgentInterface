#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneTargetInputs.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneGoalRelation.h"

namespace UE::UAI::BoneAuthoring::Trajectory
{
namespace
{
bool Fail(AssetEdit::FIssue &I, TArray<FString> Key, FString Error)
{
	I = {TEXT("animation_goal_input_invalid"), MoveTemp(Error), MoveTemp(Key)};
	I.File = TEXT("animation.hjson");
	return false;
}
} // namespace
bool FNativeLayout::Bind(const FConstraintProgram &P, const Input::FFrozenBinding &In, AssetEdit::FIssue &Issue)
{
	FNativeLayout Result;
	Result.Program = &P;
	Result.Binding = &In;
	Result.ToProgram.Reserve(In.Skeleton.Bones.Num());
	for (const auto &B : In.Skeleton.Bones)
	{
		const auto *Index = P.Skeleton.IndexByName.Find(B.Frame.Name);
		if (!Index)
			return Fail(Issue, {TEXT("bones"), B.Frame.Name.ToString()},
			            TEXT("Frozen bone is absent from the constraint tree."));
		const auto &Other = P.Skeleton.Bones[*Index];
		const auto &A = B.Frame;
		const auto &F = Other.Frame;
		const int32 Parent = B.Parent == INDEX_NONE ? INDEX_NONE : Result.ToProgram[B.Parent];
		if (Parent != Other.Parent || B.MeshIndex != Other.MeshIndex || B.SkeletonIndex != Other.SkeletonIndex ||
		    !A.ReferenceLocal.Equals(F.ReferenceLocal, 1.e-6) || !A.ZeroLocal.Equals(F.ZeroLocal, 1.e-6) ||
		    !A.Basis.Equals(F.Basis, 1.e-6) || A.Rotation != F.Rotation || A.SlideAxes != F.SlideAxes ||
		    A.ScaleAxes != F.ScaleAxes)
			return Fail(Issue, {TEXT("bones"), A.Name.ToString()},
			            TEXT("Native reference, parent, mesh or joint coordinates changed. Recompile the snapshot and "
			                 "constraint program together."));
		Result.ToProgram.Add(*Index);
	}
	*this = MoveTemp(Result);
	return true;
}
bool FNativeLayout::Read(const Input::FFrozenPose &S, Solve::FGoalPose &Pose, TArray<FNativeRemainder> &Remainders,
                         AssetEdit::FIssue &Issue) const
{
	if (Program != &Pose.Program || S.NativeLocal.Num() != ToProgram.Num())
		return Fail(Issue, {}, TEXT("The frozen native layout and candidate differ."));
	TArray<FJointCoordinates> Values;
	Values.SetNum(ToProgram.Num());
	TArray<FNativeRemainder> Diffs;
	for (int32 I = 0; I < ToProgram.Num(); ++I)
	{
		const int32 B = ToProgram[I];
		const auto &F = Program->Skeleton.Bones[B].Frame;
		FPoseResidual R;
		FString Why;
		if (!ReadLocalPose(F, S.NativeLocal[I], Values[I], R, Why, &Pose.Rules.GetPose()[B]))
			return Fail(Issue, {TEXT("bones"), F.Name.ToString()}, MoveTemp(Why));
		if (R.TranslationCm.GetAbsMax() > 1e-7 || R.RotationDegrees > 1e-6 ||
		    !R.ScaleRatio.Equals(FVector::OneVector, 1e-7))
			Diffs.Add({B, R});
	}
	for (int32 I = 0; I < ToProgram.Num(); ++I)
		Pose.Rules.SetPose(ToProgram[I], Values[I]);
	Remainders = MoveTemp(Diffs);
	return true;
}
bool FTargetTrack::Bind(const FNativeLayout &N, const Input::FInputSnapshot &S, const FTransform &Anchor,
                        const Input::FReference &Ref, const Input::FGoalSpec &Spec, const Models::FCandidate &P, const Models::FCandidate &T,
                        double Weight, AssetEdit::FIssue &I)
{
	auto Bad = [&](FString Why) { return Fail(I, P.Use.Source, MoveTemp(Why)); };
	const auto *Owner = S.Bindings.Find(S.Owner);
	if (!N.Program || !Owner || N.Binding != Owner || !N.Binding->Id.IsValid() || P.Binding != N.Binding->Id ||
	    P.Mesh != N.Binding->Mesh || P.Clock.Tick != S.Clock.Tick || P.Clock.Display != S.Clock.Display ||
	    P.Use.Role != TEXT("path") || T.Use.Role != TEXT("timing") || !P.PathIdentity.IsValid() ||
	    P.PathIdentity != T.PathIdentity || !FMath::IsFinite(Weight) || Weight < 0.)
		return Bad(TEXT("Expected validated channel curves from the same frozen native binding and clock."));
	const auto *Bone = N.Program->Skeleton.IndexByName.Find(P.Use.Bone);
	if (!Bone || !Owner->Skeleton.IndexByName.Contains(P.Use.Bone))
		return Bad(TEXT("Target bone is outside the frozen native selection."));
	FTargetTrack Track;
	Track.Path = &P;
	Track.Timing = &T;
	Track.Snapshot = &S;
	Track.Reference = Ref;
	auto &G = Track.Goal;
	G.Bone = *Bone;
	G.Anchor = Anchor;
	G.Axes = Input::Relation::Axes(Spec.Mode,P.Axes);
	G.Source = P.Use.Source;
	G.Weight = Weight;
	G.Spec = Spec;
	G.Channel = P.Use.Channel == TEXT("position")      ? Solve::EGoalChannel::Position
	            : P.Use.Channel == TEXT("orientation") ? Solve::EGoalChannel::Orientation
	                                                   : Solve::EGoalChannel::Scale;
	if (Ref.Kind == Input::EReferenceKind::SameTreeBone)
	{
		const auto *Index = N.Program->Skeleton.IndexByName.Find(Ref.Bone);
		if (!Index || !Owner->Skeleton.IndexByName.Contains(Ref.Bone) ||
		    (!Ref.Binding.IsEmpty() && Ref.Binding != S.Owner))
			return Bad(TEXT("Same-tree reference must be selected on the target binding."));
		G.ReferenceBone = *Index;
		G.ReferenceAnchor = Ref.Anchor;
	}
	*this = MoveTemp(Track);
	return true;
}
Motion::ETargetState FTargetTrack::Sample(Input::FRational At, bool Left, Solve::FGoalSample &Out,
                                          AssetEdit::FIssue &Issue) const
{
	using Motion::ETargetState;
	if (!Path || !Timing || !Snapshot)
	{
		Fail(Issue, Goal.Source, TEXT("Select a bound target track."));
		return ETargetState::Invalid;
	}
	Solve::FGoalSample S;
	const auto State = Motion::SampleTarget(*Path, *Timing, At, Left, S.Expected);
	if (State == ETargetState::Invalid)
	{
		Fail(Issue, Goal.Source, TEXT("Curves do not describe the same source, clock and interval."));
		return State;
	}
	if (State == ETargetState::Inactive)
		return State;
	if (Goal.IsDirection())
	{
		// The authored curve lives in R^3. Differentiate its unit projection
		// so the boundary rate cannot contain fictitious radial motion.
		auto& E = S.Expected;
		const FVector D(E.Value);
		const double Length = D.Size();
		if (Length * Length > UE_SMALL_NUMBER)
		{
			const FVector U = D / Length;
			const double Radial = U.Dot(E.Velocity);
			E.Velocity = (E.Velocity - U * Radial) / Length;
			E.Acceleration = (E.Acceleration - U * U.Dot(E.Acceleration) - 2. * Radial * E.Velocity) / Length
			                 - U * E.Velocity.SizeSquared();
			E.Value = FVector4d(U, 0.);
		}
	}
	if (Goal.ReferenceBone == INDEX_NONE)
	{
		if (Reference.Kind == Input::EReferenceKind::SequenceWorld)
			S.FrozenReferenceWorld = Reference.Anchor;
		else
		{
			const auto *Instant = Snapshot->Times.Find(At);
			if (!Instant || !Snapshot->ReferenceWorld(Reference, *Instant, {}, S.FrozenReferenceWorld))
			{
				Fail(Issue, Goal.Source, TEXT("No frozen external or component reference at this exact time."));
				return ETargetState::Invalid;
			}
		}
	}
	Out = MoveTemp(S);
	return ETargetState::Active;
}
} // namespace UE::UAI::BoneAuthoring::Trajectory
