#pragma once
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneMarkerPlan.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneMotionLimits.h"
class UAnimSequence;
class USkeleton;
class USkeletalMesh;
struct FBoneContainer;
namespace UE::UAI::BoneAuthoring::Solve::Hard { struct FContact; }
namespace UE::UAI::BoneAuthoring::Collision { struct FMeshLOD; }
namespace UE::UAI::BoneAuthoring::Readback
{
using Input::FRational;
using Input::FTimeWindow;
enum class EChannel : uint8
{
	Position,
	Orientation,
	Scale
};
struct FPoint
{
	FRational Time;
	FVector4d Plan{0, 0, 0, 0};
	double Arc = 0.;
	FString Boundary;
	bool PlanKnown = false;
};
struct FInterval
{
	FVector Tangent = FVector::ZeroVector;
	bool Braking = false;
};
struct FSeries
{
	FString Source, RefLabel;
	// Keep distinct projection IDs for matching internal samples. A paired
	// control publishes one editable path for both units.
	FString RigidSource;
	const FString& AuthoredSource() const { return RigidSource.IsEmpty() ? Source : RigidSource; }
	int MarkerSlot = INDEX_NONE;
	FName Bone;
	FTransform Anchor = FTransform::Identity;
	Input::FReference Ref;
	Input::FGoalSpec Goal;
	EChannel Channel = EChannel::Position;
	uint8 Axes = 7;
	double PlanPeak = 0.;
	bool Contact = false, ExternalProduct = false, PeakKnown = false;
	// Attached to the position series. An explicit lock may share these observations.
	TSharedPtr<const Solve::Hard::FContact> SoftContact;
	TOptional<Motion::FLimits> Limits;
	TArray<FPoint> Points;
	TArray<FInterval> Intervals;
};
struct FObservation
{
	FTransform Component = FTransform::Identity;
	TMap<FString, FTransform> External;
};
// All point groups on the same two render LODs share one native
// intersection scan at each requested time. A missing transform remains
// scheduled and cannot turn into a measured clearance.
struct FRigidReview
{
	FString Binding;
	int32 FromLOD=INDEX_NONE,TargetLOD=INDEX_NONE;
	TSharedPtr<const Collision::FMeshLOD> Source,Target;
	TMap<FRational,TOptional<FTransform>> World;
};
struct FContext
{
	TArray<FSeries> Series;
	TArray<FRigidReview> RigidReviews;
	Input::FMarkerPlan Markers;
	TArray<FRational> MarkerTimes;
	TArray<FTimeWindow> Selected, Additional;
	bool Full = true;
	TMap<FRational, FObservation> Frames;
	TOptional<FTransform> LoopDelta;
	double PrepareMs = 0.;
};
struct FReader
{
	UAnimSequence *Movie = nullptr;
	// SourceBegin maps to StartFrame on Movie's data-model grid. Both
	// remain exact until the sample is handed to UE's pose decoder.
	FRational SourceBegin;
	int32 StartFrame = 0;
	int NativeReads = 0;
	USkeleton *Skeleton = nullptr;
	TFunction<bool(FName, FRational, FTransform &)> SampleLocal;
	TMap<FRational, TMap<int, FTransform>> Frames, Locals;
	TSharedPtr<FBoneContainer> MeshBones;
	TArray<int32> MeshToSkeleton;
	int32 MeshEvaluations = 0;
	void BindMesh(USkeletalMesh &Mesh, TConstArrayView<FName> Observed);
	// Bulk native consumers own the destination. Do not retain another
	// per-time map of all compact bones in this reader.
	bool DecodeMesh(FRational At, TFunctionRef<void(int32, const FTransform&)> Visit, const TCHAR** Missing);
	bool Local(FName Bone, FRational At, FTransform &Out, const TCHAR **Missing = nullptr);
	bool Body(FName Bone, FRational At, FTransform &Out, const TCHAR **Missing = nullptr);
};
/** Decode once, with the same retargeting and additive base as the published reader. */
void ExtractPose(UAnimSequence& Sequence, const FBoneContainer& Bones, double Seconds,
                 TFunctionRef<void(int32, const FTransform&)> Visit);
FVector Angular(FQuat Q);
FVector4d Value(EChannel Channel, const FTransform &Anchor, const FTransform &Reference);
bool Difference(EChannel Channel, uint8 Axes, const FVector4d &First, const FVector4d &Last, FVector &Out);
using FValues = TArray<TOptional<FVector4d>>;
TSharedRef<FJsonObject> Measure(const FSeries &Series, const FValues &Values);
TSharedRef<FJsonObject> Loop(const FTransform &Delta, const FTransform (&Poses)[4], const double (&Times)[4]);
TSharedRef<FJsonObject> Range(FRational Begin, FRational End);
} // namespace UE::UAI::BoneAuthoring::Readback
