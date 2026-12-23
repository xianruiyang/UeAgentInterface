#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneSteps.h"
namespace UE::UAI::BoneAuthoring::Solve::Steps
{
FStored Save(const FGoalPose &P, TConstArrayView<int32> Bones)
{
	FStored S;
	S.Reserve(Bones.Num());
	for (int B : Bones)
		S.Emplace(B, P.Rules.GetPose()[B]);
	return S;
}
void Restore(FGoalPose &P, const FStored &S)
{
	for (const auto &B : S)
		P.Rules.SetPose(B.Key, B.Value);
}
bool Move(FGoalPose &P, const FInfluenceGraph &G, TConstArrayView<int32> Columns, TConstArrayView<double> X,
          double Alpha)
{
	TMap<int, FJointCoordinates> Values;
	TMap<int, FVector> Rotations;
	for (int J = 0; J < Columns.Num(); ++J)
	{
		const int K = Columns[J];
		const double H = Alpha * X[J];
		if (H == 0.)
			continue;
		const auto &V = G.Variables[K];
		const auto B = V.Field.Bone;
		if (!Values.Contains(B))
			Values.Add(B, P.Rules.GetPose()[B]);
		auto &Q = Values.FindChecked(B);
		if (V.Field.Component == EJointComponent::Orientation)
			Rotations.FindOrAdd(B, FVector::ZeroVector)[V.Axis] += H;
		else if (!Increment(V, H, G.Groups[G.VariableGroup[K]].LengthCm, Q))
			return false;
	}
	for (const auto &R : Rotations)
	{
		auto &Q = Values.FindChecked(R.Key);
		Q.Orientation = (FQuat::MakeFromRotationVector(R.Value) * Q.Orientation).GetNormalized();
	}
	for (const auto &BV : Values)
		P.Rules.SetPose(BV.Key, BV.Value);
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Solve::Steps
