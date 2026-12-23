#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneGoalTracking.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneFollow.h"
namespace UE::UAI::BoneAuthoring::Solve::Tracking
{
bool EvaluatePoints(const Hard::FPlan &P, const FGroupMetric &M, FGoalPose &Pose, bool D, FGoalEvaluation &Out,
                    AssetEdit::FIssue &I)
{
	FGoalSample Origin;
	TArray<FGoalQuery> Q;
	Q.Reserve(M.Points.Num());
	for (const auto &Point : M.Points)
		Q.Add({&Point.Anchor, &M.Layouts[Point.Layout], &Origin, Q.Num(),false,nullptr,true});
	return EvaluateQueries(P.Graph, Pose, P.ComponentWorld, Q, D, Out, I);
}
bool BuildMetric(const Hard::FPlan &P, int32 Id, FGoalPose &Pose, const FSettings &S, FGroupMetric &Out,
                 AssetEdit::FIssue &I, FMaterialBasis *Material)
{
	const auto &G = P.Graph;
	const auto &Group = G.Groups[Id];
	const auto &T = P.Program->Skeleton;
	FGroupMetric M;
	M.Group = Id;
	M.Prepared = true;
	M.Columns = Group.Variables;
	const int N = M.Columns.Num();
	TSet<FRuleScalar> Fields;
	for (int J = 0; J < N; ++J)
	{
		const int K = M.Columns[J];
		M.LocalColumn.Add(K, J);
		Fields.Add(G.Variables[K].Field);
		M.Bones.AddUnique(G.Variables[K].Field.Bone);
	}
	M.CoordinateCount = Fields.Num();
	if (!N)
	{
		if (Material) *Material = {};
		Out = MoveTemp(M);
		return true;
	}
	const bool HasBindingMesh =
	    T.Bones.ContainsByPredicate([](const FCompiledBone &Bone) { return Bone.MeshIndex != INDEX_NONE; });
	const auto Kinematic=[&](int B) {
		return S.KinematicOnly && S.KinematicOnly->IsValidIndex(B) && (*S.KinematicOnly)[B];
	};
	for (int B : Group.Bones)
	{
		const auto &Bone = T.Bones[B];
		if (Kinematic(B) || G.BoneVariables[B].IsEmpty() || !Bone.Frame.bHasReference ||
		    (HasBindingMesh && Bone.MeshIndex == INDEX_NONE))
			continue;
		// The compiled influence island includes fixed downstream geometry carried by a moving parent.
		FGoalColumns L;
		L.Group = Id;
		L.Possible = G.BoneVariables[B];
		L.ViaDerived = G.BoneDerivedVariables[B];
		const int Slot = M.Layouts.Add(MoveTemp(L));
		TArray<double> Lengths;
		FVector Centre = FVector::ZeroVector;
		for (int Child : P.Program->Children[B])
		{
			if (Kinematic(Child)) continue;
			const auto &ChildBone = T.Bones[Child];
			const auto &F = ChildBone.Frame;
			if (!F.bHasReference || (HasBindingMesh && ChildBone.MeshIndex == INDEX_NONE))
				continue;
			const FVector O = F.ReferenceLocal.GetTranslation();
			const double D = O.Size();
			if (D > 1e-9)
			{
				Lengths.Add(D);
				Centre += O;
			}
		}
		double Length = Group.LengthCm;
		if (!Lengths.IsEmpty())
		{
			Lengths.Sort();
			const int Mid = Lengths.Num() / 2;
			Length = .5 * (Lengths[Mid] + Lengths[(Lengths.Num() - 1) / 2]);
			Centre *= .5 / Lengths.Num();
		}
		else if (Bone.Parent != INDEX_NONE)
		{
			const auto &Ref = Bone.Frame.ReferenceLocal;
			const FVector Incoming = Ref.GetRotation().UnrotateVector(Ref.GetTranslation());
			if (!Incoming.IsNearlyZero())
			{
				Length = Incoming.Size();
				Centre = Incoming.GetSafeNormal() * (Length * .25);
			}
		}
		// A frame takes local points to affine material positions, rates
		// and Jacobians. Their quadratic products see only the mean and
		// covariance. This regular tetrahedron has the same centre and
		// (Length/4)^2 I/3 as the six antipodal axes, with equal mass.
		const double D = Length * .25 / FMath::Sqrt(3.);
		for (double X : {-D, D})
			for (double Y : {-D, D})
			{
				auto& Point=M.Points.AddDefaulted_GetRef();
				Point.Layout=Slot;
				Point.Anchor.Bone=B;
				Point.Anchor.Anchor.SetTranslation(Centre+FVector(X,Y,X==Y ? D : -D));
			}
	}
	if(!RefreshMetric(P,Pose,S,M,I,Material))return false;
	Out=MoveTemp(M);
	return true;
}
bool RefreshMetric(const Hard::FPlan& P,FGoalPose& Pose,const FSettings& S,FGroupMetric& M,AssetEdit::FIssue& I,
                   FMaterialBasis* Material)
{
	const int N=M.Columns.Num();const auto& G=P.Graph;
	M.Inertia.Init(0.,N*N);
	const double Weight=M.Points.IsEmpty()?0.:1./M.Points.Num();
	for (auto &Point : M.Points)
		Point.Weight = Weight;
	if (Material)
	{
		*Material = {};
		if (!M.Points.IsEmpty())
		{
			// Numerical perturbations may restore the decoded chart rather
			// than the original native FK. Record the actual base used by
			// the analytic rows *before* any of those perturbations.
			for (int Id=0; Id<G.ActiveRuleGroups.Num(); ++Id) Pose.Rules.SetGroup(Id,G.ActiveRuleGroups[Id]);
			if (!Pose.Rules.Evaluate(I)) return false;
			Material->Chart = Pose.Rules.GetPose();
			Material->Component.SetNum(Material->Chart.Num());
			Material->Used.Init(false, Material->Chart.Num());
			for (const auto &Point : M.Points)
				for (int B = Point.Anchor.Bone; B != INDEX_NONE && !Material->Used[B]; B = P.Program->Skeleton.Bones[B].Parent)
				{
					if (!Pose.Rules.ReadComponentTransform(B, Material->Component[B], I)) return false;
					Material->Used[B] = true;
				}
		}
	}
	FGoalEvaluation E;
	// Probe a scratch chart. Restoring a local numerical coordinate can
	// invalidate the original decoded transform even when it compares equal.
	TSharedPtr<FGoalPose> Stencil;
	if (Material && !M.Points.IsEmpty()) Stencil=MakeShared<FGoalPose>(Pose);
	if (!EvaluatePoints(P, M, Stencil ? *Stencil : Pose, true, E, I))
		return false;
	if (Material && E.Perturbations && G.Groups.Num()==1 && !S.Responses)
		Material->AfterProbes=MoveTemp(Stencil);
	M.MetricFK = E.FK;

	// Quadrature points on one rigid frame often have the same actual
	// support. Accumulate each inertia entry in point order and write it
	// and its mirror once. Keep the original path for a changing support,
	// including a component cancelled at just one of the sampled points.
	TArray<int,TInlineAllocator<32>> Indices;
	for (int First=0; First<E.Rows.Num();)
	{
		const auto& R=E.Rows[First];
		int Past=First+1;
		if (R.bRigidMaterial)
		{
			for (; Past<E.Rows.Num() && M.Points[Past].Layout==M.Points[First].Layout; ++Past)
			{
				const auto& Other=E.Rows[Past];
				if (!Other.bRigidMaterial || Other.Columns.Num()!=R.Columns.Num()) break;
				int J=0;
				while (J<R.Columns.Num() && Other.Columns[J].Variable==R.Columns[J].Variable &&
				       (!J || R.Columns[J-1].Variable<R.Columns[J].Variable)) ++J;
				if (J!=R.Columns.Num()) break;
			}
		}
		Indices.Reset(R.Columns.Num());
		for (int A = 0; A < R.Columns.Num(); ++A)
		{
			const auto &U = R.Columns[A];
			const int X = M.LocalColumn.FindChecked(U.Variable);
			Indices.Add(X);
			if (Past==First+1)
			{
				for (int B=0; B<=A; ++B)
				{
					const int Y=Indices[B];
					const double Dot=Weight*U.Motion.Dot(R.Columns[B].Motion);
					M.Inertia[X*N+Y]+=Dot;
					if (X!=Y) M.Inertia[Y*N+X]+=Dot;
				}
				continue;
			}
			for (int B = 0; B <= A; ++B)
			{
				const int Y = Indices[B];
				double Sum=M.Inertia[X*N+Y]+Weight*U.Motion.Dot(R.Columns[B].Motion);
				for (int J=First+1; J<Past; ++J)
				{
					const auto& Terms=E.Rows[J].Columns;
					Sum+=Weight*Terms[A].Motion.Dot(Terms[B].Motion);
				}
				M.Inertia[X * N + Y] = Sum;
				if (X != Y)
					M.Inertia[Y * N + X] = Sum;
			}
		}
		First=Past;
	}
	for (int J = 0; J < N; ++J)
		M.Inertia[J * N + J] += S.LocalInertia / M.CoordinateCount;
	if (S.Responses && !Follow::PrepareResponseMetric(P, Pose, S, E, M, I))
		return false;
	// The trajectory consumes the material basis and physical inertia
	// directly. Only the local iterative solver needs the damped step matrix.
	if (Material)
	{
		if (!Material->Chart.IsEmpty()) Material->Rows=MoveTemp(E.Rows);
		M.StepMetric.Reset();
		return true;
	}
	M.StepMetric = M.Inertia;
	for (int J = 0; J < N; ++J)
	{
		if (S.Responses)
			if (const auto *Axis = M.ResponseAxes.Find(M.Columns[J]))
			{
				M.StepMetric[J * N + J] += S.Seconds * (S.Seconds * Axis->K + Axis->AddedDamping);
				continue;
			}
		const auto &F = G.Variables[M.Columns[J]].Field;
		const double *Override = S.Stiffness.Find(F);
		const double Stiff = Override ? *Override : S.DefaultStiffness;
		const double W = S.Seconds * S.Omega * Stiff;
		M.StepMetric[J * N + J] += (W * W + 2. * S.Zeta * W) / M.CoordinateCount;
	}
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Solve::Tracking
