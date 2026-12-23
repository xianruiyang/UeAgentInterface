#pragma once
#include "Domains/Animation/BoneAuthoring/Pose/UeAgentRelationPose.h"

namespace UE::UAI::BoneAuthoring::Relations
{
// Intervals refer to the continuous native local interpolant. A strict
// interior crossing and a pair that could not be separated are distinct.
struct FPassageSweep
{
	struct FHit
	{
		int Interval=-1,First=-1,Second=-1,Pair=-1;
		double Fraction=0.,Length=0.;
	};
	struct FWindow
	{
		FHit Peak,First;
		int Connected=0,Candidates=0,Unresolved=0,Subdivisions=0;
		bool Visited=false;
	};
	TArray<FWindow> Spans;
	TArray<TArray<FTransform>> Keys;
	TArray<int> Parents;
	bool Prepare(const FPoseProblem& Job,TConstArrayView<FPose> Curve,AssetEdit::FIssue& Issue,int Start,int End);
	bool Run(const FRelationSkin& Skin,int Start,int End,AssetEdit::FIssue& Issue);
	int Connected=0,First=-1,Last=-1,Unresolved=0,Checked=0,Splits=0,Candidates=0;
	double Length=0.;
};
}
