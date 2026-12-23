#pragma once

#include "Domains/Animation/Analysis/UeAgentMotionReadback.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationValidation.h"

namespace UE::UAI::BoneAuthoring
{
struct FConstraintProgram;
namespace Models { struct FFollowProfile; }
namespace Preview { struct FNativeClip; }
namespace Solve::Hard { struct FContact; }
namespace Source { struct FInputSelection; }
namespace Trajectory { struct FRetainedGoalChange; }

namespace Diagnostics
{
struct FActionView
{
	const Models::FOperation* Operation;
	const Models::FCandidate* Path;
	const Models::FCandidate* Timing;
	Input::FGoalSpec Goal;
	const Source::FInputSelection* DraftInput = nullptr;
	const TArray<Trajectory::FRetainedGoalChange>* Changes = nullptr;
};

bool Draft(Source::FSourceValidator& Validator, const Source::FNode& Role, const Source::FPath& Scope,
           const FJsonObject& Request, FJsonObject& Out);

struct FSnapshot;
void Capture(Preview::FNativeClip& Clip, const Models::FFollowProfile& Follow, const FConstraintProgram& Program,
             FFrameRate Display, TConstArrayView<FActionView> Actions, TConstArrayView<Input::FRetainedComponent> Retained,
             TConstArrayView<Solve::Hard::FContact> Contacts = {}, const Input::FInputSnapshot* Frozen = nullptr);
void AppendPreview(Preview::FNativeClip& Clip, TArray<TSharedPtr<FJsonValue>>& Rows);

// Consume the publication owner's existing same-reference samples, including unavailable observations.
class FPublication
{
public:
	explicit FPublication(const Preview::FNativeClip& Clip,bool Held=false);
	void ObserveContact(const Readback::FSeries& S,const Readback::FValues& Native);
	void Observe(const Readback::FSeries& S, const Readback::FValues& Plan, const Readback::FValues& Candidate,
	             const Readback::FValues& Native);
	void Publish(FJsonObject& Motion) const;

private:
	struct FState;
	TSharedPtr<FState> State;
};
} // namespace Diagnostics
} // namespace UE::UAI::BoneAuthoring
