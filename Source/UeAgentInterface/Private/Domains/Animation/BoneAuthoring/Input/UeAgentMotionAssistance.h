#pragma once

#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneTime.h"

namespace UE::UAI::BoneAuthoring::Input
{
/** Author permission, independent of which solver is selected or how much it actually applies. */
struct FAssistance
{
	struct FSpan
	{
		FTimeWindow Window;
		bool Enable = false;
		FString Name;
	};
	bool Default = false;
	TArray<FSpan> Spans;

	bool Enabled(FRational T, bool Left = false) const
	{
		for (const FSpan& S : Spans)
		{
			if (T < S.Window.Begin) break;
			if (Left ? S.Window.ContainsLeftLimit(T) : S.Window.Contains(T)) return S.Enable;
		}
		return Default;
	}
	bool Requested() const
	{
		return Default || Spans.ContainsByPredicate([](const FSpan& S){ return S.Enable; });
	}
};
}
