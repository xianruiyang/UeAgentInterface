#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionScene.h"
namespace UE::UAI::BoneAuthoring::Collision
{
using namespace Solve;
int NormalRows(Hard::FPlan &P, FGoalPose &Q, const Velocity::FDriving &D, FRational Neighbor,
               const FSceneObservation &Scene, TConstArrayView<FObservedPair> Pairs, Velocity::FObservation &Obs,
               TArray<FString> &Issues, AssetEdit::FIssue &Error)
{
	const int Initial = Obs.Hard.Rows.Num();
	for (const auto &Pair : Pairs)
	{
		const auto *W = Pair.Sample.Witnesses.FindByPredicate([&](const auto &X) {
			return !X.Allowed && X.SeparationNormal && X.SignedGap && FMath::Abs(*X.SignedGap) <= Pair.Sample.ErrorCm;
		});
		if (!W)
			continue;
		TArray<FColumn> Columns;
		if (!RelativeColumns(P, Q, Pair, *W, Columns, Error))
			return INDEX_NONE;
		FNormalDrive Drive;
		Drive.Columns = MoveTemp(Columns);
		Drive.Normal = *W->SeparationNormal;
		bool Known = true;
		TArray<TPair<int, FVector>> Material;
		TArray<double> Weights;
		for (int S = 0; S < 2; ++S)
		{
			const double Sign = S ? 1. : -1.;
			if (Pair.Candidate[S])
			{
				for (const auto &A : W->Point[S].Anchors)
				{
					const int *Bone = P.Program->Skeleton.IndexByName.Find(A.Bone);
					if (!Bone)
					{
						Known = false;
						break;
					}
					Material.Emplace(*Bone, A.Local);
					Weights.Add(Sign * A.Weight);
				}
			}
			else
			{
				auto Find = [&](FRational T) -> const FBodySample * {
					const auto *At = Scene.Times.Find(T);
					return At ? At->Dynamic.FindByPredicate(
					                [&](const auto &B) { return B.Region->Id == Pair.Sample.Id[S]; })
					          : nullptr;
				};
				if (const auto *A = Find(P.At))
				{
					const auto *B = Find(Neighbor);
					if (!B || !A->World.GetScale3D().Equals(B->World.GetScale3D(), 1.e-9))
					{
						Known = false;
						break;
					}
					const auto M = Velocity::Body(A->World, B->World, D.Seconds);
					const auto R = W->Point[S].World - A->World.GetLocation();
					Drive.ExplicitCmS += Sign * Drive.Normal.Dot(M.LinearCmS + M.AngularRadS.Cross(R));
				}
				else if (!Scene.Static.ContainsByPredicate(
				             [&](const auto &B) { return B.Region->Id == Pair.Sample.Id[S]; }))
					Known = false;
			}
		}
		TArray<FVector> Rates;
		if (Known && !Material.IsEmpty())
		{
			if (!Velocity::MaterialDrive(P, Q, D, Material, Rates, Error))
				return INDEX_NONE;
			for (int I = 0; I < Rates.Num(); ++I)
				Drive.ExplicitCmS += Weights[I] * Drive.Normal.Dot(Rates[I]);
		}
		if (!Known)
		{
			Issues.AddUnique(TEXT("One-sided drive of the observed collision material is unavailable."));
			continue;
		}
		Hard::FLinearRow Normal;
		if (!VelocityRow(Drive, Normal))
			continue;
		int Group = INDEX_NONE;
		bool Shared = true;
		for (const auto &C : Normal.A)
		{
			const int G = P.Graph.VariableGroup[C.Column];
			if (Group != INDEX_NONE && Group != G)
				Shared = false;
			Group = G;
		}
		if (!Shared)
		{
			Issues.AddUnique(TEXT("Collision normal spans unjoined influence groups."));
			continue;
		}
		auto &R = Obs.Hard.Rows.AddDefaulted_GetRef();
		R.Group = Group;
		R.Tolerance = Pair.Sample.ErrorCm;
		R.Raw = *W->SignedGap;
		R.Jacobian = MoveTemp(Normal.A);
		R.Unit = TEXT("cm");
		R.Path = MakeShared<Hard::FSource>(Hard::FSource{TEXT("collision"), Pair.Sample.Id[0].Region.ToString(), Pair.Sample.Id[1].Shape});
		Obs.Time.HardTime.Add(Drive.ExplicitCmS);
	}
	return Obs.Hard.Rows.Num() - Initial;
}
} // namespace UE::UAI::BoneAuthoring::Collision
