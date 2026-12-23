#pragma once

#include "CoreMinimal.h"

class USkeletalMeshComponent;
class USceneComponent;
class UStaticMeshComponent;
namespace UE::UAI::DomainAdapters::Sequence::Animation
{
	struct FCollisionReference;
	struct FContactPatch
	{
		FName Bone;
		const USceneComponent* Other=nullptr;
		FVector Point=FVector::ZeroVector;
	};
	struct FSurfaceResidual
	{
		double Score=0.,Largest=0.;
		double NearestGap=MAX_dbl;
		TArray<FBox> ObstacleBounds;
		bool bContainment=false,bCoplanar=false;
		int32 Crossings=0,BroadPairs=0,NarrowPairs=0,SkinnedVertices=0;
		FName MovingBone,OtherBone;
		FString OtherObject,Unknown;
		int32 MovingTriangle=INDEX_NONE,OtherTriangle=INDEX_NONE;
		FVector Witness=FVector::ZeroVector;
		FVector SeparationDirection=FVector::ZeroVector;
		double BoundsOverlapCm=0.;
	};
	struct FSeparationResult
	{
		FVector Input;
		FSurfaceResidual Residual;
		int32 Trials=0;
		bool bObserved=true;
	};
	struct FCollisionCosts
	{
		double Setup=0.,Pose=0.,Vertices=0.,BuildPairs=0.,ScanPairs=0.;
		int64 NewVertices=0,ReusedPairs=0;
	};
	/** Tests native input candidates against the same posed mesh and protected endpoints. */
	FSeparationResult SeparateFollower(const FVector& Input,const FVector& Lower,const FVector& Upper,
		bool bRotation,const FSurfaceResidual& Before,const TOptional<FVector>& SurfaceCandidate,
		TFunctionRef<bool(const FVector&,FSurfaceResidual&,bool&)> Observe);
	class FSequenceCollisionGeometry
	{
	public:
		FSequenceCollisionGeometry();
		~FSequenceCollisionGeometry();
		bool Initialize(USkeletalMeshComponent& Mesh,const TSet<const USceneComponent*>& Referenced,FString& Why,
			TSharedPtr<FCollisionReference>* PreparedReference=nullptr);
		bool Evaluate(FName Mover,const TArray<FContactPatch>& Contacts,FSurfaceResidual& Result);
		FBox MovingBounds(FName Mover) const;
	TArray<FString> ObstaclePaths() const;
		const FCollisionCosts& Costs() const;
	private:
		struct FImpl;
		TUniquePtr<FImpl> Impl;
	};
}
