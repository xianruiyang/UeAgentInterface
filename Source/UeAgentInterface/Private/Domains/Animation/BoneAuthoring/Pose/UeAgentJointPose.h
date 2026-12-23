#pragma once

#include "CoreMinimal.h"

namespace UE::UAI::BoneAuthoring
{
enum class EJointRotation : uint8 { Fixed, Hinge, Ball, RotationVector, Orientation };
enum class EJointComponent : uint8 { Angle, Twist, SwingY, SwingZ, RotX, RotY, RotZ, Orientation, SlideX, SlideY, SlideZ, ScaleX, ScaleY, ScaleZ, Count };
FName ComponentName(EJointComponent Component);
const TCHAR* ComponentUnit(EJointComponent Component);

/** Rotations use degrees at the author boundary. Linear axes use cm; scale is a multiplier. */
struct FJointCoordinates
{
	FVector Rotation = FVector::ZeroVector; // hinge X, ball (twist, swing Y, swing Z), or rotation-vector XYZ
	FQuat Orientation = FQuat::Identity;
	FVector Slide = FVector::ZeroVector;
	FVector Scale = FVector::OneVector;
	bool operator==(const FJointCoordinates&) const = default;
};

struct FJointFrame
{
	FName Name;
	FTransform ReferenceLocal = FTransform::Identity;
	FTransform ZeroLocal = FTransform::Identity;
	FQuat Basis = FQuat::Identity;
	EJointRotation Rotation = EJointRotation::Orientation;
	uint8 SlideAxes = 0;
	uint8 ScaleAxes = 0;
	bool bHasReference = true;
	bool IsOpen(EJointComponent Component) const;
	bool IsWithinAngularChart(const FVector& CoordinatesDegrees) const;
};

struct FPoseResidual
{
	FTransform Reconstructed = FTransform::Identity;
	FVector TranslationCm = FVector::ZeroVector; // parent frame, source minus reconstructed
	double RotationDegrees = 0;
	FVector ScaleRatio = FVector::OneVector; // source / reconstructed
};

bool BuildLocalPose(const FJointFrame& Frame, const FJointCoordinates& Coordinates, FTransform& Local, FString& Error);
/** Returns available coordinates and the residual for a source outside the available axes. */
bool ReadLocalPose(const FJointFrame& Frame, const FTransform& Local, FJointCoordinates& Coordinates,
	FPoseResidual& Residual, FString& Error, const FJointCoordinates* Previous = nullptr);
}
