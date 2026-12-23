#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneFollow.h"
namespace UE::UAI::BoneAuthoring::Solve::Follow
{
bool PreviousParentPoint(const FAccepted &Previous, int Parent, const FVector &WorldPoint, FVector &OnParent)
{
	const auto *PW = Parent == INDEX_NONE ? &Previous.Component : Previous.World.Find(Parent);
	if (!PW || PW->GetScale3D().GetAbsMin() <= UE_SMALL_NUMBER)
		return false;
	OnParent = PW->InverseTransformPosition(WorldPoint);
	return true;
}
bool PrepareResponseMetric(const Hard::FPlan &P, FGoalPose &Q, const Tracking::FSettings &S,
                           const FGoalEvaluation &Material, Tracking::FGroupMetric &M, AssetEdit::FIssue &I)
{
	M.ResponseAxes.Reset();
	M.ResponseMeasured = S.ResponseHistory != nullptr;
	if (!S.Responses || !S.ResponseHistory)
		return true;
	const auto &Graph = P.Graph;
	const int N = M.Columns.Num();
	bool Active = false;
	for (const auto &Pair : *S.Responses)
	{
		const auto *Vars = Graph.CoordinateVariables.Find(Pair.Key);
		if (!Vars)
			continue;
		for (int K : *Vars)
		{
			const auto *J = M.LocalColumn.Find(K);
			if (!J)
				continue;
			auto &A = M.ResponseAxes.Add(K);
			A.Setting = Pair.Value;
			A.Status = Pair.Value.Rates.Status;
			A.Mass = M.Inertia[*J * N + *J];
			Active |= A.Status != EResponseStatus::Inactive;
		}
	}
	if (!Active)
		return true;
	if (S.ResponseParentDrag > 0.)
	{
		TArray<FGoal> Parents;
		TArray<FGoalColumns> Layouts;
		TMap<int, int> PerBone;
		TArray<int> LayoutIndex, PointIndex, ParentQuery;
		for (int J = 0; J < M.Points.Num(); ++J)
		{
			const auto &Pt = M.Points[J];
			const int Bone = Pt.Anchor.Bone, Parent = P.Program->Skeleton.Bones[Bone].Parent;
			auto IsResponsive = [&](int K) {
				const auto *A = M.ResponseAxes.Find(K);
				return A && A->Status != EResponseStatus::Inactive;
			};
			const bool ChildMoves =
			    Material.Rows[J].Columns.ContainsByPredicate([&](const auto &C) { return IsResponsive(C.Variable); });
			const bool ParentMoves =
			    Parent != INDEX_NONE && Graph.BoneVariables[Parent].ContainsByPredicate(IsResponsive);
			if (!ChildMoves && !ParentMoves)
				continue;
			FVector Offset;
			const auto *World = S.ResponseHistory->World.Find(Bone);
			if (!World || !PreviousParentPoint(*S.ResponseHistory, Parent,
			                                   World->TransformPosition(Pt.Anchor.Anchor.GetTranslation()), Offset))
				continue;
			PointIndex.Add(J);
			if (!ParentMoves)
			{
				ParentQuery.Add(INDEX_NONE);
				continue;
			}
			auto *Id = PerBone.Find(Parent);
			if (!Id)
			{
				auto &L = Layouts.AddDefaulted_GetRef();
				L.Group = M.Group;
				L.Possible = Graph.BoneVariables[Parent];
				L.ViaDerived = Graph.BoneDerivedVariables[Parent];
				Id = &PerBone.Add(Parent, Layouts.Num() - 1);
			}
			FGoal Goal;
			Goal.Bone = Parent;
			Goal.Anchor.SetTranslation(Offset);
			ParentQuery.Add(Parents.Add(MoveTemp(Goal)));
			LayoutIndex.Add(*Id);
		}
		FGoalSample Origin;
		TArray<FGoalQuery> Queries;
		for (int J = 0; J < Parents.Num(); ++J)
			Queries.Add({&Parents[J], &Layouts[LayoutIndex[J]], &Origin, J});
		FGoalEvaluation ParentRows;
		if (!Queries.IsEmpty() && !EvaluateQueries(Graph, Q, P.ComponentWorld, Queries, true, ParentRows, I))
			return false;
		M.MetricFK += ParentRows.FK;
		for (int J = 0; J < PointIndex.Num(); ++J)
		{
			const auto &Row = Material.Rows[PointIndex[J]];
			const auto *Other = ParentQuery[J] == INDEX_NONE ? nullptr : &ParentRows.Rows[ParentQuery[J]];
			const double Weight = S.ResponseParentDrag * M.Points[PointIndex[J]].Weight;
			// Both Jacobians already use normalized point and pose coordinates, including the group's L*.
			int A = 0, B = 0;
			while (A < Row.Columns.Num() || (Other && B < Other->Columns.Num()))
			{
				const auto *X = A < Row.Columns.Num() ? &Row.Columns[A] : nullptr;
				const auto *Y = Other && B < Other->Columns.Num() ? &Other->Columns[B] : nullptr;
				const int K = X && (!Y || X->Variable <= Y->Variable) ? X->Variable : Y->Variable;
				FVector D = FVector::ZeroVector;
				if (X && X->Variable == K)
				{
					D += X->Motion;
					++A;
				}
				if (Y && Y->Variable == K)
				{
					D -= Y->Motion;
					++B;
				}
				if (auto *Axis = M.ResponseAxes.Find(K))
					Axis->BaseDamping += Weight * D.SizeSquared();
			}
		}
	}
	for (auto &Pair : M.ResponseAxes)
	{
		auto &A = Pair.Value;
		A = FitResponseAxis(A.Setting, A.Mass, A.BaseDamping);
	}
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Solve::Follow
