#include "Domains/Animation/BoneAuthoring/Physics/UeAgentIslandFrontier.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
void FIslandFrontier::Begin(FTime At)
{
	Confirmed=Through=At;
	Sweep.Reset();
}

bool FIslandFrontier::Stage(FTime At,FTime Until,const FBox& Bounds)
{
	if (!(At<Until) || Confirmed>At || Through<At || !Bounds.IsValid ||
		Bounds.Min.ContainsNaN() || Bounds.Max.ContainsNaN()) return false;
	// The two halves of an error estimate can be revoked. Remove their
	// coverage too; never certify a replacement using the discarded path.
	while (!Sweep.IsEmpty() && Sweep.Last().Begin>=At)
	{
		Sweep.Pop(EAllowShrinking::No);
		++Discarded;
	}
	const auto Tail=Sweep.IsEmpty()?Confirmed:Sweep.Last().End;
	if (At!=Tail || Sweep.Num()>=MaxSegments) return false;
	Sweep.Add({At,Until,Bounds});
	Through=Until;
	HighWater=FMath::Max(HighWater,Sweep.Num());
	++Intervals;
	return true;
}

bool FIslandFrontier::Separate(const FIslandFrontier& Other,FTime Until,FTime& UnsafeFrom)
{
	UnsafeFrom=Confirmed;
	if (Confirmed!=Other.Confirmed || Until<Confirmed || Through<Until || Other.Through<Until) return false;
	int I=0,J=0;
	while (UnsafeFrom<Until)
	{
		if (!Sweep.IsValidIndex(I) || !Other.Sweep.IsValidIndex(J)) return false;
		const FSpan& A=Sweep[I];
		const FSpan& B=Other.Sweep[J];
		if (UnsafeFrom<A.Begin || UnsafeFrom<B.Begin) return false;
		++Visits;
		if (A.Hull.Intersect(B.Hull)) return false;
		UnsafeFrom=FMath::Min(Until,FMath::Min(A.End,B.End));
		if (A.End==UnsafeFrom) ++I;
		if (B.End==UnsafeFrom) ++J;
	}
	return true;
}

void FIslandFrontier::Confirm(FTime Until)
{
	int Used=0;
	while (Used<Sweep.Num() && Sweep[Used].End<=Until) ++Used;
	if (Used) Sweep.RemoveAt(0,Used,EAllowShrinking::No);
	Confirmed=Until;
}
}
