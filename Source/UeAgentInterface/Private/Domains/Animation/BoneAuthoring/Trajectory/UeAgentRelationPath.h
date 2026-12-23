#pragma once

#include "Domains/Animation/BoneAuthoring/Pose/UeAgentRelationPose.h"

namespace UE::UAI::BoneAuthoring::Relations
{
// One coordinate state per time. The reverse continuation is solely a
// geometric rail. Velocity, active tracks and material history run forward.
struct FRelationPath
{
	struct FNode
	{
		FPose X;
		double Distance=0.;
		double Unfold=0.;
	};
	struct FRail
	{
		TArray<FNode> Knots;
		TBitArray<> Active;
		double Join=0., Length=0.;
		void Evaluate(double S,FPose& X) const;
	};
	TArray<FRail> Rails;
	TArray<FPose> Curve;
	FPoseProblem& Job;
	int PreserveThrough=-1;
	FGuid PreviousModel;
	bool ReserveForPlayback(FPose& X,Input::FRational At,AssetEdit::FIssue& Issue);
	explicit FRelationPath(FPoseProblem& In):Job(In) {}
	bool Build(const Input::FInputSnapshot& Snap,AssetEdit::FIssue& Issue,bool PublishesMotion=true);
	bool Couple(const Input::FInputSnapshot& Snap,AssetEdit::FIssue& Issue);
	bool Emit(AssetEdit::FIssue& Issue);
	bool Seed(int Relation,FRail& Rail,AssetEdit::FIssue& Issue);
	bool ClearTravel(int I,FRelationSkin& Skin,AssetEdit::FIssue& Issue);
	void Context(Input::FRational At);
	static double Sweep(double S);
};
}
