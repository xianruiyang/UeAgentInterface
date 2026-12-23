#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionScene.h"
namespace UE::UAI::BoneAuthoring::Collision
{
void IncomingMotion(TArray<FObservedPair> &Pairs, const FCompiledSkeletonDefinition &Tree,
                    const FSceneObservation &Scene, FRational At, FRational Before, const FTransform &PreviousComponent,
                    const TMap<int, FTransform> &PreviousWorld)
{
	const double Seconds = At.AsDouble() - Before.AsDouble();
	if (!(Seconds > 0.))
		return;
	const auto Scale = PreviousComponent.GetScale3D();
	for (auto &Pair : Pairs)
	{
		if (!Pair.Sample.Witnesses.ContainsByPredicate(
		        [](const auto &W) { return !W.Allowed && W.SeparationNormal && W.SignedGap && *W.SignedGap < 0.; }))
			continue;
		const auto A = Pair.Shapes[0], B = Pair.Shapes[1];
		if (!A || !B)
			continue;
		Pair.RelativeVelocity = [&, A, B, Seconds, Before, At, Scale](const FWitness &W) -> TOptional<FVector> {
			FVector Relative = FVector::ZeroVector;
			for (int Side = 0; Side < 2; ++Side)
			{
				const auto &Shape = Side ? B : A;
				const auto &P = W.Point[Side];
				FVector Prev = FVector::ZeroVector;
				if (Shape->Kind == ESurface::Skin)
				{
					// Accepted body worlds have the composed UE scale; use them for point transport only when
					// component scale was uniform, otherwise keep the seed direction explicitly unobserved.
					if (!FMath::IsNearlyEqual(Scale.X, Scale.Y) || !FMath::IsNearlyEqual(Scale.Y, Scale.Z))
						return {};
					for (const auto &Anchor : P.Anchors)
					{
						const auto *Id = Tree.IndexByName.Find(Anchor.Bone);
						const auto *T = Id ? PreviousWorld.Find(*Id) : nullptr;
						if (!T)
							return {};
						Prev += T->TransformPosition(Anchor.Local) * Anchor.Weight;
					}
				}
				else if (Scene.Static.ContainsByPredicate([&](const auto &X) { return X.Region == Shape; }))
					Prev = P.World;
				else
				{
					auto Find = [&](FRational Time) -> const FBodySample * {
						const auto *F = Scene.Times.Find(Time);
						return F ? F->Dynamic.FindByPredicate([&](const auto &X) { return X.Region == Shape; })
						         : nullptr;
					};
					const auto *PrevBody = Find(Before);
					const auto *Now = Find(At);
					if (!PrevBody || !Now || !PrevBody->World.GetScale3D().Equals(Now->World.GetScale3D(), 1.e-9))
						return {};
					Prev = PrevBody->World.TransformPosition(Now->World.InverseTransformPosition(P.World));
				}
				Relative += (Side ? 1. : -1.) * (P.World - Prev) / Seconds;
			}
			return Relative;
		};
	}
}
} // namespace UE::UAI::BoneAuthoring::Collision
