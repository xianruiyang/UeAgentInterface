#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentBoneWindowCurve.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneGoalSystem.h"
namespace UE::UAI::BoneAuthoring::Trajectory
{
namespace
{
FQuat Rotation(const FVector4d &V)
{
	return FQuat(V.X, V.Y, V.Z, V.W);
}
FVector4d Store(const FQuat &Q)
{
	return FVector4d(Q.X, Q.Y, Q.Z, Q.W);
}
} // namespace
int CoordinateAxis(EJointComponent C)
{
	return Solve::AxisOf(C);
}
FVector4d Encode(const FJointCoordinates &Q, EJointComponent C)
{
	return C == EJointComponent::Orientation ? Store(Q.Orientation)
	                                         : FVector4d(RuleCompiler::ReadScalar(Q, C), 0, 0, 0);
}
void Decode(const FVector4d &V, EJointComponent C, FJointCoordinates &Q)
{
	if (C == EJointComponent::Orientation)
		Q.Orientation = Rotation(V);
	else
		RuleCompiler::WriteScalar(Q, C, V.X);
}
FVector Difference(EJointComponent C, const FVector4d &To, const FVector4d &From)
{
	if (C == EJointComponent::Orientation)
	{
		auto Q = Rotation(To) * Rotation(From).Inverse();
		Q.Normalize();
		if (Q.W < 0.)
			Q = Q * -1.;
		return Q.ToRotationVector();
	}
	FVector D = FVector::ZeroVector;
	D[CoordinateAxis(C)] = C >= EJointComponent::ScaleX   ? FMath::Loge(To.X / From.X)
	                       : C >= EJointComponent::SlideX ? To.X - From.X
	                                                      : FMath::DegreesToRadians(To.X - From.X);
	return D;
}
FVector4d Advance(EJointComponent C, const FVector4d &From, FVector D)
{
	if (C == EJointComponent::Orientation)
		return Store((FQuat::MakeFromRotationVector(D) * Rotation(From)).GetNormalized());
	const double X = D[CoordinateAxis(C)];
	return FVector4d(C >= EJointComponent::ScaleX
	                     ? From.X * FMath::Exp(X)
	                     : From.X + (C >= EJointComponent::SlideX ? X : FMath::RadiansToDegrees(X)),
	                 0, 0, 0);
}
bool Midpoint(FRational A, FRational B, FRational &Out)
{
	FRational Sum;
	return A.Add(B, Sum) && Sum.Scale(1, 2, Out) && A < Out && Out < B;
}
} // namespace UE::UAI::BoneAuthoring::Trajectory
