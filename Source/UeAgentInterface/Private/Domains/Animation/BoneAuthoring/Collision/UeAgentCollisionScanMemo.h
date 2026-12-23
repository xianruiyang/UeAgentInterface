#pragma once
#include "Domains/Animation/Analysis/UeAgentAnimatedSurfaceGeometry.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"

namespace UE::UAI::BoneAuthoring::Collision
{
// Only the triangle predicate is reusable. Each caller reconstructs world witnesses and contact permissions.
class FScanMemo
{
  public:
	explicit FScanMemo(FString InOwner);
	~FScanMemo();
	bool Bind(FIntPoint Pair, const TArray<FVector3f> &Rest, const TArray<AnimationSurface::FFace> &Faces,
	          const TArray<int> &Weld, bool SkipShared);
	bool Find(FIntPoint Pair, Input::FRational At, const TArray<FVector3f> &Points, double Tol,
	          AnimationSurface::FPairFeatures &Features, bool &Missing);
	void Store(FIntPoint Pair, Input::FRational At, const TArray<FVector3f> &Points, double Tol,
	           const AnimationSurface::FPairFeatures &Features, bool Missing);
	void Publish();
	int32 Probes = 0, Matches = 0, Entries = 0;
	int64 Bytes = 0, ComparedBytes = 0;
	double CompareMs = 0.;

  private:
	struct FData;
	struct FState;
	TUniquePtr<FState> State;
};
} // namespace UE::UAI::BoneAuthoring::Collision
