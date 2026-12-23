#pragma once

#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"

namespace UE::UAI::BoneAuthoring::Input::Relation
{
inline const TCHAR* Name(EGoalMode Mode)
{
	switch (Mode)
	{
	case EGoalMode::Direction: return TEXT("direction");
	case EGoalMode::Distance: return TEXT("distance");
	case EGoalMode::AxisRange: return TEXT("axis_range");
	case EGoalMode::CameraProjection: return TEXT("camera_projection");
	default: return TEXT("exact");
	}
}
inline bool ParseMode(const FString& Value, EGoalMode& Out)
{
	for (auto Mode : {EGoalMode::Direction, EGoalMode::AxisRange, EGoalMode::Distance,
	                  EGoalMode::CameraProjection, EGoalMode::Exact})
		if (Value == Name(Mode))
		{
			Out = Mode;
			return true;
		}
	return false;
}
inline const TCHAR* Unit(EGoalMode Mode)
{
	return Mode==EGoalMode::CameraProjection ? TEXT("normalized_screen") :
	       Mode==EGoalMode::Direction ? TEXT("unit_vector_chord") : TEXT("cm");
}
inline bool Unitless(EGoalMode Mode)
{
	return Mode==EGoalMode::Direction || Mode==EGoalMode::CameraProjection;
}
inline uint8 Axes(EGoalMode Mode,uint8 Selected)
{
	if (Mode==EGoalMode::Distance || Mode==EGoalMode::AxisRange) return 1;
	if (Mode==EGoalMode::CameraProjection) return Selected&3;
	return Selected;
}
inline const TCHAR* Missing(const FGoalSpec& G)
{
	if (G.bMissing) return TEXT("missing");
	if (G.bOccluded) return TEXT("occluded");
	if (!(G.Confidence>0.)) return TEXT("zero_confidence");
	return nullptr;
}
inline double Clamp(const FGoalSpec& G,double X)
{
	if (G.bHasMin && X<G.Min) return G.Min;
	if (G.bHasMax && G.Max<X) return G.Max;
	return X;
}
inline bool Band(const FGoalSpec& G)
{
	return G.Mode==EGoalMode::AxisRange && (G.bHasMin || G.bHasMax);
}
inline bool InRange(const FGoalSpec& G,double X)
{
	return Band(G) && X==Clamp(G,X);
}
// Point, angular increments and all answers are in the moving reference.
// Projection depth is never a goal, a drive axis or a measured screen speed.
inline const TCHAR* Observe(const FGoalSpec& G,const FTransform& Target,const FTransform& Reference,
                            FVector4d& Actual,FVector* Point=nullptr)
{
	if (const auto* Why=Missing(G)) return Why;
	const auto R=Reference.GetRotation();
	const FVector P=R.UnrotateVector(Target.GetTranslation()-Reference.GetTranslation());
	if (Point) *Point=P;
	switch (G.Mode)
	{
	case EGoalMode::Direction:
		Actual=FVector4d(R.UnrotateVector(Target.GetRotation().RotateVector(G.DirectionAxis)).GetSafeNormal(),0.);
		if (FVector(Actual).IsZero()) return TEXT("undefined_direction");
		break;
	case EGoalMode::Distance: Actual=FVector4d(P.Size(),0.,0.,0.); break;
	case EGoalMode::AxisRange: Actual=FVector4d(P.Dot(G.Axis),0.,0.,0.); break;
	case EGoalMode::CameraProjection:
	{
		if (!(P.X>UE_SMALL_NUMBER)) return TEXT("behind_camera");
		const double K=.5/FMath::Tan(FMath::DegreesToRadians(.5*G.CameraHFovDegrees));
		Actual=FVector4d(.5+K*P.Y/P.X,.5-K*G.CameraAspect*P.Z/P.X,0.,0.);
		break;
	}
	default: Actual=FVector4d(P,0.); break;
	}
	return Actual.ContainsNaN() ? TEXT("non_finite_relation") : nullptr;
}
inline FVector Differential(const FGoalSpec& G,const FVector& P,const FVector& U,const FVector& DP,const FVector& Spin)
{
	switch (G.Mode)
	{
	case EGoalMode::Direction: return Spin.Cross(U);
	case EGoalMode::Distance: return FVector(P.GetSafeNormal().Dot(DP),0.,0.);
	case EGoalMode::AxisRange: return FVector(G.Axis.Dot(DP),0.,0.);
	case EGoalMode::CameraProjection:
	{
		if (!(P.X>UE_SMALL_NUMBER)) return FVector::ZeroVector;
		const double K=.5/(P.X*FMath::Tan(FMath::DegreesToRadians(.5*G.CameraHFovDegrees)));
		return FVector(K*(DP.Y-P.Y*(DP.X/P.X)),-K*G.CameraAspect*(DP.Z-P.Z*(DP.X/P.X)),0.);
	}
	default: return DP;
	}
}
inline bool Normalize(const FGoalSpec& G,FVector4d& Value)
{
	if (G.Mode==EGoalMode::Direction)
	{
		const FVector Unit=FVector(Value).GetSafeNormal();
		if (Unit.IsZero()) return false;
		Value=FVector4d(Unit,0.);
	}
	if (G.Mode==EGoalMode::Distance || G.Mode==EGoalMode::AxisRange) Value.Y=Value.Z=0.;
	if (G.Mode==EGoalMode::CameraProjection) Value.Z=0.;
	return !Value.ContainsNaN();
}
inline FVector Residual(const FGoalSpec& G,const FVector4d& Actual,const FVector4d& Desired)
{
	if (Band(G)) return FVector(Actual.X-Clamp(G,Actual.X),0.,0.);
	return FVector(Actual)-FVector(Desired);
}
} // namespace UE::UAI::BoneAuthoring::Input::Relation
