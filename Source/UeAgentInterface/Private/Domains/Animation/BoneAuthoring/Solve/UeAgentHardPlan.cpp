#include "Domains/Animation/BoneAuthoring/Solve/UeAgentHardDomain.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationInput.h"

namespace UE::UAI::BoneAuthoring::Solve::Hard
{
void CheckFixedContacts(FPlan &Plan,const FFrame& Frame);
void CheckLockedChain(FPlan& Plan,const FFrame& Frame);
namespace
{
bool Invalid(AssetEdit::FIssue &I, const FSource &S, FString Why)
{
	I = {TEXT("animation_hard_input_invalid"), MoveTemp(Why), S};
	I.File = TEXT("animation.hjson");
	return false;
}
double ScalarTolerance(EJointComponent C)
{
	return C >= EJointComponent::ScaleX ? 1e-5 : 1e-3;
}
bool IsDerived(const FConstraintProgram &P, FRuleScalar S)
{
	return P.Derived.ContainsByPredicate([&](const auto &D) { return D.Target == S; });
}
bool WorldFrame(FGoalPose &P, int32 B, const FTransform &CW, const FTransform &Anchor, FTransform &Out,
                AssetEdit::FIssue &I)
{
	FTransform X;
	if (!P.Rules.ReadComponentTransform(B, X, I))
		return false;
	Out = Anchor * (X * CW);
	return true;
}
} // namespace
double FContact::SoftGain(double Seconds) const
{
	auto Ramp=[](double Time, double Duration) {
		if (Duration <= 0.) return 1.;
		const double T=FMath::Clamp(Time / Duration, 0., 1.);
		return T*T*(3.-2.*T);
	};
	return Strength * Ramp(Seconds-Window.Begin.AsDouble(), FadeInSeconds)
	                * Ramp(Window.End.AsDouble()-Seconds, FadeOutSeconds);
}
bool FContact::Read(Source::FSourceValidator &V, const DomainAdapters::Sequence::Animation::FNode &N,
                    const Source::FInputSelection &Sel, const Input::FTimeWindow &Owner, FContact &Out)
{
	FContact C;
	C.Source = N.Key;
	C.Bone = Sel.Bone;
	C.From = Sel.Anchor;
	C.Reference = Sel.Reference;
	if (!Sel.bContact || !V.Range(N.At(TEXT("range")), &Owner, C.Window))
		return false;
	const auto Lock = N.At(TEXT("lock")), Pos = Lock.At(TEXT("position")), Rot = Lock.At(TEXT("orientation")),
	           Offset = N.At(TEXT("offset"));
	const auto Mode = N.At(TEXT("mode"));
	if (Mode.Text())
	{
		const FString M = Mode.Value->AsString();
		if (M == TEXT("touch") || M == TEXT("patch")) C.Mode = EContactMode::Touch;
		else if (M == TEXT("slide")) C.Mode = EContactMode::Slide;
		else if (M == TEXT("roll")) C.Mode = EContactMode::Roll;
		else if (M == TEXT("avoid")) C.Mode = EContactMode::Avoid;
		else if (M == TEXT("release")) C.Mode = EContactMode::Release;
	}
	const auto ReadVector = [&](const TCHAR* Key, FVector& OutVector)
	{
		double X[3]; const auto Node = N.At(Key);
		return !Node.Value || (V.Values(Node, 3, X) && (OutVector = FVector(X[0], X[1], X[2]), true));
	};
	if (!ReadVector(TEXT("direction"), C.Direction) || !ReadVector(TEXT("velocity"), C.TangentialVelocity) ||
	    !ReadVector(TEXT("angular_velocity"), C.AngularVelocity) ||
	    !ReadVector(TEXT("release_velocity"), C.ReleaseVelocity))
		return false;
	C.HasReleaseVelocity = N.At(TEXT("release_velocity")).Value.IsValid();
	C.HasAngularVelocity = N.At(TEXT("angular_velocity")).Value.IsValid();
	if (auto Gap = N.At(TEXT("gap")); Gap.Value) C.GapCm = Gap.Value->AsNumber();
	if (auto Radius = N.At(TEXT("radius_cm")); Radius.Value) C.RadiusCm = Radius.Value->AsNumber();
	auto Scalar = [&](const TCHAR* Key, double& Value) {
		if (auto Field = N.At(Key); Field.Value) Value = Field.Value->AsNumber();
	};
	Scalar(TEXT("target_radius_cm"), C.TargetRadiusCm);
	Scalar(TEXT("strength"), C.Strength);
	Scalar(TEXT("grip"), C.Grip);
	Scalar(TEXT("fade_in_s"), C.FadeInSeconds);
	Scalar(TEXT("fade_out_s"), C.FadeOutSeconds);
	if (Pos.Value && !V.Axes(Pos, C.Axes))
		return false;
	C.Orientation = Rot.Value && Rot.Value->AsBool();
	C.ExplicitLock = C.Axes != 0 || C.Orientation;
	C.Impact = N.At(TEXT("arrival")).Named({TEXT("impact")});
	C.Keep = Offset.Named({TEXT("keep")});
	if (Offset.Value && !C.Keep && !V.Frame(Offset, C.Offset))
		return false;
	if (!C.ExplicitLock && C.Mode == EContactMode::Fixed)
		return V.Fail(Lock, TEXT("Select at least one contact axis."));
	Out = MoveTemp(C);
	return true;
}
bool FPlan::Compile(const FConstraintProgram &P, const FFrame &F, FGoalPose &Entry, TArray<FGoal> Other, FPlan &Out,
                    AssetEdit::FIssue &I)
{
	FPlan H;
	H.Program = &P;
	H.At = F.At;
	H.Left = F.Left;
	H.ComponentWorld = F.ComponentWorld;
	H.StopRequested = F.StopRequested;
	H.RequiredCalibration = F.RequiredCalibration;
	if (&Entry.Program != &P || !F.ComponentWorld.IsValid())
		return Invalid(I, {}, TEXT("Use the actual entry and component transform of this program."));
	auto Scope = F.Influence;
	const auto &Tree = P.Skeleton;
	auto Enabled = [&](int32 G) { return G == INDEX_NONE || Scope.ActiveRuleGroups.Contains(G); };
	TMap<FRuleScalar, int32> FixedByField;
	auto AddFixed = [&](const FFixed &V) {
		if (!Tree.Bones.IsValidIndex(V.Field.Bone) || !Tree.Bones[V.Field.Bone].Frame.IsOpen(V.Field.Component))
			return Invalid(I, V.Source, TEXT("Unknown or closed fixed coordinate."));
		const bool Quat = V.Field.Component == EJointComponent::Orientation;
		const double X = Quat ? 0. : RuleCompiler::ReadScalar(V.Value, V.Field.Component);
		if (Quat ? V.Value.Orientation.ContainsNaN() || !V.Value.Orientation.IsNormalized()
		         : !FMath::IsFinite(X) || (V.Field.Component >= EJointComponent::ScaleX && X <= 0.))
			return Invalid(I, V.Source, TEXT("Invalid fixed coordinate value."));
		if (const int32 *Previous = FixedByField.Find(V.Field))
		{
			const auto &A = H.Fixed[*Previous];
			const double Delta = Quat
			                         ? FMath::RadiansToDegrees(A.Value.Orientation.AngularDistance(V.Value.Orientation))
			                         : FMath::Abs(RuleCompiler::ReadScalar(A.Value, V.Field.Component) - X);
			if (Delta > 2. * (Quat ? AngularContactToleranceDegrees : ScalarTolerance(V.Field.Component)))
				H.Proofs.Add({V.Source, A.Source,
				              FString::Printf(TEXT("Two fixed values differ by %.9g %s."), Delta,
				                              Quat ? TEXT("degrees") : ComponentUnit(V.Field.Component))});
		}
		else
			FixedByField.Add(V.Field, H.Fixed.Num());
		H.Fixed.Add(V);
		if (!IsDerived(P, V.Field))
			Scope.Fixed.Add(V.Field);
		else
			Scope.MovingBones.AddUnique(V.Field.Bone);
		return true;
	};
	for (const auto &V : F.Fixed)
		if (!AddFixed(V))
			return false;
	for (const auto &Pair : F.Signals)
	{
		int32 Id = P.SignalNames.Find(Pair.Key);
		if (Id == INDEX_NONE || !FMath::IsFinite(Pair.Value) || Pair.Value < 0 || Pair.Value > 1.)
			return Invalid(I, {TEXT("limit_signals"), Pair.Key.ToString()}, TEXT("Expected a known signal in [0,1]."));
		H.Signals.Add(Id, Pair.Value);
	}
	const auto *Instant = F.Snapshot ? F.Snapshot->Times.Find(F.At) : nullptr;
	const auto *Binding = F.Snapshot ? F.Snapshot->Bindings.Find(F.Snapshot->Owner) : nullptr;
	const auto *Native = Instant && F.Snapshot ? Instant->Poses.Find(F.Snapshot->Owner) : nullptr;
	if (F.Snapshot)
	{
		TMap<int32, FJointCoordinates> NativeAt;
		for (const auto &K : F.Snapshot->Retained)
			if ((F.Left ? K.Window.ContainsLeftLimit(F.At) : K.Window.Contains(F.At)) ||
			    (F.IncludeRetainedStartsInPose && K.Window.Begin == F.At &&
			     !F.Snapshot->Retains(K.Bone, K.Component, F.At, true)))
			{
				FFixed Lock;
				Lock.Source = {TEXT("bone_animation"), F.Snapshot->Owner,      TEXT("bones"),
				               K.Bone.ToString(),      K.Component.ToString(), TEXT("keep_native")};
				const int32 *B = Tree.IndexByName.Find(K.Bone);
				const int32 *J = Binding ? Binding->Skeleton.IndexByName.Find(K.Bone) : nullptr;
				if (!B || !J || !Native || !Native->NativeLocal.IsValidIndex(*J))
				{
					H.Missing.Add(
					    {Lock.Source, {}, TEXT("The required native coordinate was not captured at this time.")});
					continue;
				}
				auto *Value = NativeAt.Find(*B);
				if (!Value)
				{
					FPoseResidual R;
					FJointCoordinates Q;
					FString Why;
					if (!ReadLocalPose(Tree.Bones[*B].Frame, Native->NativeLocal[*J], Q, R, Why,
					                   &Entry.Rules.GetPose()[*B]))
					{
						H.Missing.Add({Lock.Source, {}, Why});
						continue;
					}
					Value = &NativeAt.Add(*B, Q);
				}
				Lock.Value = *Value;
				Lock.Field.Bone = *B;
				Lock.Field.Component = EJointComponent::Count;
				for (int C = 0; C < int(EJointComponent::Count); ++C)
					if (ComponentName(EJointComponent(C)) == K.Component)
					{
						Lock.Field.Component = EJointComponent(C);
						break;
					}
				if (Lock.Field.Component == EJointComponent::Count || !AddFixed(Lock))
					return false;
			}
	}
	for (int J = 0; J < P.Rules.Num(); ++J)
	{
		const auto &R = P.Rules[J];
		if (!Enabled(R.Group))
			continue;
		H.Rules.Add(J);
		Scope.ChangedRules.AddUnique(J);
		if (R.Measured == INDEX_NONE || R.Lower == INDEX_NONE || R.Upper == INDEX_NONE)
			continue;
		const auto &M = P.Expressions[R.Measured];
		const auto &L = P.Expressions[R.Lower];
		const auto &U = P.Expressions[R.Upper];
		if (M.Op == ERuleOp::Scalar && L.Op == ERuleOp::Constant && U.Op == ERuleOp::Constant && L.Number == U.Number &&
		    !IsDerived(P, M.Scalar))
		{
			FFixed V;
			V.Field = M.Scalar;
			V.Source = R.Source;
			RuleCompiler::WriteScalar(V.Value, V.Field.Component, L.Number);
			if (!AddFixed(V))
				return false;
		}
	}
	if (!Entry.Rules.EvaluateKnown(I))
		return false;
	TArray<FGoal> Goals;
	auto AddContact = [&](const FGoal &Base, uint8 Axes, bool Rot, const FTransform &Ref, const FTransform &Offset,
	                      FContactRow Meta) {
		auto Row = [&](EGoalChannel Ch, uint8 Mask) {
			auto G = Base;
			G.Axes = Mask;
			G.Channel = Ch;
			G.Weight = 1.;
			Goals.Add(G);
			H.ContactRows.Add(Meta);
			FGoalSample Sample;
			Sample.FrozenReferenceWorld = Ref;
			const auto Q = Offset.GetRotation();
			Sample.Expected.Value = Ch == EGoalChannel::Orientation ? FVector4d(Q.X, Q.Y, Q.Z, Q.W)
			                                                        : FVector4d(Offset.GetTranslation(), 0.);
			// Soft surface speeds are relative differences between two sites.
			H.Samples.Add(Sample);
		};
		if (Axes)
			Row(EGoalChannel::Position, Axes);
		if (Rot)
			Row(EGoalChannel::Orientation, 7);
	};
	for (int J = 0; J < F.Contacts.Num(); ++J)
	{
		const auto &C = F.Contacts[J];
		if (!(F.Left ? C.Window.ContainsLeftLimit(F.At) : C.Window.Contains(F.At)))
			continue;
		if (!C.ExplicitLock && C.Mode == EContactMode::Release && !C.HasReleaseVelocity && !C.HasAngularVelocity)
			continue;
		const auto *B = Tree.IndexByName.Find(C.Bone);
		if (!B)
			return Invalid(I, C.Source, TEXT("Contact source bone is outside the compiled skeleton."));
		FGoal G;
		G.Bone = *B;
		G.Anchor = C.From;
		G.Source = C.Source;
		FTransform Ref = FTransform::Identity;
		if (C.Reference.Kind == Input::EReferenceKind::SameTreeBone)
		{
			const auto *R = Tree.IndexByName.Find(C.Reference.Bone);
			if (!R)
				return Invalid(I, C.Source, TEXT("Unknown same-tree contact reference."));
			G.ReferenceBone = *R;
			G.ReferenceAnchor = C.Reference.Anchor;
		}

		else if (C.Reference.Kind == Input::EReferenceKind::SequenceWorld)
			Ref = C.Reference.Anchor;
		else if (C.Reference.Kind == Input::EReferenceKind::Component)
			Ref = C.Reference.Anchor * F.ComponentWorld;
		else if (const auto *Confirmed = F.ConfirmedReferences.Find(J))
			Ref = *Confirmed;
		else if (F.EditedExternalBindings.Contains(C.Reference.Binding))
		{
			H.Missing.Add(
			    {C.Source,
			     {TEXT("bone_animation"), C.Reference.Binding},
			     FString::Printf(TEXT("Contact needs the accepted external frame for %s at %lld/%lld seconds."),
			                     *C.Reference.Binding, F.At.Numerator, F.At.Denominator)});
			continue;
		}
		else if (!Instant || !F.Snapshot->ReferenceWorld(C.Reference, *Instant, {}, Ref))
		{
			H.Missing.Add({C.Source, {}, TEXT("No sampled or previously confirmed external reference at this time.")});
			continue;
		}
		FTransform Offset = C.Offset;
		if (C.Keep)
		{
			if (C.AcceptedEntryOffset)
				Offset = *C.AcceptedEntryOffset;
			else if (F.At == C.Window.Begin && !F.Left)
			{
				FTransform BWorld;
				if (!WorldFrame(Entry, *B, F.ComponentWorld, C.From, BWorld, I))
					return false;
				if (G.ReferenceBone != INDEX_NONE &&
				    !WorldFrame(Entry, G.ReferenceBone, F.ComponentWorld, G.ReferenceAnchor, Ref, I))
					return false;
				const auto R = Ref.GetRotation();
				Offset = FTransform((R.Inverse() * BWorld.GetRotation()).GetNormalized(),
				                    R.UnrotateVector(BWorld.GetTranslation() - Ref.GetTranslation()));
				H.CapturedKeep.Add(J, Offset);
			}
			else
			{
				H.Missing.Add({C.Source, {}, TEXT("Keep offset requires its shared accepted entry pose.")});
				continue;
			}
		}
		if (!Ref.IsValid() || !Offset.IsValid())
			return Invalid(I, C.Source, TEXT("Invalid contact reference or offset."));
		if (C.Axes || C.Orientation)
			AddContact(G, C.Axes, C.Orientation, Ref, Offset, {J, INDEX_NONE, C.Impact});
		if (C.Mode != EContactMode::Fixed &&
		    (C.Mode != EContactMode::Release || C.HasReleaseVelocity || C.HasAngularVelocity))
		{
			// A marker can have an explicit lock on one axis and independent soft
			// motion on the remaining axes. Never promote the latter to an equality.
			if (C.Material && !C.Material->Terms.IsEmpty())
			{
				const auto& Terms = C.Material->Terms;
				H.HasMaterialBlend |= Terms.Num() > 1;
				if (C.Material->Footprint) H.Footprints.Emplace(Goals.Num(),C.Material);
				for (int32 K = 0; K < Terms.Num(); ++K)
				{
					const auto* Bone = Tree.IndexByName.Find(Terms[K].Bone);
					if (!Bone)
						return Invalid(I, C.Source, TEXT("Material point has a skin influence outside the bound skeleton."));
					G.Bone = *Bone;
					G.Anchor = FTransform(Terms[K].Local);
					AddContact(G, 7, false, Ref, Offset,
					           {J, INDEX_NONE, false, true, Terms[K].Coefficient, K == 0 ? Terms.Num() : 0});
				}
				continue;
			}
			const bool Spin = C.HasAngularVelocity || (C.Mode == EContactMode::Roll && C.RadiusCm > 0.);
			AddContact(G, 7, Spin, Ref, Offset, {J, INDEX_NONE, false, true});
		}
	}
	TMap<int32, FTransform> References;
	auto RefBone = [&](auto &&Self, int32 B) -> FTransform {
		if (auto *T = References.Find(B))
			return *T;
		const auto &Bone = Tree.Bones[B];
		FTransform T = Bone.Frame.ReferenceLocal;
		if (Bone.Parent != INDEX_NONE)
			T = T * Self(Self, Bone.Parent);
		References.Add(B, T);
		return T;
	};
	for (int J = 0; J < P.Geometry.Num(); ++J)
	{
		const auto &R = P.Geometry[J];
		if (R.Kind != EGeometryRule::SupportAnchor || !Enabled(R.Group))
			continue;
		const auto &Chain = P.Geometry[R.Support];
		FGoal G;
		G.Bone = Chain.Bones[2];
		G.Source = R.Source;
		const auto Ref = R.bReferenceAnchor ? RefBone(RefBone, G.Bone) * F.ComponentWorld
		                 : R.bWorldAnchor   ? R.Anchor
		                                    : R.Anchor * F.ComponentWorld;
		AddContact(G, 7, true, Ref, FTransform::Identity, {INDEX_NONE, J, false});
	}
	Goals.Append(MoveTemp(Other));
	if (!FInfluenceGraph::Compile(P, MoveTemp(Goals), Scope, H.Graph, I))
		return false;
	// Expression operands precede their consumers; moving derived coordinates already carry their independent sources.
	H.MovableExpression.Init(false, P.Expressions.Num());
	for (int J = 0; J < P.Expressions.Num(); ++J)
	{
		const auto &X = P.Expressions[J];
		bool Moves = false;
		if (X.Op == ERuleOp::Scalar)
		{
			if (const auto *Vars = H.Graph.CoordinateVariables.Find(X.Scalar))
				Moves = !Vars->IsEmpty();
		}
		if (X.Op == ERuleOp::Direction)
		{
			for (int B : {X.From, X.To, X.Space})
				if (B != INDEX_NONE && !H.Graph.BoneVariables[B].IsEmpty())
					Moves = true;
		}
		for (int Operand : X.Args)
			Moves |= H.MovableExpression[Operand];
		H.MovableExpression[J] = Moves;
	}
	for (int J = 0; J < H.Graph.Goals.Num(); ++J)
	{
		if (H.ContactRows.IsValidIndex(J) && H.ContactRows[J].Soft) continue;
		const auto &Goal = H.Graph.Goals[J];
		if (Goal.Channel != EGoalChannel::Position || Goal.Axes != 7 || Goal.ReferenceBone != INDEX_NONE ||
		    !Goal.Anchor.GetTranslation().IsZero())
			continue;
		const int Knee = Tree.Bones[Goal.Bone].Parent;
		if (Knee == INDEX_NONE || Tree.Bones[Knee].Parent == INDEX_NONE)
			continue;
		bool Rigid = true;
		for (int B = Goal.Bone; Rigid && B != INDEX_NONE; B = Tree.Bones[B].Parent)
			for (int C = int(EJointComponent::SlideX); C < int(EJointComponent::Count); ++C)
				if (const auto *Vars = H.Graph.CoordinateVariables.Find({B, EJointComponent(C)});
				    Vars && !Vars->IsEmpty())
				{
					Rigid = false;
					break;
				}
		if (Rigid)
			H.FixedReachGoals.FindOrAdd(Goal.Bone).Add(J);
	}
	CheckFixedContacts(H,F);
	CheckLockedChain(H,F);
	for (auto S : H.RequiredCalibration)
		if (!Tree.Bones.IsValidIndex(S.Bone) || S.Component == EJointComponent::Count)
			return Invalid(I, {}, TEXT("Unknown calibration coordinate."));
	Out = MoveTemp(H);
	return true;
}
bool FPlan::SetFixed(FGoalPose &Pose, AssetEdit::FIssue &I) const
{
	if (Program != &Pose.Program)
		return Invalid(I, {}, TEXT("Candidate belongs to another program."));
	for (const auto &F : Fixed)
	{
		if (IsDerived(*Program, F.Field))
			continue;
		auto Q = Pose.Rules.GetPose()[F.Field.Bone];
		if (F.Field.Component == EJointComponent::Orientation)
			Q.Orientation = F.Value.Orientation;
		else
			RuleCompiler::WriteScalar(Q, F.Field.Component, RuleCompiler::ReadScalar(F.Value, F.Field.Component));
		Pose.Rules.SetPose(F.Field.Bone, Q);
	}
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Solve::Hard
