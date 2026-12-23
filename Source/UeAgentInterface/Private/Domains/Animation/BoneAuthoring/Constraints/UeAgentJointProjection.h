#pragma once
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"

namespace UE::UAI::BoneAuthoring::RuleCompiler
{
// Shared local projection. The caller verifies the remaining coupled constraints.
inline bool ProjectJointLimits(const FConstraintProgram& Program, FRuleCandidate& State,
	TArray<FJointCoordinates>& X, double& HardError, AssetEdit::FIssue& Issue)
{
	// Re-evaluate dependent intervals after changing their drivers. Ratios in an
	// asymmetric region are contracted together, never as independent box clamps.
	for (int Pass=0;Pass<12;++Pass)
	{
		for (int B=0;B<X.Num();++B) State.SetPose(B,X[B]);
		if (!State.Evaluate(Issue)) return false;
		X=State.GetPose();
		HardError=0.;
		for (const auto& KV:State.GetIntervals())
		{
			auto& P=X[KV.Key.Bone];
			const auto& I=KV.Value;
			const double Old=ReadScalar(P,KV.Key.Component);
			const double ValueClamped=FMath::Clamp(Old,I.Lower.Get(-DBL_MAX),I.Upper.Get(DBL_MAX));
			HardError=FMath::Max(HardError,FMath::Abs(ValueClamped-Old));
			if (Old!=ValueClamped) WriteScalar(P,KV.Key.Component,ValueClamped);
		}
		for (int J=0;J<Program.Rules.Num();++J)
		{
			const auto& R=Program.Rules[J];const auto& M=State.GetRows()[J];
			if (!M.bActive) continue;
			if (M.Lower) HardError=FMath::Max(HardError,-M.LowerSlack());
			if (M.Upper) HardError=FMath::Max(HardError,-M.UpperSlack());
			if (R.Kind!=EConstraintKind::Region || M.Measured<=1.) continue;
			const double Factor=.99999/FMath::Sqrt(M.Measured);
			for (int I=0;I<R.Axes.Num();++I)
			{
				const auto& A=Program.Expressions[R.Axes[I]];
				const auto& O=Program.Expressions[R.Center[I]];
				if (A.Op!=ERuleOp::Scalar || O.Op!=ERuleOp::Constant) continue;
				auto& P=X[A.Scalar.Bone];
				const auto K=A.Scalar.Component;
				WriteScalar(P,K,O.Number+Factor*(ReadScalar(P,K)-O.Number));
			}
		}
		if (HardError<1.e-7) break;
	}
	return true;
}
}
