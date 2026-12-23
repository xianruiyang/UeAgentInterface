#pragma once

#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentCompiledSkeletonDefinition.h"

class ULevelSequence;
namespace UE::UAI::BoneAuthoring::Source
{
struct FBindings;
}
namespace UE::UAI::BoneAuthoring::Input
{
enum class EReferenceKind : uint8
{
	Component,
	SequenceWorld,
	SameTreeBone,
	ExternalBinding,
	ExternalBone
};
struct FReference
{
	EReferenceKind Kind = EReferenceKind::Component;
	FString Binding;
	FName Bone;
	FTransform Anchor = FTransform::Identity;
};
enum class EPhysicalKind : uint8
{
	Transform, LocalAxis, SurfaceGap, RegionGap, Inside, Aim, RelativeVelocity, RelativeSpin, Force, Torque, MotorFraction
};
enum class ELoadBasis : uint8 { Reference, Site, Surface };

/** Shared immutable semantics for one expanded source member. Coordinates are
 * resolved at compile time. Never serialize dispatch indices into the draft. */
struct FPhysicalChannel
{
	EPhysicalKind Kind=EPhysicalKind::Transform;
	ELoadBasis Basis=ELoadBasis::Reference;
	FString Name, Member, Region, OtherRegion, Actuator, Coordinate, Site, OtherSite;
	FVector Axis=FVector::ZAxisVector, Min=FVector::ZeroVector, Max=FVector::ZeroVector;
	double Radius=0., Sign=1., Share=1.;
	bool Linear=false, ShareByArea=false;
	bool Effort() const {return Kind==EPhysicalKind::Force || Kind==EPhysicalKind::Torque;}
	bool Gap() const {return Kind==EPhysicalKind::SurfaceGap || Kind==EPhysicalKind::RegionGap;}
	bool Scalar() const {return Kind==EPhysicalKind::LocalAxis || Gap() || Kind==EPhysicalKind::MotorFraction;}
	bool OnlySpeed() const {return Kind==EPhysicalKind::RelativeSpin || Kind==EPhysicalKind::RelativeVelocity;}
	double Scale() const
	{
		if (Kind==EPhysicalKind::LocalAxis) return Sign*(Linear?.01:UE_DOUBLE_PI/180.);
		if (Kind==EPhysicalKind::RelativeSpin) return UE_DOUBLE_PI/180.;
		return (Effort() || Kind==EPhysicalKind::MotorFraction)?1.:.01;
	}
};
enum class EGoalMode : uint8 { Exact, Direction, AxisRange, Distance, CameraProjection };
/** Optional soft relation carried with one target channel. Values are authored in the reference frame. */
struct FGoalSpec
{
	EGoalMode Mode = EGoalMode::Exact;
	FVector Axis = FVector::XAxisVector;
	FVector DirectionAxis = FVector::XAxisVector;
	double Min = 0., Max = 0.;
	double CameraHFovDegrees = 90., CameraAspect = 1.;
	double Confidence = 1.;
	bool bHasMin = false, bHasMax = false, bOccluded = false, bMissing = false;
	TSharedPtr<const FPhysicalChannel> Physical;
};
struct FBindingRequest
{
	FString Alias;
	FString Definition;
	TArray<FName> Bones;
	bool bReferenceBase = false;
};
struct FRetainedComponent
{
	FName Bone, Component;
	FTimeWindow Window;
};
struct FNativeSection
{
	FString Source;
	TOptional<FRational> Begin, End;
	bool ActiveAt(const FRational& Time) const;
};
struct FFrozenBinding
{
	FGuid Id;
	TOptional<FFrameNumber> ProjectedTick;
	FTransform EntryBefore=FTransform::Identity, EntryWritten=FTransform::Identity;
	FString Mesh, Component;
	FCompiledSkeletonDefinition Skeleton;
	TArray<FNativeSection> Sections;
	bool bReferenceBase = false;
};
struct FNativeClipTime
{
	int32 Section = INDEX_NONE;
	double Seconds = 0;
	float Weight = 0;
};
struct FFrozenPose
{
	FTransform BindingWorld = FTransform::Identity;
	FTransform ComponentWorld = FTransform::Identity;
	// The transform channel of a component (or actor root) is relative
	// to this socket. Preserve the parent even for non-skeletal participants.
	FTransform TrackParent=FTransform::Identity;
	FString NodePath,ParentPath;
	FName ParentSocket;
	uint8 Absolute=0;
	TArray<FTransform> NativeLocal, NativeComponent;
	TArray<FNativeClipTime> Clips;
	TArray<int32> SectionsAtLeftLimit;
};
struct FFrozenTime
{
	TMap<FString, FFrozenPose> Poses;
};
struct FInputSnapshot;
struct FEnsureTime
{
	TFunctionRef<bool(TConstArrayView<FRational>)> Batch;
	bool operator()(FRational T) const{return Batch(MakeArrayView(&T,1));}
};
using FVisitFrozen = TFunction<bool(FInputSnapshot&,FEnsureTime)>;
// Valid only during the current native seek. Consumers retain typed observations, never the evaluation object.
using FVisitObject = TFunction<void(FRational,const FString&,UObject&,const FFrozenPose&)>;
/** All retained members are values. Native player and binding objects exist only during Capture. */
struct FInputSnapshot
{
	FString Owner;
	FSequenceClock Clock;
	FTimeWindow Window;
	TArray<FRetainedComponent> Retained;
	TMap<FString, FFrozenBinding> Bindings;
	TMap<FRational, FFrozenTime> Times;
	int32 SeekCount = 0, AdditionalSeeks = 0;
	double AdditionalSeekMs=0.;
	/** A selected query can request one instant. A solve requests its samples and all relevant window boundaries. */
	bool Capture(ULevelSequence& Sequence, Source::FBindings& Native, TConstArrayView<FBindingRequest> Requests,
	             TConstArrayView<FRational> Instants, bool bIncludeBoundaries, FString& Error,
	             const FVisitFrozen& Visit = {}, const FVisitObject& Observe = {});
	/** Same-tree references are re-evaluated on the supplied candidate component-space pose. */
	bool ReferenceWorld(const FReference& Reference, const FFrozenTime& At,
	                    TConstArrayView<FTransform> Candidate, FTransform& World) const;
	bool Retains(FName Bone, FName Component, const FRational& At, bool bLeftLimit) const;
};
} // namespace UE::UAI::BoneAuthoring::Input
