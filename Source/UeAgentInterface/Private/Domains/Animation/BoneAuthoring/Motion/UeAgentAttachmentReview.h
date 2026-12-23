#pragma once
#include "Domains/Animation/BoneAuthoring/Pose/UeAgentRelationSkin.h"

namespace UE::UAI::BoneAuthoring::Relations
{
// A marker is specified in two material charts. It remains attached to its
// original pair even when another face becomes closer. No contact force is
// inferred and no attraction term is generated after a release.
struct FAttachmentReview
{
	struct FHistory
	{
		FRelationSkin::FMark Site;
		FVector Local=FVector::ZeroVector;
		int Observed=0,Switches=0,Changed=0,Returned=0;
		double First=-1.,Last=-1.,Detached=-1.,MaxSlip=0.,MaxGap=0.,Travel=0.;
		double Time=-1.,Gap=0.,Speed=0.,Closing=0.,Before=0.,After=0.;
		int LastFace=-1;
		bool On=false;
	};
	TArray<FHistory> Sites;
	int Observations=0,Lost=0,Exchanges=0,Reentered=0;
	double Start=0.,End=0.,Scale=1.;
	void Begin(const FRelationSkin& Skin,TConstArrayView<FRelationSkin::FArea> Regions,double From,double To);
	void Sample(const FRelationSkin& Skin,double At);
	TSharedPtr<FJsonObject> Describe(const FRelationSkin& Skin,TConstArrayView<FName> Names) const;
};
}
