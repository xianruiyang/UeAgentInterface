#pragma once

#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneMotionModels.h"
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentMotionMath.h"

namespace UE::UAI::BoneAuthoring::Motion
{
struct FBodyMotion
{
	FTransform World = FTransform::Identity;
	FVector LinearCmS = FVector::ZeroVector, AngularRadS = FVector::ZeroVector, LogScalePerS = FVector::ZeroVector;
	TOptional<FVector> LinearCmS2, AngularRadS2, LogScalePerS2;
};
/** Both bodies are measured on the same actual one-sided pose. Previous commands matter only when their
 *  anchor, channel and reference continue. Partial axis continuation is explicit. */
struct FEntryState
{
	FBodyMotion Anchor, NextReference;
	bool PreviousActive = false, SameAnchorChannel = false, SameReference = false, PreviousStop = false;
	uint8 ContinuingAxes = 7;
	TOptional<FVector> PreviousExplicitVelocity;
	bool FitIncomingDirection = false;
	TOptional<FVector> DirectionAxis;
	TOptional<FVector2D> Projection; // normalized image focal lengths, Y right, Z up
};
struct FHandoff
{
	FVector Relative = FVector::ZeroVector, Lateral = FVector::ZeroVector;
	double MeasuredAlong = 0, Requested = 0, Used = 0, Difference = 0;
	bool Measured = false, Locked = false;
};
struct FArcLeaf
{
	double Begin = 0, End = 1, ArcBegin = 0, ArcEnd = 0;
};
struct FPathCubic
{
	FVector Start = FVector::ZeroVector, End = FVector::ZeroVector, T0 = FVector::ZeroVector, T1 = FVector::ZeroVector;
	FQuat Base = FQuat::Identity;
};
struct FRigidTurn : FPathCubic
{
	double CmPerDegree = 0.;
};
struct FPathPiece : FPathCubic
{
	TSharedPtr<FRigidTurn> Turn;
	double ArcBegin = 0, ArcEnd = 0;
	TArray<FArcLeaf> Leaves;
	void Derivatives(bool Rotation, double U, FVector &Velocity, FVector &Acceleration) const;
	double ArcAt(bool Rotation, const FArcLeaf &Leaf, double U) const;
};
struct FPath
{
	Models::FUse Use;
	uint8 Axes = 7;
	bool Rotation = false, Scale = false, CheckArcResidual = false;
	TArray<FPathPiece> Pieces;
	TArray<Models::FPoint> Knots;
	/** Arc derivatives are in cm, degrees or log multiplier. */
	bool Sample(double Arc, bool Left, Models::FSample &Out, bool AngularView = false) const;
	Models::FObject Describe() const;
};
struct FTimePiece
{
	int32 FirstKey = 0, LastKey = 0;
	double Begin = 0, End = 0, S0 = 0, S1 = 0, V0 = 0, V1 = 0, Peak = 0;
	double Coeff[6]{}, AccelTime = 0, BrakeTime = 0, AccelArea = 0;
	double At(double Seconds, bool Left, const struct FTimeLaw &Law, double &Speed, double &Acceleration,
	          bool UnclampedArc = false) const;
};
struct FTimeLaw
{
	Input::FTimeWindow Window;
	TArray<FTimePiece> Pieces;
	TSharedPtr<const FLimitReport> Envelope;
	TArray<double> KeySeconds; // seconds relative to Window.Begin, including inverted ordinary passage times
	TArray<TOptional<Input::FRational>> LockedTimes;
	FHandoff Entry;
	double Peak = 0;
	bool Beta = false;
	Math::FBetaShape Accel{3, 3}, Brake{3, 6};
	double BrakePower = 0;
	/** Display frames of the authored keys, excluding generated end-of-span holds. */
	TArray<Models::FValue> PassageFrames(const Models::FOperation &Op, FFrameRate Display) const;
	bool Sample(Input::FRational At, bool Left, Models::FSample &Out) const;
};
FVector RelativeRate(const FEntryState &State, const Models::FUse &Use, uint8 Axes);
TOptional<FVector> RelativeAcceleration(const FEntryState &State, const Models::FUse &Use, uint8 Axes);
bool CompilePath(const Models::FOperation &Op, FPath &Path, AssetEdit::FIssue &Issue);
bool CompileTiming(const Models::FOperation &Op, FFrameRate Display, FTimeLaw &Time, AssetEdit::FIssue &Issue);
/** At release the right side is inactive; at onset the left side is inactive. */
enum class ETargetState : uint8
{
	Inactive,
	Active,
	Invalid
};
bool SameTarget(const Models::FCandidate &Path, const Models::FCandidate &Timing);
ETargetState SampleTarget(const Models::FCandidate &Path, const Models::FCandidate &Timing, Input::FRational At,
                          bool Left, Models::FSample &Out);
} // namespace UE::UAI::BoneAuthoring::Motion
