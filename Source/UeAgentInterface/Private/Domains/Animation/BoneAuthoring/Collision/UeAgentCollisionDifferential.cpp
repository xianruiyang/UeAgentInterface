#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionRecovery.h"
namespace UE::UAI::BoneAuthoring::Collision
{
using namespace Solve;
void MeasureContour(FObservedPair& Pair,const FRegionPose& A,const FRegionPose& B)
{
	const auto& Sample=Pair.Sample;
	TSharedPtr<FContourGradient> Contour;
	TMap<int,FVector> Vertex[2];
	const FRegionPose* Posed[2]={&A,&B};
	for (const auto& W : Sample.Witnesses)
	{
		if (W.Allowed || W.Kind!=EFeature::Crossing || W.SignedGap) continue;
		const FVector Line=W.Line[1]-W.Line[0];
		const double Length=Line.Size();
		if (!(Length>0.)) continue;
		if (!Contour) Contour=MakeShared<FContourGradient>();
		const FVector Tangent=Line/Length;
		FIntVector Face[2];
		FVector V[2][3],Normal[2];
		bool Located=true;
		for (int S=0; S<2; ++S)
		{
			const auto& P=*Posed[S];
			const int Id=W.Point[S].LocalFace;
			if (!P.Region->Faces.IsValidIndex(Id)) { Located=false; break; }
			Face[S]=P.Region->Faces[Id].Vertices;
			for (int K=0; K<3; ++K) V[S][K]=P.Points[Face[S][K]];
			Normal[S]=((V[S][1]-V[S][0])^(V[S][2]-V[S][0])).GetSafeNormal();
		}
		if (!Located) { Contour->UnresolvedCm+=Length; continue; }
		// Each regular endpoint is constrained to an edge of one face
		// and to the plane of the other. If u and v are their material
		// velocities there, endpoint velocity is u+e*n.(v-u)/(n.e).
		// Accumulate the adjoint at the vertices first. Adjacent segment
		// endpoints then cancel even when split across material faces.
		FVector Gradient[2][3];
		for (auto& Side : Gradient) for (auto& G : Side) G=FVector::ZeroVector;
		for (int End=0; End<2; ++End)
		{
			const auto& X=W.Line[End];
			FVector Weights[2];
			int Owner=INDEX_NONE;
			FVector Transfer=FVector::ZeroVector;
			double Best=0.;
			for (int S=0; S<2; ++S)
			{
				Weights[S]=AnimationSurface::FSurface::Barycentric(V[S][0],V[S][1],V[S][2],X);
				for (int K=0; K<3; ++K)
				{
					const auto& U=V[S][K];
					const auto E=V[S][(K+1)%3]-U;
					const auto Edge=E.GetSafeNormal();
					const double Den=Normal[1-S].Dot(Edge);
					const double Precision=FMath::Max(Pair.GeometryTolerance,Sample.ErrorCm);
					if (FMath::Abs(Den)<=Best || FMath::Abs(Den)*Length<=Precision ||
					    FVector::DistSquared(X,U+Edge*FMath::Clamp((X-U).Dot(Edge),0.,E.Size()))>Precision*Precision) continue;
					Owner=S;
					Best=FMath::Abs(Den);
					Transfer=Normal[1-S]*(Tangent.Dot(Edge)/Den);
				}
			}
			if (Owner==INDEX_NONE) { Located=false; break; }
			for (int S=0; S<2; ++S)
				for (int K=0; K<3; ++K)
					Gradient[S][K]+=(S==Owner ? Tangent-Transfer : Transfer)*((End ? 1. : -1.)*Weights[S][K]);
		}
		if (!Located) { Contour->UnresolvedCm+=Length; continue; }
		for (int S=0; S<2; ++S)
			if (Pair.Candidate[S])
				for (int K=0; K<3; ++K) Vertex[S].FindOrAdd(Face[S][K],FVector::ZeroVector)+=Gradient[S][K];
	}
	if (!Contour) return;
	TMap<FName,int> Bones;
	for (int S=0; S<2; ++S)
		for (const auto& Entry : Vertex[S])
			for (const auto& Influence : Posed[S]->Region->Vertices[Entry.Key].Anchors)
			{
				int* Id=Bones.Find(Influence.Bone);
				if (!Id) Id=&Bones.Add(Influence.Bone,Contour->Loads.AddDefaulted());
				auto& Load=Contour->Loads[*Id];
				Load.Bone=Influence.Bone;
				const FVector Force=Entry.Value*Influence.Weight;
				Load.Translation+=Force;
				for (int K=0; K<3; ++K) Load.Linear[K]+=Force*Influence.Local[K];
			}
	Pair.Contour=MoveTemp(Contour);
}
bool ContourColumns(const Hard::FPlan& P,FGoalPose& Q,const FContourGradient& Contour,
                    Hard::FSparse& Out,AssetEdit::FIssue& Issue)
{
	// Component SRT is affine in the local anchor, even for nonuniform
	// scale. Four anchor responses recover its full differential once
	// per contributing bone instead of once per intersection endpoint.
	const auto& Graph=P.Graph;
	TArray<FGoal> Goals;
	TArray<FGoalColumns> Layouts;
	TArray<FVector> Forces;
	for (const auto& Load : Contour.Loads)
	{
		const int* Bone=P.Program->Skeleton.IndexByName.Find(Load.Bone);
		if (!Bone || Graph.BoneVariables[*Bone].IsEmpty()) continue;
		const auto& Columns=Graph.BoneVariables[*Bone];
		const int Group=Graph.VariableGroup[Columns[0]];
		if (Group==INDEX_NONE) continue;
		const double L=Graph.Groups[Group].LengthCm;
		FVector Origin=Load.Translation;
		for (int K=0; K<4; ++K)
		{
			FVector At=FVector::ZeroVector,Force=Origin;
			if (K<3) { At[K]=L; Force=Load.Linear[K]/L; Origin-=Force; }
			if (Force.IsZero()) continue;
			auto& Goal=Goals.AddDefaulted_GetRef();
			Goal.Bone=*Bone;
			Goal.Anchor=FTransform(At);
			auto& Layout=Layouts.AddDefaulted_GetRef();
			Layout.Group=Group;
			Layout.Possible=Columns;
			Layout.ViaDerived=Graph.BoneDerivedVariables[*Bone];
			Forces.Add(Force*L);
		}
	}
	if (Goals.IsEmpty()) return true;
	TArray<FGoalQuery> Queries;
	FGoalSample Absolute;
	for (int I=0; I<Goals.Num(); ++I) Queries.Add({&Goals[I],&Layouts[I],&Absolute,I});
	FGoalEvaluation Eval;
	if (!EvaluateQueries(Graph,Q,FTransform::Identity,Queries,true,Eval,Issue,true)) return false;
	TMap<int,double> Terms;
	for (int I=0; I<Eval.Rows.Num(); ++I)
		for (const auto& C : Eval.Rows[I].Columns)
			Terms.FindOrAdd(C.Variable)+=Forces[I].Dot(P.ComponentWorld.TransformVector(C.Motion));
	for (const auto& T : Terms) if (T.Value!=0.) Out.Add({T.Key,T.Value});
	return true;
}
bool RelativeColumns(const Hard::FPlan &P, FGoalPose &Q, const FObservedPair &Pair, const FWitness &W,
                     TArray<FColumn> &Out, AssetEdit::FIssue &Issue, const FTransform* ComponentWorld)
{
	Out.Reset();
	const auto &Graph = P.Graph;
	TArray<FGoal> Goals;
	TArray<FGoalColumns> Layouts;
	TArray<double> Weights;
	TArray<FGoalQuery> Queries;
	FGoalSample Absolute;
	for (int Side = 0; Side < 2; ++Side)
	{
		if (!Pair.Candidate[Side])
			continue;
		for (const auto &Anchor : W.Point[Side].Anchors)
		{
			const int *Bone = P.Program->Skeleton.IndexByName.Find(Anchor.Bone);
			if (!Bone || !FMath::IsFinite(Anchor.Weight) || Anchor.Weight <= 0.)
			{
				Issue.Message = FString::Printf(TEXT("Invalid material anchor for side %d face %d: bone=%s, bound=%d, weight=%.9g."),
				    Side, W.Point[Side].Triangle, *Anchor.Bone.ToString(), Bone != nullptr, Anchor.Weight);
				return false;
			}
			const auto &Columns = Graph.BoneVariables[*Bone];
			if (Columns.IsEmpty())
				continue;
			const int Group = Graph.VariableGroup[Columns[0]];
			if (Group == INDEX_NONE)
				continue;
			auto &Goal = Goals.AddDefaulted_GetRef();
			Goal.Bone = *Bone;
			Goal.Anchor = FTransform(Anchor.Local);
			auto &Layout = Layouts.AddDefaulted_GetRef();
			Layout.Group = Group;
			Layout.Possible = Columns;
			Layout.ViaDerived = Graph.BoneDerivedVariables[*Bone];
			Weights.Add((Side == 0 ? -1. : 1.) * Anchor.Weight * Graph.Groups[Group].LengthCm);
		}
	}
	if (Goals.IsEmpty())
		return true;
	for (int I = 0; I < Goals.Num(); ++I)
		Queries.Add({&Goals[I], &Layouts[I], &Absolute, I});
	FGoalEvaluation E;
	// Linear skinning evaluates the bone in component space first, then applies the actual component SRT.
	if (!EvaluateQueries(Graph, Q, FTransform::Identity, Queries, true, E, Issue, true))
		return false;
	TMap<int, FVector> Accumulated;
	for (int J = 0; J < E.Rows.Num(); ++J)
		for (const auto &C : E.Rows[J].Columns)
			Accumulated.FindOrAdd(C.Variable, FVector::ZeroVector) +=
			    (ComponentWorld ? *ComponentWorld : P.ComponentWorld).TransformVector(C.Motion) * Weights[J];
	for (const auto &C : Accumulated)
		if (!C.Value.IsNearlyZero(1.e-10))
			Out.Add({C.Key, C.Value});
	Out.Sort([](const auto &A, const auto &B) { return A.Variable < B.Variable; });
	return true;
}
bool VelocityRow(const FNormalDrive &Drive, Hard::FLinearRow &Out)
{
	if (!Drive.Normal.IsNormalized() || !FMath::IsFinite(Drive.ExplicitCmS))
		return false;
	Out = {};
	Out.B = -Drive.ExplicitCmS;
	for (const auto &C : Drive.Columns)
	{
		const double V = Drive.Normal.Dot(C.Relative);
		if (!FMath::IsFinite(V))
			return false;
		if (!FMath::IsNearlyZero(V, 1.e-10))
			Out.A.Add({C.Variable, V});
	}
	return true;
}
bool RecoveryStep(TConstArrayView<double> Metric, int N, TConstArrayView<Hard::FLinearRow> Original,
                  TConstArrayView<FGapRow> Gaps, double Trust, double Damping, FStepSolution &Out)
{
	Out = {};
	if (N <= 0 || (Metric.Num() != N && Metric.Num() != N * N) || !(Trust > 0.) || !(Damping > 0.))
		return false;
	int Count = N;
	for (const auto &G : Gaps)
		Count += !G.Protect;
	TArray<double> H, F, X;
	H.Init(0., Count * Count);
	F.Init(0., Count);
	X = F;
	for (int I = 0; I < N; ++I)
		for (int J = 0; J < N; ++J)
			H[I * Count + J] = Damping * (Metric.Num() == N ? (I == J ? Metric[I] : 0.) : Metric[I * N + J]);
	TArray<Hard::FLinearRow> Bounds(Original);
	for (int I = 0; I < N; ++I)
	{
		Bounds.Add({{{I, 1.}}, -Trust});
		Bounds.Add({{{I, -1.}}, -Trust});
	}
	int Slack = N;
	for (const auto &G : Gaps)
	{
		Hard::FLinearRow Row{G.Gradient, -G.Gap};
		if (!G.Protect)
		{
			H[Slack * Count + Slack] = 1.;
			Row.A.Add({Slack, 1.});
			Bounds.Add({{{Slack, 1.}}, 0.});
			X[Slack++] = FMath::Max(0., -G.Gap);
		}
		Bounds.Add(MoveTemp(Row));
	}
	Hard::FQPSolution Solution;
	const auto Status = Hard::ActiveSet(H, F, Bounds, X, 20, Solution);
	if (Status == Hard::EQP::Invalid || Solution.X.Num() != Count)
		return false;
	Out.Delta.Append(Solution.X.GetData(), N);
	Out.Slack.Append(Solution.X.GetData() + N, Count - N);
	Out.Factors = Solution.Factorizations;
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Collision
