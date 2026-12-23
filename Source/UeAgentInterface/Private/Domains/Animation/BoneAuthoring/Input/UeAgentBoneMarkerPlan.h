#pragma once
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"

namespace UE::UAI::BoneAuthoring::Input
{
// Slots reference existing channels. Multiple
// actions and groups can share one observation at a site.
struct FMarkerSlot
{
	FString Name, Channel, Unit;
	bool Depth = false;
	FString Unavailable;
};
struct FMarkerTerm
{
	int First = INDEX_NONE, Second = INDEX_NONE;
	FString Order;
	double Tolerance = 0., Gap = 0.;
	bool Comparable = true;
};
struct FMarkerGroup
{
	FString Name;
	FTimeWindow Window;
	TArray<FMarkerTerm> Terms;
	// Publication only. Indices into Terms, in parent -> child order.
	TArray<FIntPoint> FixedLinks;
};
struct FMarkerPlan
{
	TArray<FMarkerGroup> Groups;
	TArray<FMarkerSlot> Slots;
	TArray<int> Actions, Contacts;
	bool Contains(FRational At) const
	{
		return Groups.ContainsByPredicate([&](const auto& G) {return G.Window.Begin<=At && At<=G.Window.End;});
	}
	int Find(const FString& Name, const FString& Channel) const
	{
		return Slots.IndexOfByPredicate([&](const auto& S){return S.Name == Name && S.Channel == Channel;});
	}
};
}
