#include "Domains/Animation/BoneAuthoring/Motion/UeAgentActiveMotion.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneModelData.h"

namespace UE::UAI::BoneAuthoring::Motion
{
namespace
{
FVector Select(FVector V, uint8 Axes)
{
	for (int32 I = 0; I < 3; ++I)
		if (!(Axes & (1 << I)))
			V[I] = 0;
	return V;
}
} // namespace
static FVector ProjectDerivative(const FVector2D& F, const FVector& P, const FVector& V)
{
	return FVector(F.X * (V.Y - V.X * P.Y / P.X), F.Y * (V.Z - V.X * P.Z / P.X), 0.) / P.X;
}
FVector RelativeRate(const FEntryState &E, const Models::FUse &U, uint8 Axes)
{
	const auto &A = E.Anchor;
	const auto &R = E.NextReference;
	if (Models::Data::Scale(U))
		return Select(A.LogScalePerS - R.LogScalePerS, Axes);
	const auto Q = R.World.GetRotation();
	if (Models::Data::Rotation(U))
		return Q.UnrotateVector(A.AngularRadS - R.AngularRadS) * (180. / UE_PI);
	if (E.DirectionAxis)
	{
		const FVector Axis = A.World.GetRotation().RotateVector(*E.DirectionAxis);
		return Select(Q.UnrotateVector((A.AngularRadS - R.AngularRadS).Cross(Axis)), Axes);
	}
	const FVector Arm = A.World.GetTranslation() - R.World.GetTranslation();
	const FVector V = Q.UnrotateVector(A.LinearCmS - R.LinearCmS - R.AngularRadS.Cross(Arm));
	if (!E.Projection) return Select(V, Axes);
	const FVector P = Q.UnrotateVector(Arm);
	return P.X > UE_SMALL_NUMBER ? Select(ProjectDerivative(*E.Projection, P, V), Axes) : FVector::ZeroVector;
}
TOptional<FVector> RelativeAcceleration(const FEntryState &E, const Models::FUse &U, uint8 Axes)
{
	const auto &A = E.Anchor;
	const auto &R = E.NextReference;
	const auto Q = R.World.GetRotation();
	if (Models::Data::Scale(U))
	{
		if (!A.LogScalePerS2 || !R.LogScalePerS2)
			return {};
		return Select(*A.LogScalePerS2 - *R.LogScalePerS2, Axes);
	}
	if (!R.AngularRadS2)
		return {};
	if (Models::Data::Rotation(U))
	{
		if (!A.AngularRadS2)
			return {};
		return Q.UnrotateVector(*A.AngularRadS2 - *R.AngularRadS2 -
		                        R.AngularRadS.Cross(A.AngularRadS - R.AngularRadS)) *
		       (180. / UE_PI);
	}
	if (E.DirectionAxis)
	{
		if (!A.AngularRadS2) return {};
		const FVector Axis = A.World.GetRotation().RotateVector(*E.DirectionAxis);
		const FVector W = A.AngularRadS - R.AngularRadS;
		const FVector Alpha = *A.AngularRadS2 - *R.AngularRadS2 - R.AngularRadS.Cross(W);
		return Select(Q.UnrotateVector(Alpha.Cross(Axis) + W.Cross(W.Cross(Axis))), Axes);
	}
	if (!A.LinearCmS2 || !R.LinearCmS2)
		return {};
	const FVector Arm = A.World.GetTranslation() - R.World.GetTranslation();
	const FVector RelativeWorld = A.LinearCmS - R.LinearCmS - R.AngularRadS.Cross(Arm);
	const FVector Acc = Q.UnrotateVector(*A.LinearCmS2 - *R.LinearCmS2 - R.AngularRadS2->Cross(Arm) -
	                                     R.AngularRadS.Cross(R.AngularRadS.Cross(Arm)) -
	                                     2. * R.AngularRadS.Cross(RelativeWorld));
	if (!E.Projection) return Select(Acc, Axes);
	const FVector P = Q.UnrotateVector(Arm);
	if (P.X <= UE_SMALL_NUMBER) return {};
	const FVector V = Q.UnrotateVector(RelativeWorld);
	return Select(ProjectDerivative(*E.Projection, P, Acc) -
	              2. * (V.X / P.X) * ProjectDerivative(*E.Projection, P, V), Axes);
}
bool SameTarget(const Models::FCandidate &P, const Models::FCandidate &T)
{
	return !(P.Use.Role != TEXT("path") || T.Use.Role != TEXT("timing") || P.Binding != T.Binding ||
	    P.Sequence != T.Sequence || P.Clock.Tick != T.Clock.Tick || P.Clock.Display != T.Clock.Display ||
	    P.Use.Bone != T.Use.Bone || P.Use.Channel != T.Use.Channel || P.PathIdentity != T.PathIdentity ||
	    P.Axes != T.Axes || P.Use.Source != T.Use.Source || P.Use.Range.Begin != T.Use.Range.Begin ||
	    P.Use.Range.End != T.Use.Range.End);
}
ETargetState SampleTarget(const Models::FCandidate &P, const Models::FCandidate &T, Input::FRational At, bool Left,
                          Models::FSample &Out)
{
	if (!SameTarget(P,T))
		return ETargetState::Invalid;
	if (!(Left ? P.Use.Range.ContainsLeftLimit(At) : P.Use.Range.Contains(At)))
		return ETargetState::Inactive;
	Models::FSample S, G;
	if (!T.SampleTime(At, Left, S) || !P.SamplePath(S.Value.X, Left, G))
		return ETargetState::Invalid;
	Out.Value = G.Value;
	Out.Velocity = G.Velocity * S.Velocity.X;
	Out.Acceleration = G.Acceleration * (S.Velocity.X * S.Velocity.X) + G.Velocity * S.Acceleration.X;
	return ETargetState::Active;
}
} // namespace UE::UAI::BoneAuthoring::Motion
