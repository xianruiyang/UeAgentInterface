#pragma once

#include "DomainAdapters/Sequence/UeAgentSequenceMotionRegistry.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"
#include "UeAgentAssetEdit.h"

namespace UE::UAI::BoneAuthoring::Motion
{
struct FEntryState;
struct FPath;
struct FTimeLaw;
struct FLimitReport;
} // namespace UE::UAI::BoneAuthoring::Motion
namespace UE::UAI::BoneAuthoring::Models
{
using FObject = TSharedPtr<FJsonObject>;
using FValue = TSharedPtr<FJsonValue>;
using FRegistry = DomainAdapters::Sequence::Animation::FMotionRegistryView;
using FProvider = DomainAdapters::Sequence::Animation::FMotionProvider;
using Input::FRational;
using Input::FTimeWindow;

struct FBindingScope
{
	FString Alias, Definition, Skeleton, Mesh;
	FGuid Binding;
	const FCompiledSkeletonDefinition *Tree = nullptr;
	const FJsonObject *Overrides = nullptr;
	bool Independent(FName Bone, EJointComponent Component) const;
};
struct FUse
{
	FString Role;
	FName Bone, Channel;
	FTimeWindow Range;
	TArray<FString> Source;          // original target action or follow component span
	TArray<FString> SelectionSource; // exact authored model field, including inherited selections
};
struct FSelection
{
	const FProvider *Provider = nullptr;
	FString Id, Version;
	FObject Params;
};
bool Resolve(FRegistry &Registry, const FBindingScope &Scope, const FUse &Use, const FObject &Selection,
             FSelection &Out, AssetEdit::FIssue &Issue,const FProvider* FrozenTheory=nullptr);
TArray<FValue> Options(FRegistry &Registry, const FBindingScope &Scope, const FUse &Use);

struct FKey
{
	FString Id;
	FVector4d Value = FVector4d(0, 0, 0, 0);
	TOptional<FRational> LockedTime;
};
/** One rigid control frame. Radius only converts angular travel into arc centimetres. */
struct FRigidKnots
{
	FString Source; // public action in the draft, shared by both IK projections
	TArray<FTransform> Poses;
	double RadiusCm = 1.;
	bool AutoOrientationWeight = true;
};
/** Model-specific intent, measured boundary and hard conditions are immutable inputs for this dispatch. */
struct FCandidate;
struct FOperation
{
	FUse Use;
	uint8 Axes = 7;
	TArray<FKey> Keys;
	TSharedPtr<const FRigidKnots> Rigid;
	const FCandidate *Path = nullptr; // previously validated path of this channel, required for timing
	FObject Intent, Boundary, Constraints;
	TSharedPtr<const Motion::FEntryState> ActualEntry;
	// Compiled boundaries only. Neither a planned transfer nor a trailing hold adds an authored key.
	TOptional<FVector> ExitHint;
	TOptional<FVector> AngularExitDegS;
	TOptional<FRational> HoldBegin;
	bool bPeriodic = false;
	// A moving component-space target is comparable with a world-space
	// period only after the sequence has supplied its binding transforms.
	bool bPeriodicTravel = false;
};
struct FPoint
{
	FString Key;
	double Arc = 0;
	FRational Time;
	FVector4d Value = FVector4d(0, 0, 0, 0);
	bool Stop = false;
};
struct FSample
{
	FVector4d Value = FVector4d(0, 0, 0, 0);
	FVector Velocity = FVector::ZeroVector, Acceleration = FVector::ZeroVector;
};
/** Validated pure data, owned independently of the provider. Path parameter is arc; other roles use exact seconds. */
struct FCandidate
{
	FUse Use;
	FString Id, Version, Unit, Interpolation, Sequence, Definition, Mesh;
	Input::FSequenceClock Clock;
	FGuid Binding, PathIdentity;
	TSharedPtr<const FJsonValue> TargetReference, AnchorFrame;
	uint8 Axes = 7;
	int32 Dimensions = 0;
	TArray<FPoint> Points;
	TSharedPtr<const Motion::FPath> Geometry;
	TSharedPtr<const Motion::FTimeLaw> Timing;
	TSharedPtr<const Motion::FLimitReport> Envelope;
	bool SamplePath(double Arc, bool Left, FSample &Out) const;
	bool SampleTime(const FRational &At, bool Left, FSample &Out) const;
};
/** One batch per immutable 05 snapshot and owner. All three roles share a registry and a single native tree projection.
 */
class FBatch
{
  public:
	FBatch(const Input::FInputSnapshot &InSnapshot, const FString &SequencePath, FString Definition, FString Skeleton,
	       const FJsonObject &Overrides);
	bool Run(const FOperation &Operation, const FObject &LocalModels, const FObject &BindingModels, FCandidate &Out,
	         AssetEdit::FIssue &Issue);
	int32 EnvelopeReports=0,EnvelopeIntervals=0;
	double EnvelopePrepareMs=0.,EnvelopeCheckMs=0.;
	const FBindingScope &GetScope() const
	{
		return Scope;
	}

  private:
	const Input::FInputSnapshot &Snapshot;
	FBindingScope Scope;
	FRegistry Registry;
	FProvider FrozenTheory;
	FObject Clock, SkeletonData, FrozenData;
};
} // namespace UE::UAI::BoneAuthoring::Models
