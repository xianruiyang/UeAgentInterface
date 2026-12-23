#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionContact.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Math/RotationMatrix.h"

namespace UE::UAI::BoneAuthoring::Collision
{
namespace
{
FString ContactFaceTrace(const FContactFaces& Face, int Rejection)
{
	FString Text = FString::Printf(TEXT(" rejection=%d"), Rejection);
	for (int Side = 0; Side < 2; ++Side)
	{
		const auto& Shape = Face.Surface[Side];
		if (!Shape || !Shape->Faces.IsValidIndex(Face.Face[Side])) continue;
		Text += FString::Printf(TEXT(" side%d=[%s %s %s %s lod=%d face=%d]"), Side,
			*Shape->Id.Instance, *Shape->Id.Asset, *Shape->Id.Shape, *Shape->Id.Region.ToString(),
			Shape->Id.Lod, Shape->Faces[Face.Face[Side]].RenderTriangle);
	}
	return Text + FString::Printf(TEXT(" error_cm=%.9g"), Face.Error);
}

double Closest(const FVector (&P)[2][3], FVector& Delta, FVector* Pair = nullptr)
{
	FVector On[2];
	if (!AnimationSurface::FSurface::ClosestPair(P[0],P[1],On[0],On[1]))
	{
		Delta = FVector::ZeroVector;
		return TNumericLimits<double>::Max();
	}
	Delta = On[1]-On[0];
	if (Pair) { Pair[0]=On[0]; Pair[1]=On[1]; }
	return Delta.Size();
}

bool Basis(const FVector (&Points)[3], FQuat& Rotation)
{
	const FVector X = Points[1] - Points[0], Z = X.Cross(Points[2] - Points[0]);
	if (X.IsNearlyZero() || Z.IsNearlyZero())
		return false;
	Rotation = FRotationMatrix::MakeFromXZ(X, Z).ToQuat();
	return true;
}
}

void FContactFaces::SeedInfluence(const FConstraintProgram& Program, Solve::FInfluenceInputs& Influence) const
{
	TArray<int> Link;
	for (int S = 0; S < 2; ++S)
	{
		const auto& Skin = Surface[S];
		if (!Skin || Skin->Kind != ESurface::Skin || !Skin->Faces.IsValidIndex(Face[S])) continue;
		const auto V = Skin->Faces[Face[S]].Vertices;
		for (int K = 0; K < 3; ++K)
			for (const auto& Anchor : Skin->Vertices[V[K]].Anchors)
				if (Anchor.Weight > 0.)
					if (const int* Bone = Program.Skeleton.IndexByName.Find(Anchor.Bone))
						Link.AddUnique(*Bone);
	}
	if (!Link.IsEmpty()) Influence.BoneLinks.Add(MoveTemp(Link));
}

FContactFrame::FContactFrame(const Solve::Hard::FPlan& InPlan, const FSceneObservation& InScene,
                             const Solve::Follow::FAccepted& InPrevious, TConstArrayView<Solve::FGoalSample> InGoals,
                             TOptional<double> InTargetGapCm, const TMap<FRuleScalar, FJointCoordinates>* InDriveTargets)
	: Goals(InGoals), Plan(InPlan), Scene(InScene), Previous(InPrevious), TargetGapCm(InTargetGapCm),
	  DriveTargets(InDriveTargets)
{
}

const FRegionPose* FContactFrame::RigidAt(FRegionRef Shape, FRational Time, TMap<FRegionRef, FRegionPose>& Cache)
{
	auto& Rigid = Cache.FindOrAdd(Shape);
	if (Rigid.Region) return &Rigid;
	const auto Match = [&](const FBodySample& Body) { return Body.Region == Shape; };
	const auto* Frame = Scene.Times.Find(Time);
	const auto* Body = Frame ? Frame->Dynamic.FindByPredicate(Match) : nullptr;
	if (!Body) Body = Scene.Static.FindByPredicate(Match);
	FString Why;
	return Body && Rigid.Rigid(Shape, Body->World, Why) ? &Rigid : nullptr;
}

bool FContactFrame::Prepare(FContactFaces Faces, FPatch& Patch)
{
	const FVector Scale = Previous.Component.GetScale3D();
	if (!IterationBase && (!FMath::IsNearlyEqual(Scale.X, Scale.Y) || !FMath::IsNearlyEqual(Scale.Y, Scale.Z)))
		return false; // The accepted bone-world SRTs only transport LBS exactly under uniform component scale.
	Patch.Id = MoveTemp(Faces);
	double Length = TNumericLimits<double>::Max();
	for (int S = 0; S < 2; ++S)
	{
		const auto& Shape = Patch.Id.Surface[S];
		if (!Shape) return false;
		if (Shape->Kind == ESurface::Sphere || Shape->Kind == ESurface::Capsule)
		{
			if ((!TargetGapCm && (!DriveTargets || DriveTargets->IsEmpty())) || Patch.RoundSide != INDEX_NONE)
				return false;
			const auto* Before = RigidAt(Shape, IterationBase ? Plan.At : Previous.Time,
			                             IterationBase ? RigidNow : RigidBefore);
			const auto* Now = RigidAt(Shape, Plan.At, RigidNow);
			if (!Before || !Now) return false;
			Length = FMath::Min(Length, 2. * Before->Radius);
			Patch.RoundSide = S;
			continue;
		}
		if (!Shape->Faces.IsValidIndex(Patch.Id.Face[S])) return false;
		const auto Indices = Shape->Faces[Patch.Id.Face[S]].Vertices;
		if (Shape->Kind == ESurface::Skin)
		{
			for (int K = 0; K < 3; ++K)
			{
				FVector Point = FVector::ZeroVector;
				for (const auto& A : Shape->Vertices[Indices[K]].Anchors)
				{
					const int* B = Plan.Program->Skeleton.IndexByName.Find(A.Bone);
					if (IterationBase)
					{
						FTransform T;
						AssetEdit::FIssue Why;
						if (!B || !IterationBase->Rules.ReadComponentTransform(*B, T, Why)) return false;
						Point += Plan.ComponentWorld.TransformPosition(T.TransformPosition(A.Local)) * A.Weight;
						continue;
					}
					const auto* T = B ? Previous.World.Find(*B) : nullptr;
					if (!T)
						return false;
					Point += T->TransformPosition(A.Local) * A.Weight;
				}
				Patch.Before[S][K] = Point;
			}
		}
		else
		{
			const auto* Before = RigidAt(Shape, IterationBase ? Plan.At : Previous.Time,
			                             IterationBase ? RigidNow : RigidBefore);
			const auto* Now = RigidAt(Shape, Plan.At, RigidNow);
			if (!Before || !Now) return false;
			for (int K = 0; K < 3; ++K)
			{
				Patch.Before[S][K] = Before->Points[Indices[K]];
				Patch.Fixed[S][K] = Now->Points[Indices[K]];
			}
		}
		const auto& V = Patch.Before[S];
		FQuat Rotation;
		if (!Basis(V, Rotation))
			return false;
		Length = FMath::Min(Length, FMath::Max3((V[1]-V[0]).Size(), (V[2]-V[1]).Size(), (V[0]-V[2]).Size()));
	}
	// Local association scale only. The unilateral row targets zero clearance, not this radius.
	Patch.Radius = FMath::Max(8. * Patch.Id.Error, .05 * Length);
	if (Patch.RoundSide != INDEX_NONE)
		return Patch.Id.Normal.IsNormalized();
	FVector Delta;
	const double Distance = Closest(Patch.Before, Delta);
	if (Distance > Patch.Id.Error && Delta.Normalize())
		Patch.Id.Normal = Delta;
	else if (!Patch.Id.Normal.IsNormalized())
		return false;
	return true;
}

bool FContactFrame::Points(const FPatch& Patch, Solve::FGoalPose& Pose, FVector (&Now)[2][3]) const
{
	if (Patch.RoundSide != INDEX_NONE) return false;
	for (int S = 0; S < 2; ++S)
		if (!Vertices(Patch, S, Patch.Id.Face[S], Pose, Now[S])) return false;
	return true;
}

bool FContactFrame::Vertices(const FPatch& Patch, int S, int Face, Solve::FGoalPose& Pose, FVector (&Out)[3],
	const FTransform* World) const
{
		const auto& Shape = *Patch.Id.Surface[S];
		const auto Index = Shape.Faces[Face].Vertices;
		for (int K = 0; K < 3; ++K)
		{
			if (Shape.Kind != ESurface::Skin)
			{
				Out[K] = RigidNow.FindChecked(Patch.Id.Surface[S]).Points[Index[K]];
				continue;
			}
			FVector Point = FVector::ZeroVector;
			for (const auto& A : Shape.Vertices[Index[K]].Anchors)
			{
				const int* B = Plan.Program->Skeleton.IndexByName.Find(A.Bone);
				FTransform Transform;
				AssetEdit::FIssue Why;
				if (!B || !Pose.Rules.ReadComponentTransform(*B, Transform, Why))
					return false;
				Point += Transform.TransformPosition(A.Local) * A.Weight;
			}
		Out[K] = (World ? *World : Plan.ComponentWorld).TransformPosition(Point);
		}
	return true;
}

bool FContactFrame::MeasureRound(const FPatch& Patch, int Face, Solve::FGoalPose& Pose, FVector& Normal,
                                 double& Gap, FWitness* Support) const
{
	const int RoundSide = Patch.RoundSide;
	const int MeshSide = 1 - RoundSide;
	FVector Triangle[3], Axis, Surface;
	if (!Vertices(Patch, MeshSide, Face, Pose, Triangle))
		return false;
	const auto& Round = RigidNow.FindChecked(Patch.Id.Surface[RoundSide]);
	const double Distance = ClosestRoundAxisToTriangle(Round, Triangle, Axis, Surface);
	if (Distance <= Patch.Id.Error || !FMath::IsFinite(Distance))
		return false;
	const FVector Radial = (Surface - Axis) / Distance;
	Normal = RoundSide == 0 ? Radial : -Radial;
	Gap = Distance - Round.Radius;
	if (Support)
	{
		*Support = FWitness{};
		Support->Point[RoundSide].World = Axis + Radial * Round.Radius;
		auto& Point = Support->Point[MeshSide];
		Point.World = Surface;
		const auto& Shape = *Patch.Id.Surface[MeshSide];
		if (Shape.Kind == ESurface::Skin)
		{
			const auto Indices = Shape.Faces[Face].Vertices;
			const FVector Bary = AnimationSurface::FSurface::Barycentric(Triangle[0], Triangle[1], Triangle[2], Surface);
			for (int K = 0; K < 3; ++K)
				if (Bary[K] > 0.)
					for (const auto& A : Shape.Vertices[Indices[K]].Anchors)
						Point.Anchors.Add({A.Bone, A.Local, A.Weight * Bary[K]});
		}
	}
	return true;
}

bool FContactFrame::Measure(const FPatch& Patch, Solve::FGoalPose& Pose, FVector& Normal,
                            double& Gap, FWitness* Support, bool Approaching, bool* IndeterminateSide) const
{
	if (Patch.RoundSide != INDEX_NONE)
		return MeasureRound(Patch, Patch.Id.Face[1 - Patch.RoundSide], Pose, Normal, Gap, Support) &&
		       (Approaching || Gap <= Patch.Radius);
	FVector Now[2][3];
	FQuat Before, After;
	if (!Points(Patch, Pose, Now) || !Basis(Patch.Before[1], Before) || !Basis(Now[1], After))
		return false;
	Normal = (After * Before.Inverse()).RotateVector(Patch.Id.Normal);
	// Once the finite features slide apart their old tangent must not restrict the new free motion.
	FVector Separation, PointsOnFace[2];
	const double Distance = Closest(Now, Separation, PointsOnFace);
	if (Distance == TNumericLimits<double>::Max()) return false;
	if (IndeterminateSide) *IndeterminateSide = FMath::Abs(Separation.Dot(Normal)) <= Patch.Id.Error;
	if (Distance > Patch.Radius && (!Approaching || Separation.Dot(Normal) < 0.))
		return false;
	if (Distance > Patch.Id.Error && Separation.Dot(Normal) >= 0.)
	{
		// On the separated incoming side follow the true closest features as the contact rolls.
		// The old plane is only needed on a crossing, where the open faces have no signed distance.
		Normal = Separation / Distance;
		Gap = Distance;
		if (Support)
			for (int S = 0; S < 2; ++S)
			{
				const auto& Shape = *Patch.Id.Surface[S];
				const auto Indices = Shape.Faces[Patch.Id.Face[S]].Vertices;
				auto& Point = Support->Point[S];
				Point.World = PointsOnFace[S];
				if (Shape.Kind != ESurface::Skin)
					continue;
				const FVector Bary = AnimationSurface::FSurface::Barycentric(
					Now[S][0], Now[S][1], Now[S][2], Point.World);
				for (int K = 0; K < 3; ++K)
					if (Bary[K] > 0.)
						for (const auto& A : Shape.Vertices[Indices[K]].Anchors)
							Point.Anchors.Add({A.Bone, A.Local, A.Weight * Bary[K]});
			}
		return true;
	}
	int K[2] = {};
	for (int S = 0; S < 2; ++S)
		for (int I = 1; I < 3; ++I)
			if ((S ? -1. : 1.) * Normal.Dot(Now[S][I] - Now[S][K[S]]) > 0.)
				K[S] = I;
	Gap = Normal.Dot(Now[1][K[1]] - Now[0][K[0]]);
	if (Support)
		for (int S = 0; S < 2; ++S)
		{
			const auto& Shape = *Patch.Id.Surface[S];
			const auto Face = Shape.Faces[Patch.Id.Face[S]];
			Support->Point[S].World = Now[S][K[S]];
			Support->Point[S].Anchors = Shape.Vertices[Face.Vertices[K[S]]].Anchors;
		}
	return true;
}

void FContactFrame::Seed(TConstArrayView<FContactFaces> Accepted, Solve::FGoalPose& Pose)
{
	for (const auto& Id : Accepted)
	{
		FPatch Patch;
		double Gap;
		FVector Normal;
		if (Prepare(Id, Patch) && (Id.PressureWeight > 0. || Measure(Patch, Pose, Normal, Gap)))
		{
			const int Index = Contacts.Add(MoveTemp(Patch));
			if (Id.PressureWeight > 0.) Arm(Index, Id.RestGap, Id.PressureWeight, TargetGapCm.Get(0.) > 0. && Id.AimsForGap);
		}
	}
}

void FContactFrame::SetIterationBase(Solve::FGoalPose& Pose)
{
	if (!IterationBase)
		IterationBase = MakeUnique<Solve::FGoalPose>(Pose.Program);
	for (int B = 0; B < Pose.Rules.GetPose().Num(); ++B)
		IterationBase->Rules.SetPose(B, Pose.Rules.GetPose()[B]);
	Contacts.RemoveAll([&](FPatch& Patch)
	{
		if (Patch.RoundSide != INDEX_NONE)
		{
			double Gap;
			return !Measure(Patch, Pose, Patch.Id.Normal, Gap, nullptr, true) ||
			       Gap > Patch.Radius + TargetGapCm.Get(0.);
		}
		FVector Now[2][3], Delta;
		if (!Points(Patch, Pose, Now)) return true;
		const double Distance = Closest(Now, Delta);
		if (Distance > Patch.Id.Error)
		{
			FQuat Before, After;
			if (!Basis(Patch.Before[1], Before) || !Basis(Now[1], After)) return true;
			const FVector Transported = (After * Before.Inverse()).RotateVector(Patch.Id.Normal);
			if (Distance > Patch.Radius && Delta.Dot(Transported) < 0.) return true;
			Patch.Id.Normal = Delta.GetSafeNormal();
		}
		else
		{
			FVector Normal;
			double Gap;
			if (!Measure(Patch, Pose, Normal, Gap)) return true;
			Patch.Id.Normal = Normal;
		}
		for (int S = 0; S < 2; ++S)
			for (int K = 0; K < 3; ++K)
				Patch.Before[S][K] = Now[S][K];
		return false;
	});
}

void FContactFrame::SetNativeSpan(const Solve::Follow::FAccepted& Start, TConstArrayView<FContactFaces> Faces)
{
	// The native interval starts on a published grid key. Later internal hard-limit events
	// and accepted iterations may update their own support faces, never this reference.
	FContactFrame Original(Plan, Scene, Start, {}, TargetGapCm, DriveTargets);
	NativeStartWorld = Start.World;
	NativeStartTime = Start.Time;
	for (const auto& Face : Faces)
	{
		FNativePatch Native;
		if (!Original.Prepare(Face,Native.Patch)) continue;
		auto& Patch = Native.Patch;
		if (Patch.RoundSide != INDEX_NONE)
		{
			const int MeshSide = 1 - Patch.RoundSide;
			const auto& Round = Original.RigidBefore.FindChecked(Patch.Id.Surface[Patch.RoundSide]);
			const auto& Triangle = Patch.Before[MeshSide];
			FVector SkinPoint;
			const double Distance = ClosestRoundAxisToTriangle(Round, Triangle, Native.RoundAxisStart, SkinPoint);
			Native.Gap = Distance - Round.Radius;
			if (!FMath::IsFinite(Distance) || Distance <= Face.Error ||
			    Native.Gap > Patch.Radius + TargetGapCm.Get(0.)) continue;
			const FVector Axis = Round.Ends[1] - Round.Ends[0];
			if (!Axis.IsNearlyZero())
				Native.RoundAxisFraction = FMath::Clamp(Axis.Dot(Native.RoundAxisStart - Round.Ends[0]) / Axis.SizeSquared(), 0., 1.);
			Native.RoundRadiusStart = Round.Radius;
			Native.Normal = (SkinPoint - Native.RoundAxisStart) * (MeshSide == 1 ? 1. / Distance : -1. / Distance);
			Native.Weights[MeshSide] =
				AnimationSurface::FSurface::Barycentric(Triangle[0], Triangle[1], Triangle[2], SkinPoint);
			NativePatches.Add(MoveTemp(Native));
			continue;
		}
		FVector Delta, On[2];
		Native.Gap = Closest(Patch.Before,Delta,On);
		if (Native.Gap > Patch.Radius) continue;
		Native.Normal = Native.Gap > Face.Error ? Delta/Native.Gap : Patch.Id.Normal;
		for (int S = 0; S < 2; ++S)
		{
			const auto& V = Patch.Before[S];
			Native.Weights[S] = AnimationSurface::FSurface::Barycentric(V[0],V[1],V[2],On[S]);
		}
		NativePatches.Add(MoveTemp(Native));
	}
	for (auto& Item : Original.RigidNow)
		if (!RigidNow.Contains(Item.Key)) RigidNow.Add(Item.Key,MoveTemp(Item.Value));
}

void FContactFrame::RecordBlockingFace(const FObservedPair& Pair, Solve::FGoalPose& Mid, Solve::FGoalPose& End,
	const FTransform& MidWorld, FRational MidTime, const FMiddleLocal& Blend)
{
	if (!CollectArcCuts || !Plan.Graph.Groups.IsValidIndex(CutGroup) || !Pair.Sample.Complete) return;
	const auto* Incoming = NativePatches.FindByPredicate([&](const FNativePatch& X){return X.Patch.Id.Pair == Pair.ScenePair;});
	if (!Incoming) return;
	int Existing = 0;
	const bool Middle = bool(Blend);
	for (const auto& C : ArcCuts) Existing += C.Pair == Pair.ScenePair && C.Group == CutGroup && C.Middle == Middle;
	if (Existing >= 2) return;
	const FWitness* Hit = nullptr;
	for (const auto& W : Pair.Sample.Witnesses)
		if (!W.Allowed && W.Kind == EFeature::Crossing && W.Measure > Pair.Sample.ErrorCm &&
			(!Hit || W.Measure > Hit->Measure))
			Hit = &W;
	if (!Hit) return;
	const FIntPoint Faces(Hit->Point[0].Triangle,Hit->Point[1].Triangle);
	if (ArcCuts.ContainsByPredicate([&](const auto& C){return C.Pair == Pair.ScenePair && C.Faces == Faces && C.Group == CutGroup && C.Middle == Middle;})) return;
	FVector N;
	if (Incoming->Patch.RoundSide != INDEX_NONE)
	{
		if (!Hit->SignedGap || !Hit->SeparationNormal) return;
		N = *Hit->SeparationNormal;
	}
	else
	{
		auto BodyAt = [&](FRegionRef Shape,FRational At) -> const FBodySample* {
			auto IsShape = [&](const FBodySample& Body){return Body.Region == Shape;};
			if (const auto* Frame = Scene.Times.Find(At))
				if (const auto* Body = Frame->Dynamic.FindByPredicate(IsShape)) return Body;
			return Scene.Static.FindByPredicate(IsShape);
		};
		FVector Start[2] = {FVector::ZeroVector,FVector::ZeroVector}, Normals[2];
		for (int S = 0; S < 2; ++S)
		{
			const auto& Shape = Pair.Shapes[S];
			if (!Shape) return;
			const auto& P = Hit->Point[S];
			const int F = Shape->Faces.IndexOfByPredicate([&](const auto& Face){return Face.RenderTriangle == P.Triangle;});
			if (F == INDEX_NONE) return;
			FVector Tri[3];
			if (Shape->Kind == ESurface::Skin)
			{
				if (!Vertices(Incoming->Patch,S,F,Mid,Tri,&MidWorld)) return;
				for (const auto& Anchor : P.Anchors)
				{
					const auto* B = Plan.Program->Skeleton.IndexByName.Find(Anchor.Bone);
					const auto* T = B ? NativeStartWorld.Find(*B) : nullptr;
					if (!T) return;
					Start[S] += T->TransformPosition(Anchor.Local)*Anchor.Weight;
				}
			}
			else
			{
				const auto* Before = BodyAt(Shape,NativeStartTime);
				const auto* At = BodyAt(Shape,MidTime);
				FRegionPose WorldShape;
				FString Why;
				if (!Before || !At || !WorldShape.Rigid(Shape,At->World,Why)) return;
				Start[S] = Before->World.TransformPosition(At->World.InverseTransformPosition(P.World));
				const auto V = Shape->Faces[F].Vertices;
				for (int K = 0; K < 3; ++K) Tri[K] = WorldShape.Points[V[K]];
			}
			Normals[S] = (Tri[1]-Tri[0]).Cross(Tri[2]-Tri[0]).GetSafeNormal();
		}
		const auto Before = Start[1]-Start[0];
		// The real intersection gives no open-surface depth. Use only an observed
		// incoming side and the tangent of the blocking triangle for this direction.
		N = FMath::Abs(Normals[0].Dot(Before)) > FMath::Abs(Normals[1].Dot(Before)) ? Normals[0] : Normals[1];
		if (N.Dot(Before) < 0.) N *= -1.;
		if (N.Dot(Before) <= Pair.Sample.ErrorCm) return;
	}
	if (ArcCuts.ContainsByPredicate([&](const auto& C){
		return C.Pair == Pair.ScenePair && C.Group == CutGroup && C.Middle == Middle && C.Normal.Dot(N) > .98; })) return;
	TArray<FColumn> MidColumns;
	AssetEdit::FIssue Why;
	if (!RelativeColumns(Plan,Mid,Pair,*Hit,MidColumns,Why,&MidWorld)) return;
	FArcCut Cut{Pair.ScenePair,Faces,N,CutGroup,Middle};
	const auto& Group = Plan.Graph.Groups[CutGroup];
	if (!Middle)
	{
		for (const auto& C : MidColumns)
		{
			const double A = N.Dot(C.Relative);
			if (Plan.Graph.VariableGroup[C.Variable] == CutGroup && FMath::Abs(A) > 1.e-8)
				Cut.Gradient.Emplace(C.Variable,A);
		}
		if (!Cut.Gradient.IsEmpty()) ArcCuts.Add(MoveTemp(Cut));
		return;
	}
	// Differentiate only the local SRT blend. Existing LBS columns already carry
	// the entire hierarchy from a middle-frame joint to the two material points.
	constexpr double H = 1.e-5;
	for (const int K : Group.Variables)
	{
		const auto& V = Plan.Graph.Variables[K];
		const int B = V.Field.Bone;
		if (!MidColumns.ContainsByPredicate([&](const FColumn& C){return Plan.Graph.Variables[C.Variable].Field.Bone == B;})) continue;
		auto Plus = End.Rules.GetPose()[B];
		auto Minus = Plus;
		FJointCoordinates QPlus, QMinus;
		if (!Solve::Increment(V,H,Group.LengthCm,Plus) || !Solve::Increment(V,-H,Group.LengthCm,Minus) ||
			!Blend(B,Plus,QPlus) || !Blend(B,Minus,QMinus)) return;
		double A = 0.;
		for (const auto& C : MidColumns)
		{
			const auto& U = Plan.Graph.Variables[C.Variable];
			if (U.Field.Bone == B)
				A += N.Dot(C.Relative)*Solve::Follow::Difference(U,QPlus,QMinus,Group.LengthCm)/(2.*H);
		}
		if (FMath::IsFinite(A) && FMath::Abs(A)>1.e-8) Cut.Gradient.Emplace(K,A);
	}
	if (!Cut.Gradient.IsEmpty()) ArcCuts.Add(MoveTemp(Cut));
}

bool FContactFrame::SeedNearest(TConstArrayView<FObservedPair> Pairs, Solve::FGoalPose& Pose, AssetEdit::FIssue& Issue)
{
	check(Contacts.IsEmpty());
	if (TargetGapCm || HasDrive())
		ReadMaterialTarget(Pose);
	for (const auto& Pair : Pairs)
	{
		if (!Pair.Sample.Complete || !Pair.Shapes[0] || !Pair.Shapes[1]) continue;
		const auto* W = Pair.Sample.Witnesses.FindByPredicate([](const auto& X) {
			return (X.Kind == EFeature::Nearest || X.Kind == EFeature::Touch) &&
			       !X.Allowed && X.SignedGap && X.SeparationNormal;
		});
		if (!W) continue;
		FContactFaces Id;
		Id.Normal = *W->SeparationNormal;
		Id.Error = Pair.Sample.ErrorCm;
		Id.Pair = Pair.ScenePair;
		for (int S = 0; S < 2; ++S)
		{
			Id.Surface[S] = Pair.Shapes[S];
			Id.Face[S] = Id.Surface[S]->Faces.IndexOfByPredicate([&](const auto& F){return F.RenderTriangle == W->Point[S].Triangle;});
		}
		FPatch Patch;
		if (Prepare(MoveTemp(Id), Patch) && *W->SignedGap <= TargetGapCm.Get(0.) + Patch.Radius)
			Contacts.Add(MoveTemp(Patch));
	}
	TArray<FConstraint> Rows;
	Linearize(Pose, Rows);
	TSet<int> Closing, Support;
	Solve::FGoalEvaluation Measured;
	if (!Classify(Pose, Rows, Measured, Closing, Support, Issue)) return false;
	Contacts.RemoveAll([&](const FPatch& Patch) { return !Pressure.Contains(Patch.Id.Pair); });
	return true;
}

bool FContactFrame::Discover(TConstArrayView<FObservedPair> Pairs, Solve::FGoalPose& Pose)
{
	const int Before = Contacts.Num();
	for (const auto& Pair : Pairs)
	{
		if (!Pair.Sample.Complete || !Pair.Shapes[0] || !Pair.Shapes[1])
			continue;
		// Keep the most violated incoming separating plane for each region pair. Other crossings
		// remain in the exact acceptance measurement and can supply new features at the next iteration.
		TOptional<FPatch> Best;
		double Worst = -Pair.Sample.ErrorCm;
		for (const auto& W : Pair.Sample.Witnesses)
		{
			const bool Round = W.SignedGap && W.SeparationNormal &&
				(Pair.Shapes[0]->Kind == ESurface::Sphere || Pair.Shapes[0]->Kind == ESurface::Capsule ||
				 Pair.Shapes[1]->Kind == ESurface::Sphere || Pair.Shapes[1]->Kind == ESurface::Capsule);
			if (W.Allowed || W.Kind != EFeature::Crossing || (W.SignedGap && !Round))
				continue;
			FContactFaces Id;
			if (Round) Id.Normal = *W.SeparationNormal;
			Id.Error = Pair.Sample.ErrorCm;
			Id.Pair = Pair.ScenePair;
			for (int S = 0; S < 2; ++S)
			{
				Id.Surface[S] = Pair.Shapes[S];
				Id.Face[S] = Pair.Shapes[S]->Faces.IndexOfByPredicate([&](const auto& F) {
					return F.RenderTriangle == W.Point[S].Triangle;
				});
			}
			if (Contacts.ContainsByPredicate([&](const FPatch& P) {
				return P.Id.Surface[0] == Id.Surface[0] && P.Id.Surface[1] == Id.Surface[1] &&
				       P.Id.Face[0] == Id.Face[0] && P.Id.Face[1] == Id.Face[1];
			}))
				continue;
			FPatch Patch;
			FVector Normal;
			double Gap;
			if (Prepare(MoveTemp(Id), Patch) && Measure(Patch, Pose, Normal, Gap) && Gap < Worst)
			{
				Worst = Gap;
				Best = MoveTemp(Patch);
			}
		}
		if (Best)
			Contacts.Add(MoveTemp(*Best));
	}
	return Before != Contacts.Num();
}

void FContactFrame::Linearize(Solve::FGoalPose& Pose, TArray<FConstraint>& Out, bool Approaching) const
{
	for (const auto& Patch : Contacts)
	{
		FConstraint Row;
		Row.Error = Patch.Id.Error;
		Row.Radius = Patch.Radius;
		Row.Patch = &Patch - Contacts.GetData();
		FWitness W;
		if (!Measure(Patch, Pose, Row.Normal, Row.Gap, &W, Approaching))
			continue;
		FObservedPair Pair;
		for (int S = 0; S < 2; ++S)
			Pair.Candidate[S] = Patch.Id.Surface[S]->Kind == ESurface::Skin;
		AssetEdit::FIssue Why;
		Row.Feature = Patch.Id;
		Row.Material = MoveTemp(W);
		if (RelativeColumns(Plan, Pose, Pair, Row.Material, Row.Columns, Why) && !Row.Columns.IsEmpty())
			Out.Add(MoveTemp(Row));
	}
}

bool FContactFrame::Classify(Solve::FGoalPose& Pose, TConstArrayView<FConstraint> Rows,
	Solve::FGoalEvaluation& Measured, TSet<int>& Closing, TSet<int>& Support, AssetEdit::FIssue& Issue, bool Refresh)
{
	if (Goals.IsEmpty() && (!DriveTargets || DriveTargets->IsEmpty())) return true;
	TArray<Solve::FGoalQuery> Queries;
	for (int I = 0; I < Goals.Num(); ++I)
	{
		const int Id = I + Plan.Samples.Num();
		Queries.Add({&Plan.Graph.Goals[Id], &Plan.Graph.Layout[Id], &Goals[I], Id});
	}
	if (!Queries.IsEmpty() &&
		!Solve::EvaluateQueries(Plan.Graph, Pose, Plan.ComponentWorld, Queries, true, Measured, Issue))
		return false;
	ReleaseSeparating(Pose);
	TSet<FIntPoint> Active;
	for (const auto& Contact : Rows)
	{
		if (Contact.Gap > TargetGapCm.Get(0.) + Contact.Radius) continue;
		const FIntPoint Pair = Contact.Feature.Pair;
		const bool Inherited = Pressure.Contains(Pair);
		const auto Intent = NormalIntent(Contact);
		if (Intent && (Inherited ? *Intent > Contact.Error : *Intent >= -Contact.Error)) continue;
		if (TargetGapCm && *TargetGapCm > 0. && !Inherited && Intent &&
		    Contact.Gap + *Intent > *TargetGapCm + Contact.Error) continue;
		double Weight = 0.;
		if (DriveTargets && Intent && *Intent < -Contact.Error)
			for (const auto& Column : Contact.Columns)
				if (DriveTargets->Contains(Plan.Graph.Variables[Column.Variable].Field))
				{
					Weight = 1.;
					break;
				}
		TArray<int> Stationary;
		for (const auto& R : Measured.Rows)
		{
			const int Sample = R.Goal - Plan.Samples.Num();
			if (!AuthoredAdvance.IsValidIndex(Sample)) continue;
			const auto& Advance = AuthoredAdvance[Sample];
			double NormalMotion = 0.;
			bool Touches = false;
			for (const auto& A : R.Columns)
				if (const auto* Col = Contact.Columns.FindByPredicate([&](const FColumn& C) { return C.Variable == A.Variable; }))
				{
					const double Normal = Contact.Normal.Dot(Col->Relative);
					if (FMath::Abs(Normal) < 1.e-9 || A.Motion.IsNearlyZero()) continue;
					Touches = true;
					NormalMotion += Normal * A.Motion.Dot(Advance) / A.Motion.SizeSquared();
				}
			if (Touches && Advance.IsNearlyZero()) Stationary.Add(R.Goal);
			else if (NormalMotion < -1.e-8 && R.Error.Dot(Advance) < -R.Tolerance)
			{
				Closing.Add(R.Goal);
				Weight = FMath::Max(Weight, R.Weight);
			}
		}
		if (Weight > 0.)
		{
			Arm(Contact.Patch, Contact.Gap, Weight, Intent && *Intent < -Contact.Error);
			// The closest material can lie on an adjacent face. Its own loading
			// direction decides whether this new support can assume pressure.
			if (!Inherited && ReleaseSeparating(Pose,&Pair)) continue;
			for (int Goal : Stationary) Support.Add(Goal);
			Active.Add(Pair);
		}
		else if (Inherited && TargetGapCm.Get(0.) > 0. && !Stationary.IsEmpty())
		{
			for (int Goal : Stationary) Support.Add(Goal);
			Active.Add(Pair);
		}
	}
	if (Refresh)
		for (auto It = Pressure.CreateIterator(); It; ++It)
			if (!Active.Contains(It.Key())) It.RemoveCurrent();
	return true;
}

void FContactFrame::Arm(int Index, double Gap, double Weight, bool Inward)
{
	if (!Contacts.IsValidIndex(Index)) return;
	const auto& P = Contacts[Index];
	if (P.Id.Pair.X == INDEX_NONE) return;
	auto& Patches = Pressure.FindOrAdd(P.Id.Pair);
	const bool Multiple = TargetGapCm.IsSet() || (DriveTargets && !DriveTargets->IsEmpty());
	for (auto& Existing : Patches)
	{
		const bool SameFaces = Existing.Patch.Id.Face[0] == P.Id.Face[0] && Existing.Patch.Id.Face[1] == P.Id.Face[1];
		const bool Nearby = (P.RoundSide == 0 || Existing.Faces[0].Contains(P.Id.Face[0])) &&
		                    (P.RoundSide == 1 || Existing.Faces[1].Contains(P.Id.Face[1])) &&
		                    Existing.Patch.Id.Normal.Dot(P.Id.Normal) >= .98;
		if (!Multiple || SameFaces || Nearby)
		{
			Existing.Patch.Id.PressureWeight = FMath::Max(Weight, Existing.Patch.Id.PressureWeight);
			Existing.Patch.Id.AimsForGap |= Inward;
			return;
		}
	}
	auto& Hold = Patches.AddDefaulted_GetRef();
	Hold.Patch = P;
	Hold.Patch.Id.RestGap = FMath::Max(0., Gap);
	Hold.Patch.Id.PressureWeight = Weight;
	Hold.Patch.Id.AimsForGap = Inward;
	// Refit only this material face and its edge neighbours. A true closest point may
	// transfer across an edge without accumulating a tangential spring on the old triangle.
	for (int S = 0; S < 2; ++S) FindNeighbours(Hold,S);
}
void FContactFrame::FindNeighbours(FPressure& Hold, int S) const
{
		const auto& Shape = *Hold.Patch.Id.Surface[S];
		const int Face = Hold.Patch.Id.Face[S];
		auto& Faces = Hold.Faces[S];
		Faces.Reset();
		if (!Shape.Faces.IsValidIndex(Face)) return;
		const auto Base = Shape.Faces[Face].Vertices;
		Faces.Add(Face);
		for (int J = 0; J < Shape.Faces.Num(); ++J)
		{
			if (Face == J) continue;
			const auto Vs = Shape.Faces[J].Vertices;
			int Common = 0;
			for (int K = 0; K < 3; ++K)
				for (int I = 0; I < 3; ++I)
					if (Vs[K] == Base[I] ||
						(Shape.Vertices[Vs[K]].Weld != INDEX_NONE && Shape.Vertices[Vs[K]].Weld == Shape.Vertices[Base[I]].Weld))
					{ ++Common; break; }
			if (Common == 2) Faces.Add(J);
		}
}

TOptional<double> FContactFrame::NormalIntent(const FConstraint& Constraint) const
{
	FVector Delta;
	if (MaterialTarget && MaterialDisplacement(Constraint,*MaterialTarget,Delta))
		return Constraint.Normal.Dot(Delta);
	return {};
}

bool FContactFrame::ReleaseSeparating(Solve::FGoalPose& Pose,const FIntPoint* OnlyPair)
{
	if (!MaterialTarget || Pressure.IsEmpty()) return false;
	TArray<FConstraint> Current;
	PressureRows(Pose,Current,false,true,OnlyPair);
	bool Removed = false;
	for (const auto& R : Current)
	{
		const auto Delta = NormalIntent(R);
		if (!Delta || *Delta <= R.Error) continue;
		// A different face on these two regions can carry pressure only after
		// Classify measures that face's own inward drive. Contacts retains the
		// unilateral separation row for the material that is unloading.
		if (auto* Patches = Pressure.Find(R.Feature.Pair))
		{
			const int Released = Patches->RemoveAll([&](const FPressure& P) {
				return P.Patch.Id.Face[0] == R.PressureFaces.X && P.Patch.Id.Face[1] == R.PressureFaces.Y;
			});
			if (Patches->IsEmpty()) Pressure.Remove(R.Feature.Pair);
			ReleasedMaterials += Released;
			Removed |= Released > 0;
		}
	}
	return Removed;
}

void FContactFrame::PressureRows(Solve::FGoalPose& Pose, TArray<FConstraint>& Rows, bool Derivatives,
	bool MaterialOnly,const FIntPoint* OnlyPair) const
{
	const bool NeedWitness = Derivatives || MaterialOnly;
	for (const auto& Item : Pressure)
	{
		if (OnlyPair && Item.Key != *OnlyPair) continue;
		for (const auto& Hold : Item.Value)
		{
			const auto& P = Hold.Patch;
			struct FTriangle { FVector Points[3]; int Face; };
			TArray<FTriangle, TInlineAllocator<4>> Tri[2];
			if (P.RoundSide == INDEX_NONE)
				for (int S = 0; S < 2; ++S)
					for (int Face : Hold.Faces[S])
					{
						FTriangle T;
						T.Face = Face;
						if (Vertices(P, S, Face, Pose, T.Points)) Tri[S].Add(T);
					}
			FConstraint Row;
			Row.Feature = P.Id;
			Row.PressureFaces = FIntPoint(P.Id.Face[0], P.Id.Face[1]);
			Row.Error = P.Id.Error;
			Row.Radius = P.Radius;
			Row.Gap = TNumericLimits<double>::Max();
			FWitness Witness;
			if (P.RoundSide != INDEX_NONE)
			{
				const int MeshSide = 1 - P.RoundSide;
				for (int Face : Hold.Faces[MeshSide])
				{
					double Gap;
					FVector Normal;
					FWitness Candidate;
					if (!MeasureRound(P, Face, Pose, Normal, Gap, NeedWitness ? &Candidate : nullptr) || Gap >= Row.Gap)
						continue;
					Row.Gap = Gap;
					Row.Normal = Row.Feature.Normal = Normal;
					Row.Feature.Face[MeshSide] = Face;
					Witness = MoveTemp(Candidate);
				}
			}
			for (const auto& A : Tri[0])
				for (const auto& B : Tri[1])
				{
					if (Row.Gap <= Row.Error) break;
					if (P.Id.Surface[0]->Kind == ESurface::Skin && P.Id.Surface[1]->Kind == ESurface::Skin &&
						P.Id.Surface[0]->Id.Instance == P.Id.Surface[1]->Id.Instance)
					{
						bool Shared = false;
						const auto& S = *P.Id.Surface[0]; const auto& T = *P.Id.Surface[1];
						for (int I = 0; I < 3; ++I) for (int J = 0; J < 3; ++J)
						{
							const auto& VA = S.Vertices[S.Faces[A.Face].Vertices[I]];
							const auto& VB = T.Vertices[T.Faces[B.Face].Vertices[J]];
							Shared |= VA.Id == VB.Id || (VA.Weld != INDEX_NONE && VA.Weld == VB.Weld);
						}
						if (Shared) continue;
					}
					FVector Now[2][3], On[2], Delta;
					for (int K = 0; K < 3; ++K) { Now[0][K] = A.Points[K]; Now[1][K] = B.Points[K]; }
					const double D = Closest(Now, Delta, On);
					if (D >= Row.Gap) continue;
					Row.Gap = D;
					Row.Feature.Face[0] = A.Face;
					Row.Feature.Face[1] = B.Face;
					FQuat Before, After;
					Row.Normal = D > Row.Error ? Delta / D :
						(Basis(P.Before[1], Before) && Basis(Tri[1][0].Points, After)
						 ? (After * Before.Inverse()).RotateVector(P.Id.Normal) : P.Id.Normal);
					Row.Feature.Normal = Row.Normal;
					if (!NeedWitness) continue;
					for (int S = 0; S < 2; ++S)
					{
						const auto& Shape = *P.Id.Surface[S];
						auto& W = Witness.Point[S];
						W.World = On[S];
						W.Anchors.Reset();
						if (Shape.Kind != ESurface::Skin) continue;
						const auto V = Shape.Faces[Row.Feature.Face[S]].Vertices;
						const FVector Bary = AnimationSurface::FSurface::Barycentric(Now[S][0],Now[S][1],Now[S][2],On[S]);
						for (int K = 0; K < 3; ++K)
							if (Bary[K] > 0.)
								for (const auto& Anchor : Shape.Vertices[V[K]].Anchors)
									W.Anchors.Add({Anchor.Bone, Anchor.Local, Bary[K] * Anchor.Weight});
					}
				}
			if (Row.Gap == TNumericLimits<double>::Max()) continue;
			if (Derivatives)
			{
				FObservedPair Pair;
				for (int S = 0; S < 2; ++S) Pair.Candidate[S] = P.Id.Surface[S]->Kind == ESurface::Skin;
				AssetEdit::FIssue Why;
				if (!RelativeColumns(Plan, Pose, Pair, Witness, Row.Columns, Why)) continue;
			}
			if (NeedWitness) Row.Material = MoveTemp(Witness);
			if (P.Id.AimsForGap) Row.TargetGapCm = TargetGapCm;
			Rows.Add(MoveTemp(Row));
		}
	}
}

bool FContactFrame::PreservesPressure(Solve::FGoalPose& Pose) const
{
	TArray<FConstraint> Rows;
	PressureRows(Pose, Rows);
	if (const auto* C = Rows.FindByPredicate([](const FConstraint& R) { return R.Gap > R.OpeningLimit(); }))
	{
		LastBlocked = FString::Printf(TEXT("opening %s/%s[%d,%d] %.5g>%.5g"), *C->Feature.Surface[0]->Id.Region.ToString(),
			*C->Feature.Surface[1]->Id.Region.ToString(),C->Feature.Face[0],C->Feature.Face[1],C->Gap,C->OpeningLimit());
		if (UE_LOG_ACTIVE(LogUaiBoneCollisionWitness, Verbose)) LastBlocked += ContactFaceTrace(C->Feature, ++TraceRejections);
		return false;
	}
	if (const auto* C = Rows.FindByPredicate([](const FConstraint& R) {
		return R.TargetGapCm.Get(0.) > 0. && R.Gap + R.Error < R.ClearanceFloor();
	}))
	{
		LastBlocked = FString::Printf(TEXT("clearance %s/%s[%d,%d] %.5g<%.5g"),
			*C->Feature.Surface[0]->Id.Region.ToString(), *C->Feature.Surface[1]->Id.Region.ToString(),
			C->Feature.Face[0], C->Feature.Face[1], C->Gap, C->ClearanceFloor());
		if (UE_LOG_ACTIVE(LogUaiBoneCollisionWitness, Verbose)) LastBlocked += ContactFaceTrace(C->Feature, ++TraceRejections);
		return false;
	}
	return true;
}
void FContactFrame::ReadMaterialTarget(Solve::FGoalPose& Incoming)
{
	MaterialTarget.Reset();
	MaterialCorrections.Reset();
	LocalMaterialBones.Reset();
	const auto& Tree = Plan.Program->Skeleton;
	const int Offset = Plan.Samples.Num();
	struct FChannels { int Position = INDEX_NONE, Orientation = INDEX_NONE; };
	TMap<int,FChannels> Markers;
	constexpr int Ambiguous = -2;
	for (int I = 0; I < Goals.Num(); ++I)
	{
		const auto& G = Plan.Graph.Goals[Offset+I];
		if (G.Weight <= 0. || !G.Axes || G.Channel == Solve::EGoalChannel::Scale) continue;
		auto& Marker = Markers.FindOrAdd(G.Bone);
		auto& Slot = G.Channel == Solve::EGoalChannel::Position ? Marker.Position : Marker.Orientation;
		Slot = Slot == INDEX_NONE ? I : Ambiguous;
	}
	if (Markers.IsEmpty() && (!DriveTargets || DriveTargets->IsEmpty())) return;
	auto Desired = MakeUnique<Solve::FGoalPose>(*Plan.Program);
	for (int B = 0; B < Incoming.Rules.GetPose().Num(); ++B)
		Desired->Rules.SetPose(B,Incoming.Rules.GetPose()[B]);
	if (DriveTargets)
		for (const auto& Entry : *DriveTargets)
		{
			const auto Field = Entry.Key;
			auto Q = Desired->Rules.GetPose()[Field.Bone];
			if (Field.Component == EJointComponent::Orientation)
				Q.Orientation = Entry.Value.Orientation;
			else
				RuleCompiler::WriteScalar(Q, Field.Component, RuleCompiler::ReadScalar(Entry.Value, Field.Component));
			Desired->Rules.SetPose(Field.Bone, Q);
			LocalMaterialBones.Add(Field.Bone);
		}
	auto Upstream = [&](const Solve::FGoal& G) { return G.Bone != G.ReferenceBone && Plan.Graph.Ancestor(G.ReferenceBone,G.Bone); };
	bool HasMarkerFrame = false;
	for (const auto& Entry : Markers)
	{
		const auto Channels = Entry.Value;
		if (Channels.Position >= 0)
			HasMarkerFrame |= Upstream(Plan.Graph.Goals[Offset+Channels.Position]);
		const int I = Channels.Orientation;
		if (I < 0) continue;
		const auto& G = Plan.Graph.Goals[Offset+I];
		const auto& Bone = Tree.Bones[G.Bone];
		if (G.Axes != 7 || !Upstream(G)) continue;
		if (G.ReferenceBone != Bone.Parent) { HasMarkerFrame = true; continue; }
		auto From = Incoming.Rules.GetPose()[G.Bone];
		FJointCoordinates Target;
		FTransform Local;
		FString Why;
		FPoseResidual Residual;
		if (!BuildLocalPose(Bone.Frame,From,Local,Why)) continue;
		const auto& V = Goals[I].Expected.Value;
		Local.SetRotation((G.ReferenceAnchor.GetRotation()*FQuat(V.X,V.Y,V.Z,V.W)*G.Anchor.GetRotation().Inverse()).GetNormalized());
		if (!ReadLocalPose(Bone.Frame,Local,Target,Residual,Why,&From)) continue;
		for (const auto& Var : Plan.Graph.Variables)
			if (Var.Field.Bone == G.Bone && Var.Field.Component < EJointComponent::SlideX)
			{
				const auto C = Var.Field.Component;
				if (C == EJointComponent::Orientation) From.Orientation = Target.Orientation;
				else RuleCompiler::WriteScalar(From,C,RuleCompiler::ReadScalar(Target,C));
				LocalMaterialBones.Add(G.Bone);
			}
		Desired->Rules.SetPose(G.Bone,From);
	}
	AssetEdit::FIssue Why;
	if ((!HasMarkerFrame && LocalMaterialBones.IsEmpty()) || !Plan.SetFixed(*Desired,Why)) return;
	MaterialTarget = MoveTemp(Desired);
	if (!HasMarkerFrame) return;
	// The ordinary hard/soft solver owns the joint pose. A spatial target can also
	// specify where its marker and attached skin want to go without solving a second IK.
	MaterialCorrections.Init(FTransform::Identity,Tree.Bones.Num());
	for (int B = 0; B < Tree.Bones.Num(); ++B)
	{
		const int Parent = Tree.Bones[B].Parent;
		if (Parent != INDEX_NONE) MaterialCorrections[B] = MaterialCorrections[Parent];
		const auto* Channels = Markers.Find(B);
		if (!Channels) continue;
		const auto* Position = Channels->Position >= 0 ? &Plan.Graph.Goals[Offset+Channels->Position] : nullptr;
		const auto* Rotation = Channels->Orientation >= 0 ? &Plan.Graph.Goals[Offset+Channels->Orientation] : nullptr;
		if (Position && !Upstream(*Position)) Position = nullptr;
		if (Rotation && (!Upstream(*Rotation) || Rotation->Axes != 7 || Rotation->ReferenceBone == Parent)) Rotation = nullptr;
		if (!Position && !Rotation) continue;
		FTransform Original;
		if (!MaterialTarget->Rules.ReadComponentTransform(B,Original,Why)) continue;
		Original *= Plan.ComponentWorld;
		FTransform Fitted = Original*MaterialCorrections[B];
		auto Reference = [&](const Solve::FGoal& G,FTransform& R) {
			if (!MaterialFrame(*MaterialTarget,G.ReferenceBone,R,Why)) return false;
			R = G.ReferenceAnchor*R;
			return true;
		};
		FTransform Ref;
		if (Rotation && Reference(*Rotation,Ref))
		{
			const auto& V = Goals[Channels->Orientation].Expected.Value;
			Fitted.SetRotation((Ref.GetRotation()*FQuat(V.X,V.Y,V.Z,V.W)*Rotation->Anchor.GetRotation().Inverse()).GetNormalized());
		}
		if (Position && Reference(*Position,Ref))
		{
			const auto& V = Goals[Channels->Position].Expected.Value;
			const FVector Actual = (Position->Anchor*Fitted).GetTranslation();
			auto Relative = Ref.GetRotation().UnrotateVector(Actual-Ref.GetTranslation());
			for (int Axis = 0; Axis < 3; ++Axis)
				if (Position->Axes & (1<<Axis)) Relative[Axis] = V[Axis];
			Fitted.AddToTranslation(Ref.GetTranslation()+Ref.GetRotation().RotateVector(Relative)-Actual);
		}
		if (!Fitted.IsValid()) continue;
		const auto Turn = (Fitted.GetRotation()*Original.GetRotation().Inverse()).GetNormalized();
		MaterialCorrections[B] = FTransform(Turn,Fitted.GetTranslation()-Turn.RotateVector(Original.GetTranslation()));
		++PlacedMarkers;
	}
}

bool FContactFrame::MaterialFrame(Solve::FGoalPose& Pose,int Bone,FTransform& World,AssetEdit::FIssue& Issue) const
{
	if (!Pose.Rules.ReadComponentTransform(Bone,World,Issue)) return false;
	World *= Plan.ComponentWorld;
	if (&Pose == MaterialTarget.Get() && !MaterialCorrections.IsEmpty()) World *= MaterialCorrections[Bone];
	return true;
}

bool FContactFrame::MaterialDisplacement(const FConstraint& Entry, Solve::FGoalPose& Q, FVector& Delta, FWitness* Moved) const
{
	Delta = FVector::ZeroVector;
	if (Moved) *Moved = Entry.Material;
	for (int S = 0; S < 2; ++S)
	{
		const auto& Shape = Entry.Feature.Surface[S];
		if (!Shape || Shape->Kind != ESurface::Skin) continue;
		const auto& Point = Entry.Material.Point[S];
		if (Point.Anchors.IsEmpty()) return false;
		FVector World = FVector::ZeroVector;
		for (const auto& A : Point.Anchors)
		{
			const int* B = Plan.Program->Skeleton.IndexByName.Find(A.Bone);
			FTransform Component;
			AssetEdit::FIssue Why;
			if (!B || !Q.Rules.ReadComponentTransform(*B,Component,Why)) return false;
			auto Position = Plan.ComponentWorld.TransformPosition(Component.TransformPosition(A.Local));
			if (&Q == MaterialTarget.Get() && !MaterialCorrections.IsEmpty())
				Position = MaterialCorrections[*B].TransformPosition(Position);
			World += Position*A.Weight;
		}
		Delta += (S ? 1. : -1.)*(World-Point.World);
		if (Moved) Moved->Point[S].World = World;
	}
	return true;
}

void FContactFrame::PrepareSpacing(Solve::FGoalPose& Incoming, FCharacterScene& Surfaces,
	TConstArrayView<FConstraint> Loaded)
{
	// Only sibling branches that are already transmitting contact may supply a soft closing
	// objective. Their actual nearest skin points decide whether both authored motions close it.
	const auto& Tree = Plan.Program->Skeleton;
	const auto& Authored = LocalMaterialBones;
	struct FSite
	{
		int Patch, Branch, Fork, Depth, Group;
		FVector Start, Goal;
		double Extent, Weight;
	};
	TArray<FSite> Sites;
	TSet<FIntPoint> TouchingBranches;
	auto Ordered = [](int A, int B) { return FIntPoint(FMath::Min(A,B),FMath::Max(A,B)); };
	AssetEdit::FIssue Why;
	for (const auto& Face : Loaded)
	{
		const auto* Group = PressureGroups.Find(Face.Feature.Pair);
		FVector Intent;
		if (!Group || Face.Feature.Surface[0] == Face.Feature.Surface[1] ||
			!MaterialDisplacement(Face,*MaterialTarget,Intent) || Face.Normal.Dot(Intent) >= -Face.Error) continue;
		int Branch[2] = {INDEX_NONE,INDEX_NONE};
		for (int S = 0; S < 2; ++S)
		{
			const auto& Surface = *Face.Feature.Surface[S];
			if (Surface.Kind != ESurface::Skin) continue;
			const auto* Leaf = Tree.IndexByName.Find(Surface.Id.Region);
			if (!Leaf || !Authored.Contains(*Leaf)) continue;
			TArray<int,TInlineAllocator<8>> Chain;
			for (int B = *Leaf; Authored.Contains(B); B = Tree.Bones[B].Parent) Chain.Add(B);
			Branch[S] = Chain.Last();
			const int Fork = Tree.Bones[Branch[S]].Parent;
			if (Fork == INDEX_NONE) continue;
			FTransform ForkStart, ForkGoal;
			if (!MaterialFrame(Incoming,Fork,ForkStart,Why) || !MaterialFrame(*MaterialTarget,Fork,ForkGoal,Why)) continue;
			for (int I = 0; I < Chain.Num(); ++I)
			{
				const int B = Chain[I];
				FBox Bounds(ForceInit);
				const int Patch = Surfaces.SkinPatch(Tree.Bones[B].Frame.Name,Bounds);
				if (Patch == INDEX_NONE || Sites.ContainsByPredicate([&](const FSite& X){ return X.Patch == Patch; })) continue;
				FTransform Start, Goal;
				if (!MaterialFrame(Incoming,B,Start,Why) || !MaterialFrame(*MaterialTarget,B,Goal,Why)) continue;
				const auto Centre = Bounds.GetCenter();
				Sites.Add({Patch,Branch[S],Fork,Chain.Num()-I,*Group,
					ForkStart.InverseTransformPosition(Start.TransformPosition(Centre)),
					ForkGoal.InverseTransformPosition(Goal.TransformPosition(Centre)),
					Bounds.GetExtent().Size(),Face.Feature.PressureWeight});
			}
		}
		if (Branch[0] != INDEX_NONE && Branch[1] != INDEX_NONE)
			TouchingBranches.Add(Ordered(Branch[0],Branch[1]));
	}
	struct FChoice { FIntPoint Pair; int Group; double Score, Weight; };
	TMap<FIntPoint,FChoice> Choices;
	for (int I = 0; I < Sites.Num(); ++I)
		for (int J = I+1; J < Sites.Num(); ++J)
		{
			const auto& A = Sites[I]; const auto& B = Sites[J];
			const auto Branches = Ordered(A.Branch,B.Branch);
			if (A.Group != B.Group || A.Fork != B.Fork || A.Branch == B.Branch || A.Depth != B.Depth ||
				TouchingBranches.Contains(Branches)) continue;
			const FVector Offset = B.Start-A.Start;
			const double Distance = Offset.Size();
			const double Extent = FMath::Min(A.Extent,B.Extent);
			if (Distance <= UE_SMALL_NUMBER || Distance > A.Extent+B.Extent+Extent) continue;
			const auto N = Offset/Distance;
			if ((A.Goal-A.Start).Dot(N) <= 0. || (B.Goal-B.Start).Dot(N) >= 0.) continue;
			const double Gain = Distance-(B.Goal-A.Goal).Size();
			if (Gain <= 0.) continue;
			const double Score = Gain/Distance;
			const auto* Prior = Choices.Find(Branches);
			if (!Prior || Score > Prior->Score)
				Choices.Add(Branches,{Ordered(A.Patch,B.Patch),A.Group,Score,FMath::Min(A.Weight,B.Weight)});
		}
	TArray<FChoice> Ranked;
	Choices.GenerateValueArray(Ranked);
	Ranked.Sort([](const FChoice& A,const FChoice& B) { return A.Score > B.Score; });
	TArray<FIntPoint> Keys;
	TMap<int,int> Count;
	for (const auto& C : Ranked)
		if (Count.FindOrAdd(C.Group) < 2) { Keys.Add(C.Pair); ++Count.FindChecked(C.Group); }
	if (Keys.IsEmpty()) return;
	TArray<FObservedPair> Found;
	if (!Surfaces.Observe(Incoming.Rules,Plan.ComponentWorld,Plan.At,Scene,{},Found,Why,nullptr,Keys,
		nullptr,nullptr,{},true)) return;
	for (const auto& P : Found)
	{
		if (!P.Sample.Complete || !P.Shapes[0] || !P.Shapes[1]) continue;
		const auto* W = P.Sample.Witnesses.FindByPredicate([](const FWitness& X) {
			return X.Kind == EFeature::Nearest && X.SignedGap.IsSet() && X.SeparationNormal.IsSet(); });
		const auto* Choice = Ranked.FindByPredicate([&](const FChoice& C){ return C.Pair == P.ScenePair; });
		if (!W || !Choice) continue;
		FConstraint Entry;
		Entry.Feature.Pair = P.ScenePair;
		Entry.Feature.PressureWeight = Choice->Weight;
		Entry.Feature.Surface[0] = P.Shapes[0]; Entry.Feature.Surface[1] = P.Shapes[1];
		Entry.Material = *W;
		Entry.Gap = *W->SignedGap;
		Entry.Normal = *W->SeparationNormal;
		Entry.Error = P.Sample.ErrorCm;
		const double Extent = FMath::Min(P.Sample.Bounds[0].GetExtent().Size(),P.Sample.Bounds[1].GetExtent().Size());
		if (Entry.Gap <= Entry.Error || Entry.Gap > Extent) continue;
		FVector Intent;
		FWitness Target;
		if (!MaterialDisplacement(Entry,*MaterialTarget,Intent,&Target)) continue;
		const auto* Site = Sites.FindByPredicate([&](const FSite& X){ return X.Patch == P.ScenePair.X; });
		FTransform Before, After;
		if (!Site || !MaterialFrame(Incoming,Site->Fork,Before,Why) || !MaterialFrame(*MaterialTarget,Site->Fork,After,Why)) continue;
		const auto Displacement = [&](int Side) { return Before.TransformPosition(After.InverseTransformPosition(
			Target.Point[Side].World))-W->Point[Side].World; };
		if (Displacement(0).Dot(Entry.Normal) <= Entry.Error || Displacement(1).Dot(Entry.Normal) >= -Entry.Error) continue;
		const double GoalGap = TargetGapCm
			? FMath::Max(*TargetGapCm, Entry.Gap + (Displacement(1) - Displacement(0)).Dot(Entry.Normal))
			: FVector::Distance(Target.Point[0].World,Target.Point[1].World);
		Entry.Radius = .25*Extent;
		const double Step = FMath::Min(Entry.Gap-GoalGap,Entry.Radius);
		if (Step > Entry.Error) Spacing.Add({MoveTemp(Entry),Choice->Group,Step});
	}
}

bool FContactFrame::PrepareTracking(Solve::FGoalPose& Incoming, Solve::FGoalPose* Predicted,
                                    Solve::Tracking::FSettings& Settings, FCharacterScene& Surfaces, AssetEdit::FIssue& Issue)
{
	if (!HasPressure() && !TargetGapCm && !HasDrive()) return true;
	if (!bHoldStationaryTargets)
		ReadMaterialTarget(Incoming);
	if (TargetGapCm && MaterialTarget)
	{
		TArray<FConstraint> IncomingGaps;
		PressureRows(Incoming, IncomingGaps, false, true);
		for (const auto& Gap : IncomingGaps)
			if (auto* Hold = Pressure.FindChecked(Gap.Feature.Pair).FindByPredicate([&](const FPressure& P) {
				return P.Patch.Id.Face[0] == Gap.PressureFaces.X && P.Patch.Id.Face[1] == Gap.PressureFaces.Y;
			}))
			{
				const auto Intent = NormalIntent(Gap);
				const bool StillLoaded = !Intent || *Intent <= Gap.Error;
				Hold->Patch.Id.AimsForGap =
					(Intent && *Intent < -Gap.Error) ||
					(*TargetGapCm > 0. && Hold->Patch.Id.AimsForGap && StillLoaded);
			}
	}
	if (!Predicted) ReleaseSeparating(Incoming);
	TArray<FConstraint> Rows;
	Solve::FGoalEvaluation Measured;
	TSet<int> Support;
	Linearize(Incoming, Rows, true);
	if (Predicted && !Classify(Incoming, Rows, Measured, SeatedDrivers, Support, Issue, true)) return false;
	for (const auto& Row : Rows)
	{
		const auto Pair = Contacts[Row.Patch].Id.Pair;
		if (!Pressure.Contains(Pair) || Row.Columns.IsEmpty()) continue;
		const int Group = Plan.Graph.VariableGroup[Row.Columns[0].Variable];
		if (!Plan.Graph.Groups.IsValidIndex(Group)) continue;
		if (Row.Columns.ContainsByPredicate([&](const FColumn& C) { return Plan.Graph.VariableGroup[C.Variable] != Group; }))
			continue; // A first encounter between separate groups still uses the measured joint recovery.
		PressureGroups.Add(Pair, Group);
		if (!Predicted) continue; // An interpolated window reads an already accepted, continuously loaded pair.
		// Start the material degrees of freedom at their accepted coordinates.
		// Inertial preference remains in the follow solve.
		for (const auto& Col : Row.Columns)
		{
			const auto& Field = Plan.Graph.Variables[Col.Variable].Field;
			auto Q = Predicted->Rules.GetPose()[Field.Bone];
			const auto& Start = Incoming.Rules.GetPose()[Field.Bone];
			if (Field.Component == EJointComponent::Orientation) Q.Orientation = Start.Orientation;
			else RuleCompiler::WriteScalar(Q, Field.Component, RuleCompiler::ReadScalar(Start, Field.Component));
			Predicted->Rules.SetPose(Field.Bone, Q);
		}
	}
	if (PressureGroups.IsEmpty()) return true;
	if (MaterialTarget)
	{
		TArray<FConstraint> Loaded;
		PressureRows(Incoming, Loaded, true);
		PrepareSpacing(Incoming, Surfaces, Loaded);
		for (auto& Face : Loaded)
		{
			FVector Intent;
			if (!PressureGroups.Contains(Face.Feature.Pair) || !MaterialDisplacement(Face,*MaterialTarget,Intent) ||
				Face.Normal.Dot(Intent) >= -Face.Error) continue;
			const FVector Step = FVector::VectorPlaneProject(Intent,Face.Normal).GetClampedToMaxSize(2.*Face.Radius);
			if (!Step.IsNearlyZero(Face.Error)) Rolls.Add({MoveTemp(Face),Step});
		}
	}
	if (Predicted && !Rolls.IsEmpty())
		Settings.AdvanceMeasuredContact = [this](Solve::FGoalPose& Q,int Group,bool& Advanced) {
			return AdvanceRolling(Q,Group,Advanced);
		};
	for (const auto& R : Measured.Rows)
		if (Support.Contains(R.Goal) && !SeatedDrivers.Contains(R.Goal) && PressureGroups.FindKey(R.Group))
			Settings.ContactSupportOffsets.Add(R.Goal, R.Error);
	Settings.ContactResidualsReadOnly = true;
	Settings.ContactResiduals = [this](Solve::FGoalPose& Q, int Group, bool Derivatives, TArray<Solve::Tracking::FResidual>& Out) {
		if (!PressureGroups.FindKey(Group)) return;
		TArray<FConstraint> Pressed;
		PressureRows(Q, Pressed, Derivatives);
		for (const auto& Target : Spacing)
		{
			if (Target.Group != Group) continue;
			const auto& Entry = Target.Entry;
			FVector Delta;
			FWitness Moved;
			if (!MaterialDisplacement(Entry,Q,Delta,&Moved)) continue;
			const auto Between = Moved.Point[1].World-Moved.Point[0].World;
			const double Gap = Between.Size();
			const double Missing = Gap-(Entry.Gap-Target.Step);
			if (Missing <= Entry.Error || Gap <= Entry.Error) continue;
			TArray<FColumn> Columns;
			if (Derivatives)
			{
				FObservedPair Pair;
				Pair.Candidate[0] = Pair.Candidate[1] = true;
				AssetEdit::FIssue Why;
				if (!RelativeColumns(Plan,Q,Pair,Moved,Columns,Why)) continue;
			}
			const double Scale = FMath::Sqrt(Entry.Feature.PressureWeight)/(2.*Entry.Radius);
			auto& R = Out.AddDefaulted_GetRef();
			R.Value = Scale*Missing;
			for (const auto& C : Columns)
				if (Plan.Graph.VariableGroup[C.Variable] == Group)
					R.Jacobian.Add({C.Variable,Scale*(Between/Gap).Dot(C.Relative)});
		}
		for (const auto& Row : Pressed)
		{
			const int* Owner = PressureGroups.Find(Row.Feature.Pair);
			if (!Owner || *Owner != Group || !Row.HasGapDerivative()) continue;
			const double Scale = FMath::Sqrt(Row.Feature.PressureWeight);
			auto& R = Out.AddDefaulted_GetRef();
			R.Value = Scale * Row.GapResidual();
			for (const auto& Col : Row.Columns)
				if (Plan.Graph.VariableGroup[Col.Variable] == Group)
					R.Jacobian.Add({Col.Variable, Scale * Row.Normal.Dot(Col.Relative) / Row.Radius});
		}
		for (const auto& Roll : Rolls)
		{
			const auto& Entry = Roll.Entry;
			if (PressureGroups.FindChecked(Entry.Feature.Pair) != Group) continue;
			FVector Delta;
			FWitness Moved;
			if (!MaterialDisplacement(Entry,Q,Delta,Derivatives ? &Moved : nullptr)) continue;
			TArray<FColumn> Columns;
			if (Derivatives)
			{
				FObservedPair Pair;
				for (int S = 0; S < 2; ++S) Pair.Candidate[S] = Entry.Feature.Surface[S]->Kind == ESurface::Skin;
				AssetEdit::FIssue Why;
				if (!RelativeColumns(Plan,Q,Pair,Moved,Columns,Why)) continue;
			}
			const double Scale = FMath::Sqrt(Entry.Feature.PressureWeight) / (4.*Entry.Radius);
			const FVector Error = FVector::VectorPlaneProject(Delta,Entry.Normal) - Roll.Step;
			for (int Axis = 0; Axis < 3; ++Axis)
			{
				auto& R = Out.AddDefaulted_GetRef();
				R.Value = Scale*Error[Axis];
				for (const auto& C : Columns)
					if (Plan.Graph.VariableGroup[C.Variable] == Group)
						R.Jacobian.Add({C.Variable, Scale*FVector::VectorPlaneProject(C.Relative,Entry.Normal)[Axis]});
			}
		}
	};
	return true;
}
bool FContactFrame::AdvanceRolling(Solve::FGoalPose& Q, int Group, bool& Advanced)
{
	if (!CheckRollSurfaces) return true;
	TArray<FIntPoint,TInlineAllocator<8>> Pairs;
	for (const auto& Roll : Rolls)
	{
		if (PressureGroups.FindChecked(Roll.Entry.Feature.Pair) != Group) continue;
		FVector Delta;
		if (MaterialDisplacement(Roll.Entry,Q,Delta) &&
		    Delta.Dot(Roll.Step.GetSafeNormal()) > FMath::Max(4.*Roll.Entry.Error, .5*Roll.Entry.Radius))
			Pairs.AddUnique(Roll.Entry.Feature.Pair);
	}
	if (Pairs.IsEmpty()) return true;
	if (!CheckLoadedPairs(Q,Pairs,false)) return false;
	if (CheckMidpoint && !CheckLoadedPairs(Q,Pairs,true))
	{
		return false;
	}
	TArray<FConstraint> Near;
	PressureRows(Q, Near, true);
	for (auto& Face : Near)
	{
		const auto Key = Face.Feature.Pair;
		if (!Pairs.Contains(Key) || Face.Gap > Face.Feature.RestGap + Face.Radius) continue;
		if (Face.Columns.ContainsByPredicate([&](const FColumn& C){ return Plan.Graph.VariableGroup[C.Variable] != Group; })) continue;
		auto* Roll = Rolls.FindByPredicate([&](const FRoll& R) {
			return R.Entry.Feature.Pair == Key && R.Entry.PressureFaces == Face.PressureFaces;
		});
		FVector Intent, Delta;
		if (!Roll || !MaterialTarget || !MaterialDisplacement(Face,*MaterialTarget,Intent) ||
			Face.Normal.Dot(Intent) >= -Face.Error || !MaterialDisplacement(Roll->Entry,Q,Delta)) continue;
		const auto Next = FVector::VectorPlaneProject(Intent,Face.Normal).GetClampedToMaxSize(2.*Face.Radius);
		if (Next.IsNearlyZero(Face.Error)) continue;
		auto* Hold = Pressure.FindChecked(Key).FindByPredicate([&](const FPressure& P) {
			return P.Patch.Id.Face[0] == Face.PressureFaces.X && P.Patch.Id.Face[1] == Face.PressureFaces.Y;
		});
		if (!Hold) continue;
		const auto Old = Hold->Patch.Id;
		FPatch Patch = Hold->Patch;
		if ((Patch.RoundSide != 0 && !Vertices(Patch,0,Face.Feature.Face[0],Q,Patch.Before[0])) ||
		    (Patch.RoundSide != 1 && !Vertices(Patch,1,Face.Feature.Face[1],Q,Patch.Before[1]))) continue;
		Patch.Id = Face.Feature;
		Hold->Patch = Patch;
		bool Transferred = false;
		for (int S = 0; S < 2; ++S)
			if (Old.Face[S] != Patch.Id.Face[S])
			{
				FindNeighbours(*Hold,S);
				Transferred = true;
			}
		if (auto* Prior = Contacts.FindByPredicate([&](const FPatch& P) {
			return P.Id.Pair == Key && P.Id.Face[0] == Old.Face[0] && P.Id.Face[1] == Old.Face[1]; }))
			*Prior = Patch;
		else Contacts.Add(Patch);
		Roll->Travel += Delta.Dot(Roll->Step.GetSafeNormal());
		++Roll->Advances;
		Roll->Transfers += Transferred;
		Face.PressureFaces = {Patch.Id.Face[0], Patch.Id.Face[1]};
		Roll->Entry = MoveTemp(Face);
		Roll->Step = Next;
		Advanced = true;
	}
	return true;
}
FString FContactFrame::RollingProgress(Solve::FGoalPose& Pose) const
{
	int MidCuts = 0;
	for (const auto& C : ArcCuts) MidCuts += C.Middle;
	FString Result = FString::Printf(TEXT(" marker_frames=%d local_bones=%d released_faces=%d end_faces=%d arc_faces=%d cut_rows=%d rejected_end=%d rejected_arc=%d"),
		PlacedMarkers,LocalMaterialBones.Num(),ReleasedMaterials,ArcCuts.Num()-MidCuts,MidCuts,CutRows,RejectedEnd,RejectedArc);
	if (ReleaseArcChecks)
		Result += FString::Printf(TEXT(" unloading_arc_checks=%d unloading_arc_blocked=%d"),ReleaseArcChecks,ReleaseArcBlocked);
	for (const auto& S : Spacing)
	{
		FVector Delta; FWitness Moved;
		if (MaterialDisplacement(S.Entry,Pose,Delta,&Moved))
			Result += FString::Printf(TEXT(" spacing %s/%s %.4g->%.4g intended %.4g"),
				*S.Entry.Feature.Surface[0]->Id.Region.ToString(),*S.Entry.Feature.Surface[1]->Id.Region.ToString(),
				S.Entry.Gap,FVector::Distance(Moved.Point[0].World,Moved.Point[1].World),S.Entry.Gap-S.Step);
	}
	for (const auto& Roll : Rolls)
	{
		const auto& Face = Roll.Entry.Feature;
		FVector Delta;
		if (MaterialDisplacement(Roll.Entry,Pose,Delta))
			Result += FString::Printf(TEXT(" %s/%s[%d,%d]=%.3g/%.3g advances=%d transfers=%d"),
				*Face.Surface[0]->Id.Region.ToString(),*Face.Surface[1]->Id.Region.ToString(),Face.Face[0],Face.Face[1],
				Roll.Travel+Delta.Dot(Roll.Step.GetSafeNormal()),Roll.Step.Size(),Roll.Advances,Roll.Transfers);
	}
	return Result;
}

void FContactFrame::ReadSeatedState(Solve::FGoalPose& Pose, FSeatedAttempt& Out) const
{
	auto& State = Out.State;
	auto Vec = [&](const FVector& V) { State.Append({V.X,V.Y,V.Z}); };
	auto Quat = [&](const FQuat& Q) { State.Append({Q.X,Q.Y,Q.Z,Q.W}); };
	auto Transform = [&](const FTransform& T) { Vec(T.GetTranslation()); Quat(T.GetRotation()); Vec(T.GetScale3D()); };
	Transform(Plan.ComponentWorld);
	for (const auto& Q : Pose.Rules.GetPose())
	{
		Vec(Q.Rotation); Quat(Q.Orientation); Vec(Q.Slide); Vec(Q.Scale);
	}
	State.Add(Plan.Rules.Num());
	for (int Rule : Plan.Rules) State.Add(Rule);
	State.Add(Plan.Fixed.Num());
	for (const auto& Fixed : Plan.Fixed)
	{
		State.Append({double(Fixed.Field.Bone),double(Fixed.Field.Component)});
		Vec(Fixed.Value.Rotation); Quat(Fixed.Value.Orientation); Vec(Fixed.Value.Slide); Vec(Fixed.Value.Scale);
	}
	State.Add(Plan.Graph.Variables.Num());
	for (const auto& V : Plan.Graph.Variables)
		State.Append({double(V.Field.Bone),double(V.Field.Component),double(V.Axis)});
	State.Add(Goals.Num());
	for (int I = 0; I < Goals.Num(); ++I)
	{
		const auto& G = Plan.Graph.Goals[Plan.Samples.Num()+I];
		const auto& V = Goals[I].Expected.Value;
		State.Append({double(G.Bone),double(G.ReferenceBone),double(G.Channel),double(G.Axes),G.Weight,V.X,V.Y,V.Z,V.W});
		Transform(G.Anchor); Transform(G.ReferenceAnchor); Transform(Goals[I].FrozenReferenceWorld);
		Vec(AuthoredAdvance[I]);
	}
	State.Add(Contacts.Num());
	for (const auto& Patch : Contacts)
	{
		const auto& Id = Patch.Id;
		State.Append({double(Id.Pair.X),double(Id.Pair.Y),double(Id.Face[0]),double(Id.Face[1]),Id.Error});
		Vec(Id.Normal);
		for (int Side = 0; Side < 2; ++Side)
			if (Side != Patch.RoundSide)
				for (const auto& Point : Patch.Before[Side]) Vec(Point);
	}
	for (const auto& Item : Pressure)
		for (const auto& Hold : Item.Value)
			State.Append({double(Item.Key.X), double(Item.Key.Y), double(Hold.Patch.Id.Face[0]),
			              double(Hold.Patch.Id.Face[1]), Hold.Patch.Id.RestGap, Hold.Patch.Id.PressureWeight,
			              Hold.Patch.Id.AimsForGap ? 1. : 0.});
	State.Add(TargetGapCm.Get(-1.));
	State.Add(bHoldStationaryTargets ? 1. : 0.);
	if (DriveTargets)
		for (const auto& Entry : *DriveTargets)
		{
			State.Append({double(Entry.Key.Bone), double(Entry.Key.Component)});
			if (Entry.Key.Component == EJointComponent::Orientation)
			{
				const auto Q = Entry.Value.Orientation;
				State.Append({Q.X, Q.Y, Q.Z, Q.W});
			}
			else State.Add(RuleCompiler::ReadScalar(Entry.Value, Entry.Key.Component));
		}
	State.Add(Scene.Static.Num());
	if (const auto* Frame = Scene.Times.Find(Plan.At))
		for (const auto& Body : Frame->Dynamic)
		{
			Out.Bodies.Add(Body.Region);
			Transform(Body.World);
		}
}

double FContactFrame::DriverError(Solve::FGoalPose& Pose, AssetEdit::FIssue& Issue) const
{
	TArray<Solve::FGoalQuery> Queries;
	for (int Id : SeatedDrivers)
		Queries.Add({&Plan.Graph.Goals[Id], &Plan.Graph.Layout[Id], &Goals[Id-Plan.Samples.Num()], Id});
	Solve::FGoalEvaluation Measured;
	if (!Solve::EvaluateQueries(Plan.Graph, Pose, Plan.ComponentWorld, Queries, false, Measured, Issue)) return -1.;
	double Sum = 0.;
	for (const auto& R : Measured.Rows) Sum += R.Weight*R.Error.SizeSquared();
	return Sum;
}

double FContactFrame::PressureCost(Solve::FGoalPose& Pose) const
{
	TArray<FConstraint> Rows;
	PressureRows(Pose, Rows);
	double Value = 0.;
	for (const auto& R : Rows)
		Value += R.Feature.PressureWeight * FMath::Square(R.GapResidual());
	return Value;
}

void FContactFrame::ReadTargetGaps(Solve::FGoalPose& Pose, TArray<FContactGap>& Out) const
{
	Out.Reset();
	if (!TargetGapCm || !HasPressure()) return;
	TArray<FConstraint> Rows;
	PressureRows(Pose, Rows);
	for (const auto& Row : Rows)
		if (Row.TargetGapCm)
			Out.Add(FContactGap{{Row.Feature.Surface[0]->Id, Row.Feature.Surface[1]->Id}, Row.Gap, Row.Error});
}

void FContactFrame::TrackingRows(Solve::FGoalPose& Pose, const Solve::Tracking::FGroupMetric& Group,
                                 TArray<Solve::Hard::FLinearRow>& Out) const
{
	if (CollectArcCuts)
	{
		CutGroup = Group.Group;
		for (const auto& Cut : ArcCuts)
		{
			if (Cut.Group != Group.Group) continue;
			Solve::Hard::FLinearRow Row;
			Row.B = 0.;
			for (const auto& C : Cut.Gradient) Row.A.Add({Group.LocalColumn.FindChecked(C.Key),C.Value});
			Out.Add(MoveTemp(Row));
			++CutRows;
		}
	}
	TArray<FConstraint> Active;
	Linearize(Pose, Active);
	for (const auto& C : Active)
	{
		Solve::Hard::FLinearRow Row;
		double Floor = 0.;
		if (TargetGapCm.Get(0.) > 0.)
			if (const auto* Holds = Pressure.Find(C.Feature.Pair))
				for (const auto& Hold : *Holds)
					if (Hold.Patch.Id.AimsForGap)
						Floor = FMath::Max(Floor, FMath::Min(Hold.Patch.Id.RestGap, *TargetGapCm));
		// Preserve measured seating clearance, or keep recovering toward it from below.
		Row.B = -FMath::Max(0., C.Gap - Floor);
		for (const auto& D : C.Columns)
			if (const int* Index = Group.LocalColumn.Find(D.Variable))
			{
				const double K = C.Normal.Dot(D.Relative);
				if (FMath::Abs(K) > 1.e-10)
					Row.A.Add({*Index, K});
			}
		if (!Row.A.IsEmpty())
			Out.Add(MoveTemp(Row));
	}
}

bool FContactFrame::Allows(Solve::FGoalPose& Pose) const
{
	TArray<FIntPoint,TInlineAllocator<4>> Review;
	for (const auto& P : Contacts)
	{
		FVector Normal;
		double Gap;
		bool IndeterminateSide = false;
		if (Measure(P, Pose, Normal, Gap, nullptr, false, &IndeterminateSide) && Gap < -P.Id.Error)
		{
			const auto* Hold = Pressure.Find(P.Id.Pair);
			if (IndeterminateSide && Hold && Gap >= -P.Radius && CheckRollSurfaces && CheckMidpoint &&
				Hold->ContainsByPredicate([&](const FPressure& H) {
					return H.Faces[0].Contains(P.Id.Face[0]) || H.Faces[1].Contains(P.Id.Face[1]);
				}))
			{
				Review.AddUnique(P.Id.Pair);
				continue;
			}
			LastBlocked = FString::Printf(TEXT("%s/%s[%d,%d] gap=%.5g"),
				*P.Id.Surface[0]->Id.Region.ToString(),*P.Id.Surface[1]->Id.Region.ToString(),P.Id.Face[0],P.Id.Face[1],Gap);
			if (UE_LOG_ACTIVE(LogUaiBoneCollisionWitness, Verbose)) LastBlocked += ContactFaceTrace(P.Id, ++TraceRejections);
			return false;
		}
	}
	if (!PreservesPressure(Pose)) return false;
	if (!Review.IsEmpty() && (!CheckLoadedPairs(Pose,Review,false) || !CheckLoadedPairs(Pose,Review,true))) return false;
	if (!PreservesApproach(Pose)) return false;
	return true;
}

bool FContactFrame::CheckLoadedPairs(Solve::FGoalPose& Q, TConstArrayView<FIntPoint> Pairs, bool Middle) const
{
	// End and native midpoint have separate coverage. The incoming pose, times,
	// component and explicit footprints belong to this contact frame.
	const auto& Current = Q.Rules.GetPose();
	bool Same = Current.Num() == LastCheckedPose.Num();
	for (int B = 0; Same && B < Current.Num(); ++B)
	{
		const auto& A = Current[B]; const auto& Z = LastCheckedPose[B];
		Same = A.Rotation == Z.Rotation && A.Orientation == Z.Orientation && A.Slide == Z.Slide && A.Scale == Z.Scale;
	}
	if (!Same)
	{
		LastCheckedPose.Reset(Current.Num());
		LastCheckedPose.Append(Current.GetData(),Current.Num());
		CheckedEnd.Reset(); CheckedMiddle.Reset();
	}
	auto& Checked = Middle ? CheckedMiddle : CheckedEnd;
	TArray<FIntPoint,TInlineAllocator<8>> Missing;
	for (auto Key : Pairs)
		if (!Checked.Contains(Key)) Missing.AddUnique(Key);
	if (Missing.IsEmpty()) return true;
	if (!(Middle ? CheckMidpoint(Q,Missing) : CheckRollSurfaces(Q,Missing))) return false;
	for (auto Key : Missing) Checked.Add(Key);
	return true;
}

bool FContactFrame::PreservesApproach(Solve::FGoalPose& Pose) const
{
	if (!CheckMidpoint || NativePatches.IsEmpty()) return true;
	TArray<FIntPoint,TInlineAllocator<8>> Suspect, Unloading;
	for (const auto& Entry : NativePatches)
	{
		const auto& P = Entry.Patch;
		if (Suspect.Contains(P.Id.Pair)) continue;
		if (P.RoundSide != INDEX_NONE)
		{
			const int MeshSide = 1 - P.RoundSide;
			FVector Triangle[3];
			if (!Vertices(P, MeshSide, P.Id.Face[MeshSide], Pose, Triangle)) continue;
			const auto& Round = RigidNow.FindChecked(P.Id.Surface[P.RoundSide]);
			const FVector AxisNow = FMath::Lerp(Round.Ends[0], Round.Ends[1], Entry.RoundAxisFraction);
			FVector Relative = Entry.RoundAxisStart - AxisNow;
			for (int K = 0; K < 3; ++K)
				Relative += Entry.Weights[MeshSide][K] * (Triangle[K] - P.Before[MeshSide][K]);
			if (MeshSide == 0) Relative *= -1.;
			const double Inward = Round.Radius - Entry.RoundRadiusStart - Entry.Normal.Dot(Relative);
			const auto Tangent = FVector::VectorPlaneProject(Relative, Entry.Normal);
			if (Inward > FMath::Max(Entry.Gap, P.Id.Error) ||
			    Tangent.SizeSquared() > FMath::Square(P.Radius))
				Suspect.Add(P.Id.Pair);
			continue;
		}
		FVector Now[2][3];
		if (!Points(P, Pose, Now)) continue;
		FVector Relative = FVector::ZeroVector;
		for (int S = 0; S < 2; ++S)
			for (int K = 0; K < 3; ++K)
				Relative += (S ? 1. : -1.) * Entry.Weights[S][K] * (Now[S][K]-P.Before[S][K]);
		const double Inward = -Entry.Normal.Dot(Relative);
		const FVector Tangent = FVector::VectorPlaneProject(Relative,Entry.Normal);
		if (Inward > P.Id.Error && (Inward > Entry.Gap ||
			Tangent.SizeSquared() > FMath::Square(P.Radius)))
		{
			Suspect.Add(P.Id.Pair);
			continue;
		}
		const auto* Held = Pressure.Find(P.Id.Pair);
		if (P.Id.PressureWeight <= 0. || Unloading.Contains(P.Id.Pair) ||
			(Held && Held->ContainsByPredicate([&](const FPressure& H) {
				return H.Patch.Id.Face[0] == P.Id.Face[0] && H.Patch.Id.Face[1] == P.Id.Face[1];
			})) ||
			Entry.Gap-Inward > P.Radius || Tangent.SizeSquared() <= FMath::Square(P.Radius)) continue;
		// The old material points can separate while a neighbouring triangle cuts across
		// the native arc. They select a local measurement without restoring soft pressure.
		for (int S = 0; S < 2; ++S)
		{
			const auto& T = P.Before[S];
			const FVector FaceNormal = (T[1]-T[0]).Cross(T[2]-T[0]).GetSafeNormal();
			const FVector Point = Entry.Weights[S].X*T[0]+Entry.Weights[S].Y*T[1]+Entry.Weights[S].Z*T[2]
				+ (S == 0 ? Tangent : -Tangent);
			bool Outside = false;
			for (int K = 0; K < 3; ++K)
			{
				const auto Edge = (T[(K+1)%3]-T[K]).GetSafeNormal();
				Outside |= FaceNormal.Cross(Edge).Dot(Point-T[K]) < -P.Id.Error;
			}
			if (Outside) { Unloading.Add(P.Id.Pair); break; }
		}
	}
	if (!Suspect.IsEmpty() && (!CheckLoadedPairs(Pose,Suspect,false) || !CheckLoadedPairs(Pose,Suspect,true))) return false;
	if (Unloading.IsEmpty()) return true;
	++ReleaseArcChecks;
	if (CheckLoadedPairs(Pose,Unloading,true)) return true;
	++ReleaseArcBlocked;
	return false;
}

void FContactFrame::Accept(Solve::FGoalPose& Pose, TArray<FContactFaces>& Out) const
{
	Out.Reset();
	for (const auto& P : Contacts)
	{
		FVector Normal;
		double Gap;
		if (Measure(P, Pose, Normal, Gap) && Gap >= -P.Id.Error)
		{
			auto& Id = Out.Add_GetRef(P.Id);
			Id.Normal = Normal;
			Id.PressureWeight = 0.;
		}
	}
	TArray<FConstraint> Current;
	PressureRows(Pose, Current, false, MaterialTarget.IsValid());
	for (auto& Row : Current)
		if (Row.Gap <= Row.OpeningLimit())
		{
			const auto Intent = NormalIntent(Row);
			if (Intent && *Intent > Row.Error) continue;
			Row.Feature.RestGap = FMath::Min(Row.Feature.RestGap, Row.Gap);
			if (auto* Same = Out.FindByPredicate([&](const FContactFaces& F) {
				return F.Pair == Row.Feature.Pair && F.Face[0] == Row.Feature.Face[0] && F.Face[1] == Row.Feature.Face[1];
			})) *Same = Row.Feature;
			else Out.Add(MoveTemp(Row.Feature));
		}
}
}
