#include "Domains/Animation/BoneAuthoring/Pose/UeAgentJointPose.h"

namespace UE::UAI::BoneAuthoring
{
namespace
{
constexpr double QuatNormTolerance = 1.e-4;
constexpr double CutTolerance = 1.e-10;
bool UnitQuaternion(const FQuat& Q) { return !Q.ContainsNaN() && FMath::Abs(Q.Size() - 1.) <= QuatNormTolerance; }
bool PositiveScale(const FVector& S) { return !S.ContainsNaN() && S.GetMin() > 0.; }
FQuat Canonical(FQuat Q, const FQuat* Previous = nullptr)
{
	const bool Flip = Previous ? (Q | *Previous) < 0. :
		Q.W < 0. || (Q.W == 0. && (Q.X < 0. || (Q.X == 0. && (Q.Y < 0. || (Q.Y == 0. && Q.Z < 0.)))));
	if (Flip) Q *= -1.;
	return Q;
}
double PrincipalAngle(const FQuat& Q)
{
	const FVector Y = Q.RotateVector(FVector::YAxisVector);
	double Degrees = FMath::RadiansToDegrees(FMath::Atan2(Y.Z, Y.Y));
	return Degrees >= 180. ? Degrees - 360. : Degrees;
}
bool Invalid(const FJointFrame& F, FString& Out, const TCHAR* Message)
{
	Out = FString::Printf(TEXT("%s: %s"), *F.Name.ToString(), Message);
	return false;
}
FVector LogDegrees(const FQuat& Q)
{
	const FVector Axis(Q.X, Q.Y, Q.Z);
	const double Length = Axis.Length();
	return Length == 0. ? FVector::ZeroVector : Axis * (FMath::RadiansToDegrees(2. * FMath::Atan2(Length, Q.W)) / Length);
}
FQuat ExpDegrees(const FVector& Rotation)
{
	return FQuat::MakeFromRotationVector(Rotation * (UE_DOUBLE_PI / 180.));
}
}

FName ComponentName(EJointComponent C)
{
	static const FName Names[] = {TEXT("angle"), TEXT("twist"), TEXT("swing_y"), TEXT("swing_z"), TEXT("rot_x"),
		TEXT("rot_y"), TEXT("rot_z"), TEXT("orientation"), TEXT("slide_x"), TEXT("slide_y"), TEXT("slide_z"),
		TEXT("scale_x"), TEXT("scale_y"), TEXT("scale_z")};
	static_assert(UE_ARRAY_COUNT(Names) == int(EJointComponent::Count));
	return Names[int(C)];
}

const TCHAR* ComponentUnit(EJointComponent C)
{
	if (C < EJointComponent::Orientation) return TEXT("deg");
	if (C == EJointComponent::Orientation) return TEXT("quaternion_xyzw");
	return C < EJointComponent::ScaleX ? TEXT("cm") : TEXT("ratio");
}

bool FJointFrame::IsWithinAngularChart(const FVector& CoordinatesDegrees) const
{
	if (Rotation == EJointRotation::Ball)
		return FVector(0., CoordinatesDegrees.Y, CoordinatesDegrees.Z).Length() < 180.;
	return Rotation != EJointRotation::RotationVector || CoordinatesDegrees.Length() < 180.;
}

bool FJointFrame::IsOpen(EJointComponent C) const
{
	if (C == EJointComponent::Angle) return Rotation == EJointRotation::Hinge;
	if (C <= EJointComponent::SwingZ) return Rotation == EJointRotation::Ball;
	if (C <= EJointComponent::RotZ) return Rotation == EJointRotation::RotationVector;
	if (C == EJointComponent::Orientation) return Rotation == EJointRotation::Orientation;
	if (C <= EJointComponent::SlideZ) return (SlideAxes & (1 << (int(C) - int(EJointComponent::SlideX)))) != 0;
	return C < EJointComponent::Count && (ScaleAxes & (1 << (int(C) - int(EJointComponent::ScaleX)))) != 0;
}

bool BuildLocalPose(const FJointFrame& Frame, const FJointCoordinates& C, FTransform& Local, FString& Error)
{
	if (!Frame.bHasReference) return Invalid(Frame, Error, TEXT("The mesh reference is unavailable for this moving bone."));
	if (C.Rotation.ContainsNaN() || C.Slide.ContainsNaN() || !PositiveScale(C.Scale) || !UnitQuaternion(C.Orientation))
		return Invalid(Frame, Error, TEXT("Pose needs finite coordinates, positive scale and a unit orientation."));
	for (int32 Axis = 0; Axis < 3; ++Axis)
	{
		if ((!(Frame.SlideAxes & (1 << Axis)) && C.Slide[Axis] != 0.) ||
			(!(Frame.ScaleAxes & (1 << Axis)) && C.Scale[Axis] != 1.))
			return Invalid(Frame, Error, TEXT("A closed translation or scale axis has an authored displacement."));
	}
	const auto Mode = Frame.Rotation;
	if (Mode != EJointRotation::Orientation && !C.Orientation.Equals(FQuat::Identity, CutTolerance))
		return Invalid(Frame, Error, TEXT("This representation does not take a quaternion coordinate."));
	if ((Mode == EJointRotation::Fixed || Mode == EJointRotation::Orientation) && !C.Rotation.IsZero())
		return Invalid(Frame, Error, TEXT("This representation has no scalar rotation components."));
	FQuat Joint = FQuat::Identity;
	switch (Mode)
	{
	case EJointRotation::Fixed: break;
	case EJointRotation::Hinge:
		if (C.Rotation.Y != 0. || C.Rotation.Z != 0.) return Invalid(Frame, Error, TEXT("A hinge has one X angle."));
		Joint = FQuat(FVector::XAxisVector, FMath::DegreesToRadians(C.Rotation.X));
		break;
	case EJointRotation::Ball:
	{
		const FVector Swing(0., C.Rotation.Y, C.Rotation.Z);
		if (!Frame.IsWithinAngularChart(C.Rotation)) return Invalid(Frame, Error, TEXT("Ball swing must have magnitude below 180 degrees."));
		Joint = ExpDegrees(Swing) * FQuat(FVector::XAxisVector, FMath::DegreesToRadians(C.Rotation.X));
		break;
	}
	case EJointRotation::RotationVector:
		if (!Frame.IsWithinAngularChart(C.Rotation)) return Invalid(Frame, Error, TEXT("Rotation vector must have magnitude below 180 degrees."));
		Joint = ExpDegrees(C.Rotation);
		break;
	case EJointRotation::Orientation: Joint = C.Orientation.GetNormalized(); break;
	}
	const FQuat ToParent = Frame.ZeroLocal.GetRotation() * Frame.Basis;
	Local = FTransform((ToParent * Joint * Frame.Basis.Inverse()).GetNormalized(),
		Frame.ZeroLocal.GetTranslation() + ToParent.RotateVector(C.Slide), Frame.ZeroLocal.GetScale3D() * C.Scale);
	return !Local.ContainsNaN() || Invalid(Frame, Error, TEXT("The resulting local transform is non-finite."));
}

bool ReadLocalPose(const FJointFrame& Frame, const FTransform& Local, FJointCoordinates& C,
	FPoseResidual& Residual, FString& Error, const FJointCoordinates* Previous)
{
	if (!Frame.bHasReference) return Invalid(Frame, Error, TEXT("The mesh reference is unavailable for this moving bone."));
	if (Local.ContainsNaN() || !PositiveScale(Local.GetScale3D()) || !UnitQuaternion(Local.GetRotation()))
		return Invalid(Frame, Error, TEXT("The native local transform needs finite fields, positive scale and a unit quaternion."));
	C = FJointCoordinates();
	const FQuat ToParent = Frame.ZeroLocal.GetRotation() * Frame.Basis;
	const FVector Slide = ToParent.UnrotateVector(Local.GetTranslation() - Frame.ZeroLocal.GetTranslation());
	const FVector Scale = Local.GetScale3D() / Frame.ZeroLocal.GetScale3D();
	for (int32 Axis = 0; Axis < 3; ++Axis)
	{
		if (Frame.SlideAxes & (1 << Axis)) C.Slide[Axis] = Slide[Axis];
		if (Frame.ScaleAxes & (1 << Axis)) C.Scale[Axis] = Scale[Axis];
	}
	const FQuat Joint = Canonical((ToParent.Inverse() * Local.GetRotation() * Frame.Basis).GetNormalized());
	switch (Frame.Rotation)
	{
	case EJointRotation::Fixed: break;
	case EJointRotation::Hinge:
		C.Rotation.X = PrincipalAngle(Joint);
		if (Previous) C.Rotation.X += 360. * FMath::RoundToDouble((Previous->Rotation.X - C.Rotation.X) / 360.);
		break;
	case EJointRotation::Ball:
	{
		const FVector End = Joint.RotateVector(FVector::XAxisVector);
		const FVector Normal(0., -End.Z, End.Y);
		const double Length = Normal.Length();
		if (Length < CutTolerance && End.X < 0.)
			return Invalid(Frame, Error, TEXT("A 180-degree ball swing has no unique shortest swing axis."));
		const FVector Swing = Length == 0. ? FVector::ZeroVector : Normal * (FMath::RadiansToDegrees(FMath::Atan2(Length, End.X)) / Length);
		C.Rotation = FVector(PrincipalAngle(ExpDegrees(Swing).Inverse() * Joint), Swing.Y, Swing.Z);
		break;
	}
	case EJointRotation::RotationVector:
		if (Joint.W <= CutTolerance) return Invalid(Frame, Error, TEXT("Rotation vector lies at the 180-degree representation cut."));
		C.Rotation = LogDegrees(Joint);
		break;
	case EJointRotation::Orientation:
		C.Orientation = Canonical(Joint, Previous ? &Previous->Orientation : nullptr);
		break;
	}
	FTransform& Rebuilt = Residual.Reconstructed;
	if (!BuildLocalPose(Frame, C, Rebuilt, Error)) return false;
	Residual.TranslationCm = Local.GetTranslation() - Rebuilt.GetTranslation();
	Residual.RotationDegrees = LogDegrees(Canonical((Rebuilt.GetRotation().Inverse() * Local.GetRotation()).GetNormalized())).Length();
	Residual.ScaleRatio = Local.GetScale3D() / Rebuilt.GetScale3D();
	return true;
}
}
