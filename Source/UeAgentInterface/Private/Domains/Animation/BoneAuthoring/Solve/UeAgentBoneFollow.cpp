#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneFollow.h"
#include "Algo/Compare.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneFollowMargins.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneSteps.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentMotionMath.h"
namespace UE::UAI::BoneAuthoring::Solve::Follow
{
namespace
{
bool Invalid(AssetEdit::FIssue &I, const FString &Text)
{
	I = {TEXT("animation_follow_state_invalid"), Text, {TEXT("bone_animation")}};
	I.File = TEXT("animation.hjson");
	return false;
}
FVector Angular(const FQuat &A, const FQuat &B)
{
	FQuat Q = (A * B.Inverse()).GetNormalized();
	if (Q.W < 0.)
		Q = Q * -1.;
	return Q.ToRotationVector();
}
struct FPoint
{
	int32 Query = INDEX_NONE, ParentQuery = INDEX_NONE;
	FVector World = FVector::ZeroVector, RootParent = FVector::ZeroVector;
	bool Parent = false;
};
struct FGroup
{
	bool Ready = false;
	bool IncludeContactCost = false;
	TArray<FPoint> Points;
	TArray<FGoal> Goals;
	TArray<FGoalColumns> Layouts;
	TArray<FGoalQuery> Queries;
	FGoalSample Origin;
	TArray<FJointCoordinates> Carry, Rest;
	TArray<FMargin> Margins;
};
// PrepareMargins can move and restore the pose. Reuse a material point
// only when every input to its analytic differential is still identical.
// Parent anchors depend on the measured history, not just this pose.
bool ReadEndpoint(const Hard::FPlan& P,FGoalPose& C,const FGroup& G,Tracking::FMaterialBasis& Basis,TSharedPtr<FGoalPose>& Probed,
                  int32& Reused,FGoalEvaluation& Points,AssetEdit::FIssue& Issue)
{
	const auto& Pose=C.Rules.GetPose();
	for (int B=0; B<Basis.Used.Num(); ++B)
	{
		if (!Basis.Used[B]) continue;
		const auto& Old=Basis.Chart[B];
		const auto& Now=Pose[B];
		const auto& A=Basis.Component[B];
		FTransform Current;
		AssetEdit::FIssue Probe;
		if (Old.Rotation!=Now.Rotation || Old.Orientation!=Now.Orientation || Old.Slide!=Now.Slide ||
		    Old.Scale!=Now.Scale || !C.Rules.ReadComponentTransform(B,Current,Probe) ||
		    A.GetTranslation()!=Current.GetTranslation() || A.GetRotation()!=Current.GetRotation() ||
		    A.GetScale3D()!=Current.GetScale3D()) Basis.Used[B]=false;
	}
	// Metric and follow have the same ordered material points. A parent
	// transport query adds no numerical consumer when its *frame* has a
	// measured rigid layout in this exact metric (its anchor differs).
	// In that case the complete ordered numerical batch, including both
	// valid perturbation sides and the chart after restoration, is known.
	// If any parent has a numerical support, recompute the whole batch.
	if (Basis.AfterProbes)
	{
		TBitArray<> Rigid(false,Basis.Used.Num());
		bool Same=true;
		for (int J=0; J<G.Points.Num(); ++J)
		{
			const int Bone=G.Queries[G.Points[J].Query].Target->Bone;
			if (Basis.Rows[J].bRigidMaterial) Rigid[Bone]=true;
			for (int B=Bone; B!=INDEX_NONE; B=P.Program->Skeleton.Bones[B].Parent)
				if (!Basis.Used[B]) { Same=false; break; }
		}
		for (const auto& Point : G.Points)
		if (Point.ParentQuery!=INDEX_NONE)
		{
			const auto& Q=G.Queries[Point.ParentQuery];
			if (!Q.Layout->Possible.IsEmpty() && !Rigid[Q.Target->Bone]) { Same=false; break; }
		}
		if (Same) Probed=MoveTemp(Basis.AfterProbes);
	}
	TArray<FGoalQuery> Changed;
	Changed.Reserve(G.Queries.Num());
	Points.Rows.SetNum(G.Queries.Num());
	for (int J=0; J<G.Points.Num(); ++J)
	{
		const auto& Point=G.Points[J];
		int B=G.Queries[Point.Query].Target->Bone;
		while (B!=INDEX_NONE && Basis.Used[B]) B=P.Program->Skeleton.Bones[B].Parent;
		// Keep every numerical query in its original batch. An apparently
		// empty resultant column can still have constrained a difference side.
		if (B==INDEX_NONE && (Probed || !Basis.Rows[J].bNumericSupport))
		{
			auto& Row=Points.Rows[Point.Query];
			Row=MoveTemp(Basis.Rows[J]);
			Basis.Rows[J].Goal=INDEX_NONE; // loaned until the last endpoint use
			Row.Goal=Point.Query;
			++Reused;
		}
		else Changed.Add(G.Queries[Point.Query]);
		if (Point.ParentQuery!=INDEX_NONE) Changed.Add(G.Queries[Point.ParentQuery]);
	}
	FGoalEvaluation Fresh;
	if (!EvaluateQueries(P.Graph,C,P.ComponentWorld,Changed,true,Fresh,Issue)) return false;
	Points.FK=Fresh.FK;
	for (auto& Row : Fresh.Rows) Points.Rows[Row.Goal]=MoveTemp(Row);
	return true;
}
bool SamePointLayout(const FInfluenceGraph& A,const FInfluenceGraph& B)
{
	if (A.CoordinateVariables.Storage && A.CoordinateVariables.Storage==B.CoordinateVariables.Storage &&
	    A.ActiveRuleGroups==B.ActiveRuleGroups) return true;
	if (A.Program!=B.Program || A.Groups.Num()!=B.Groups.Num() || A.ActiveRuleGroups!=B.ActiveRuleGroups ||
	    A.Variables.Num()!=B.Variables.Num() || !Algo::Compare(A.VariableGroup,B.VariableGroup) ||
	    !Algo::Compare(A.BoneVariables,B.BoneVariables) || !Algo::Compare(A.BoneDerivedVariables,B.BoneDerivedVariables)) return false;
	for (int I=0; I<A.Groups.Num(); ++I)
		if (A.Groups[I].LengthCm!=B.Groups[I].LengthCm) return false;
	for (int I=0; I<A.Variables.Num(); ++I)
		if (A.Variables[I].Field!=B.Variables[I].Field || A.Variables[I].Axis!=B.Variables[I].Axis) return false;
	return true;
}
// A prior can use the complete native metric on the same chart. A
// rigid parent transport adds no consumers to the numeric stencil;
// measure only those new parent anchors. If a parent could change
// the stencil, remeasure in the original query order.
bool ReadPrior(const Hard::FPlan& P,const FGroup& G,int Group,const FTransform& World,
               FHistoryJacobian& History,FGoalEvaluation& Prior,AssetEdit::FIssue& Issue)
{
	History.PriorPoints+=G.Points.Num();
	auto Input=*History.Previous;
	auto* Previous=History.Chord;
	if (!Previous || History.Previous!=Previous->MetricSource || Group!=Previous->Group || !Previous->Graph ||
	    G.Points.Num()!=Previous->MetricRows.Num() || G.Points.Num()!=Previous->Anchors.Num() ||
	    World.GetTranslation()!=Previous->MetricComponent.GetTranslation() ||
	    World.GetRotation()!=Previous->MetricComponent.GetRotation() ||
	    World.GetScale3D()!=Previous->MetricComponent.GetScale3D() ||
	    !Algo::Compare(Previous->Graph->Preorder,P.Graph.Preorder) || !Algo::Compare(Previous->Graph->SubtreeEnd,P.Graph.SubtreeEnd) ||
	    !SamePointLayout(*Previous->Graph,P.Graph))
		return EvaluateQueries(P.Graph,Input,World,G.Queries,true,Prior,Issue,true);

	// Both layouts were made by BuildMetric from BoneVariables and
	// BoneDerivedVariables, with an identity anchor plus this translation,
	// an unprojected position channel and the default world origin.
	TBitArray<> Rigid(false,P.Graph.Preorder.Num());
	bool Whole=P.Graph.Groups.Num()==1;
	for (int J=0; J<G.Points.Num(); ++J)
	{
		const auto& Row=Previous->MetricRows[J];
		const auto& Anchor=Previous->Anchors[J];
		const auto& Query=G.Queries[G.Points[J].Query];
		if (Row.Goal!=J || Row.Group!=Group || Row.bMissing || Query.Target->Bone!=Anchor.Bone ||
		    Query.Target->Anchor.GetTranslation()!=Anchor.Local)
			return EvaluateQueries(P.Graph,Input,World,G.Queries,true,Prior,Issue,true);
		if (Row.bRigidMaterial) Rigid[Anchor.Bone]=true;
	}
	TArray<FGoalQuery> Queries;
	Queries.Reserve(G.Queries.Num()-G.Points.Num());
	for (const auto& Pt : G.Points)
		if (Pt.ParentQuery!=INDEX_NONE)
		{
			const auto& Q=G.Queries[Pt.ParentQuery];
			if (!Q.Layout->Possible.IsEmpty() && !Rigid[Q.Target->Bone]) { Whole=false; break; }
			Queries.Add(Q);
		}
	if (Whole)
	{
		FGoalEvaluation Fresh;
		if (!Queries.IsEmpty() && !EvaluateQueries(P.Graph,Input,World,Queries,true,Fresh,Issue,true)) return false;
		Prior.FK=Fresh.FK;
		Prior.Rows.SetNum(G.Queries.Num());
		for (auto& R : Fresh.Rows) Prior.Rows[R.Goal]=MoveTemp(R);
		for (int J=0; J<G.Points.Num(); ++J)
		{
			const int K=G.Points[J].Query;
			auto& R=Prior.Rows[K];
			R=MoveTemp(Previous->MetricRows[J]);
			R.Goal=K;
		}
		History.PriorReuse+=G.Points.Num();
		return true;
	}
	Queries=G.Queries;
	for (int J=0; J<G.Points.Num(); ++J)
		Queries[G.Points[J].Query].MaterialDerivative=&Previous->MetricRows[J];
	if (!EvaluateQueries(P.Graph,Input,World,Queries,true,Prior,Issue,true)) return false;
	History.PriorReuse+=Prior.ReusedAnalyticRows;
	return true;
}
// The second chord needs material motion, not the parent-drag Jacobian.
// Reuse the preceding chord's measured prior when its source, chart,
// supports and component transform are exactly the same. A changed numeric
// parent may affect +/- validity for any row and requires the full batch.
bool ReadChord(const Hard::FPlan& P,const FGroup& G,int Group,const FGoalPose* Pose,const FTransform& World,
               FChordHistory& Previous,FGoalEvaluation& Result)
{
	if (!Pose || Pose!=Previous.Pose || Group!=Previous.Group || !Previous.Graph ||
	    G.Points.Num()!=Previous.Anchors.Num() || World.GetTranslation()!=Previous.Component.GetTranslation() ||
	    World.GetRotation()!=Previous.Component.GetRotation() || World.GetScale3D()!=Previous.Component.GetScale3D()) return false;
	const auto& B=P.Graph;
	if (!SamePointLayout(*Previous.Graph,B)) return false;
	TArray<FGoalQuery> Changed;
	for (int J=0; J<G.Points.Num(); ++J)
	{
		const auto& Point=G.Points[J];
		const auto& Old=Previous.Anchors[J];
		const auto& Material=*G.Queries[Point.Query].Target;
		if (Material.Bone!=Old.Bone || Material.Anchor.GetTranslation()!=Old.Local ||
		    (Point.ParentQuery!=INDEX_NONE)!=Old.HasParent) return false;
		if (!Old.HasParent || G.Queries[Point.ParentQuery].Target->Anchor.GetTranslation()==Old.Parent) continue;
		if (Old.NumericParent) return false;
		Changed.Add(G.Queries[Point.ParentQuery]);
	}
	if (!Changed.IsEmpty())
	{
		auto Input=*Pose;
		FGoalEvaluation Checked;
		AssetEdit::FIssue Probe;
		if (!EvaluateQueries(B,Input,World,Changed,false,Checked,Probe,true)) return false;
	}
	Result.Rows=MoveTemp(Previous.Rows);
	Previous.Pose=nullptr;
	return true;
}
void SaveChord(const Hard::FPlan& P,const FGroup& G,int Group,const FGoalPose* Pose,const FTransform& World,
               FGoalEvaluation& Prior,FChordHistory& Next)
{
	Next.Pose=Pose;
	Next.Graph=&P.Graph;
	Next.Component=World;
	Next.Group=Group;
	Next.Rows.Reset(G.Points.Num());
	Next.Anchors.Reset(G.Points.Num());
	for (const auto& Point : G.Points)
	{
		const auto& Goal=*G.Queries[Point.Query].Target;
		const bool Parent=Point.ParentQuery!=INDEX_NONE;
		Next.Anchors.Add({Goal.Bone,Goal.Anchor.GetTranslation(),
		                  Parent ? G.Queries[Point.ParentQuery].Target->Anchor.GetTranslation() : FVector::ZeroVector,
		                  Parent,Parent && (Prior.Rows[Point.ParentQuery].bNumericSupport || Prior.Rows[Point.ParentQuery].bMissing)});
		Next.Rows.Add(MoveTemp(Prior.Rows[Point.Query]));
	}
}
void Advance(TArray<FJointCoordinates> &Values, const FInfluenceGraph &Graph, TConstArrayView<int32> Columns,
             TConstArrayView<double> Delta, double L)
{
	TMap<int32, FVector> Rotation;
	for (int J = 0; J < Columns.Num(); ++J)
	{
		const auto &V = Graph.Variables[Columns[J]];
		if (V.Field.Component == EJointComponent::Orientation)
			Rotation.FindOrAdd(V.Field.Bone, FVector::ZeroVector)[V.Axis] = Delta[J];
		else
			Increment(V, Delta[J], L, Values[V.Field.Bone]);
	}
	for (const auto &R : Rotation)
		Values[R.Key].Orientation =
		    (FQuat::MakeFromRotationVector(R.Value) * Values[R.Key].Orientation).GetNormalized();
}
void Copy(const FRuleScalar &F, const FJointCoordinates &From, FJointCoordinates &To)
{
	if (F.Component == EJointComponent::Orientation)
		To.Orientation = From.Orientation;
	else
		RuleCompiler::WriteScalar(To, F.Component, RuleCompiler::ReadScalar(From, F.Component));
}
// An instantaneous angular velocity can leave the joint's range over a finite prediction interval.
// Shorten each affected joint's inferred rotation along its own direction.
void AdvanceCarry(TArray<FJointCoordinates>& Values, const Hard::FPlan& Plan, const FRuleCandidate& Current,
                  const FInfluenceGroup& Group, TConstArrayView<int32> Columns, TConstArrayView<double> Delta)
{
	TArray<TPair<int32, FVector>, TInlineAllocator<32>> Starts;
	for (int32 Bone : Group.Bones)
	{
		const auto Mode = Plan.Program->Skeleton.Bones[Bone].Frame.Rotation;
		if (Mode == EJointRotation::Ball || Mode == EJointRotation::RotationVector)
			Starts.Emplace(Bone, Values[Bone].Rotation);
	}
	Advance(Values, Plan.Graph, Columns, Delta, Group.LengthCm);
	for (const auto& [Bone, Start] : Starts)
	{
		FVector& Predicted = Values[Bone].Rotation;
		const auto& Frame = Plan.Program->Skeleton.Bones[Bone].Frame;
		if (Predicted == Start || !Frame.IsWithinAngularChart(Start) || Predicted.ContainsNaN())
			continue;
		const FVector Step = Predicted - Start;
		if (Step.ContainsNaN()) continue;
		double Fraction = 1.;
		const auto First = Frame.Rotation == EJointRotation::Ball ? EJointComponent::Twist : EJointComponent::RotX;
		for (int32 Axis = 0; Axis < 3; ++Axis)
		{
			const auto* Range = Current.GetIntervals().Find({Bone, EJointComponent(int32(First) + Axis)});
			if (!Range || Step[Axis] == 0.) continue;
			const auto& Bound = Step[Axis] > 0. ? Range->Upper : Range->Lower;
			if (Bound)
				Fraction = FMath::Min(Fraction, FMath::Max(0., (*Bound - Start[Axis]) / Step[Axis]));
		}
		if (Fraction == 1. && Frame.IsWithinAngularChart(Predicted)) continue;
		while (!Frame.IsWithinAngularChart(Start + Fraction * Step))
			Fraction *= .5;
		Predicted = Start + Fraction * Step;
	}
}
double Carry(const FVariable& V,const Follow::FHistory& H,double Length,double Seconds)
{
	if (const auto* Rate=H.Previous->Rates.Find(V.Field))
	{
		const auto C=V.Field.Component;
		return (*Rate)[V.Axis]*Seconds/(C>=EJointComponent::SlideX&&C<EJointComponent::ScaleX?Length:1.);
	}
	const auto& End=H.MeasuredEntry?H.MeasuredEntry.GetValue():H.Previous.GetValue();
	const double Dt=H.Before?End.Time.AsDouble()-H.Before->Time.AsDouble():0.;
	return Dt>0.?Seconds/Dt*Difference(V,End.Local[V.Field.Bone],H.Before->Local[V.Field.Bone],Length):0.;
}
bool Prepare(const Hard::FPlan &P, const Tracking::FGroupMetric &M, FGoalPose &Pose, const Hard::FEvaluation &Hard,
             const Tracking::FSettings &S, const FParameters &Params, const FHistory &H, FGroup &G, FStatistics &Stats,
             AssetEdit::FIssue &I, bool bSinglePose)
{
	const auto &Previous = H.Previous.GetValue();
	const auto &Graph = P.Graph;
	const double Length = Graph.Groups[M.Group].LengthCm;
	const auto &RateEnd = H.MeasuredEntry ? H.MeasuredEntry.GetValue() : Previous;
	const double PriorDt = H.Before ? RateEnd.Time.AsDouble() - H.Before->Time.AsDouble() : 0.;
	const double Ratio = PriorDt > 0. ? S.Seconds / PriorDt : 0.;
	G.Carry = Previous.Local;
	G.Rest = Pose.Rules.GetPose();
	TArray<double> Step, Rest;
	Step.Reserve(M.Columns.Num());
	Rest.Reserve(M.Columns.Num());
	for (int K : M.Columns)
	{
		const auto &V = Graph.Variables[K];
		const int B = V.Field.Bone;
		Step.Add(Carry(V,H,Length,S.Seconds));
		const double *Stiff = S.Stiffness.Find(V.Field);
		const auto *Desired = Params.Rest.Find(V.Field);
		Rest.Add((Stiff ? *Stiff : S.DefaultStiffness) > 0.
		             ? Difference(V, Desired ? *Desired : FJointCoordinates(), G.Rest[B], Length)
		             : 0.);
	}
	AdvanceCarry(G.Carry, P, Pose.Rules, Graph.Groups[M.Group], M.Columns, Step);
	for (const auto &It : Params.ModelPrediction)
		Copy(It.Key, It.Value, G.Carry[It.Key.Bone]);
	for (const auto &It : Params.DriveTargets)
		Copy(It.Key, It.Value, G.Carry[It.Key.Bone]);
	if (!PrepareMargins(P, M, Pose, Hard, S, Rest, G.Margins, Stats, I, bSinglePose))
		return false;
	Advance(G.Rest, Graph, M.Columns, Rest, Length);
	for (const auto &Axis : M.ResponseAxes)
	{
		const auto Field = Graph.Variables[Axis.Key].Field;
		Stats.ResponseRest.Add(Field, G.Rest[Field.Bone]);
	}
	// Independent model predictions use the same native FK chart, evaluated once for this step.
	TUniquePtr<FGoalPose> Predicted;
	TSet<int> Driven;
	for (int K : M.Columns)
		if (const auto Field = Graph.Variables[K].Field; Params.DriveTargets.Contains(Field))
			Driven.Add(Field.Bone);
	// A locally driven group can have no primary target solve. Use the same
	// measured contact objective in its follow solve so the requested gap affects it.
	G.IncludeContactCost = !Driven.IsEmpty() && S.ContactResiduals &&
		!Graph.Groups[M.Group].Goals.ContainsByPredicate([&](int Goal) { return Goal >= P.Samples.Num(); });
	if (!Params.ModelPrediction.IsEmpty() || !Driven.IsEmpty())
	{
		Predicted = MakeUnique<FGoalPose>(*P.Program);
		for (int B = 0; B < G.Carry.Num(); ++B)
			Predicted->Rules.SetPose(B, G.Carry[B]);
		for (const auto &Signal : P.Signals)
			Predicted->Rules.SetSignal(Signal.Key, Signal.Value);
		for (TConstSetBitIterator<> It(Graph.ActiveRuleGroups); It; ++It)
			Predicted->Rules.SetGroup(It.GetIndex(), true);
		if (!Predicted->Rules.EvaluateKnown(I))
			return false;
	}
	G.Points.Reserve(M.Points.Num());
	// One-shot interval objectives borrow the immutable quadrature anchors
	// just like their layouts. Reserve all owned goals before taking pointers.
	G.Goals.Reserve((bSinglePose ? 1 : 2)*M.Points.Num());
	G.Queries.Reserve(2*M.Points.Num());

	TMap<int32, int32> ParentLayouts;
	for (const auto &Material : M.Points)
	{
		const int B = Material.Anchor.Bone, Parent = P.Program->Skeleton.Bones[B].Parent;
		const auto *W = Previous.World.Find(B);
		if (!W)
			return Invalid(I, TEXT("No accepted world pose for ") + P.Program->Skeleton.Bones[B].Frame.Name.ToString());
		const FVector Anchor = Material.Anchor.Anchor.GetTranslation(), At = W->TransformPosition(Anchor);
		auto &Point = G.Points.AddDefaulted_GetRef();
		Point.World = At;
		if(const auto* Rate=Previous.BodyRates.Find(B))
		{
			const auto Arm=At-W->GetTranslation();
			const auto Stretch=W->GetRotation().RotateVector(W->GetScale3D()*Anchor*Rate->LogScalePerS);
			Point.World+=S.Seconds*(Rate->LinearCmS+Rate->AngularRadS.Cross(Arm)+Stretch);
		}
		else if (H.Before)
			if (const auto *Pre = H.Before->World.Find(B))
				if (const auto *Measured = RateEnd.World.Find(B))
				{
					const auto Travel=Measured->TransformPosition(Anchor)-Pre->TransformPosition(Anchor);
					Point.World+=Ratio*(H.Period ? H.Period->InverseTransformVector(Travel) : Travel);
				}
		TOptional<FVector> DrivenParentPoint;
		if (Driven.Contains(B))
		{
			FTransform DrivenTransform;
			if (!Predicted->Rules.ReadComponentTransform(B, DrivenTransform, I))
				return false;
			const FVector ComponentPoint = DrivenTransform.TransformPosition(Anchor);
			Point.World = P.ComponentWorld.TransformPosition(ComponentPoint);
			if (Parent == INDEX_NONE)
				DrivenParentPoint = ComponentPoint;
			else
			{
				FTransform ParentTransform;
				if (!Predicted->Rules.ReadComponentTransform(Parent, ParentTransform, I))
					return false;
				DrivenParentPoint = ParentTransform.InverseTransformPosition(ComponentPoint);
			}
		}
		else if (Predicted)
			for (const auto &Value : Params.ModelPrediction)
				if (Graph.Ancestor(Value.Key.Bone, B))
				{
					FTransform C;
					if (!Predicted->Rules.ReadComponentTransform(B, C, I))
						return false;
					Point.World = (C * P.ComponentWorld).TransformPosition(Anchor);
					break;
				}
		// Gravity is a role/span model parameter. Multiple active coordinates share the same physical point.
		double Gravity = Params.DefaultGravityScale;
		int Nearest = INDEX_NONE;
		for (const auto &Entry : Params.GravityScale)
			if (Graph.Ancestor(Entry.Key.Bone, B) && (Nearest == INDEX_NONE || Graph.Ancestor(Nearest, Entry.Key.Bone)))
			{
				Gravity = Nearest == Entry.Key.Bone ? FMath::Max(Gravity, Entry.Value) : Entry.Value;
				Nearest = Entry.Key.Bone;
			}
		Point.World += Params.GravityWorld * (Gravity * S.Seconds * S.Seconds);
		Point.Query = G.Queries.Num();
		const auto* AnchorGoal=bSinglePose ? &Material.Anchor : &G.Goals.Add_GetRef(Material.Anchor);
		G.Queries.Add({AnchorGoal, &M.Layouts[Material.Layout], &G.Origin, Point.Query,false,nullptr,true});
		FVector Y;
		if (DrivenParentPoint)
			Y = *DrivenParentPoint;
		else if (!PreviousParentPoint(Previous, Parent, At, Y))
		{
			++Stats.MissingParent;
			Stats.MissingParentBones.AddUnique(P.Program->Skeleton.Bones[B].Frame.Name);
			continue;
		}
		Point.Parent = true;
		if (Parent == INDEX_NONE)
		{
			Point.RootParent = P.ComponentWorld.TransformPosition(Y);
			continue;
		}
		int *Slot = ParentLayouts.Find(Parent);
		if (!Slot)
		{
			FGoalColumns L;
			L.Group = M.Group;
			L.Possible = Graph.BoneVariables[Parent];
			L.ViaDerived = Graph.BoneDerivedVariables[Parent];
			Slot = &ParentLayouts.Add(Parent, G.Layouts.Add(MoveTemp(L)));
		}
		auto& Target=G.Goals.AddDefaulted_GetRef();
		Target.Bone = Parent;
		Target.Anchor.SetTranslation(Y);
		Point.ParentQuery = G.Queries.Num();
		G.Queries.Add({&Target, nullptr, &G.Origin, *Slot,false,nullptr,true});
	}
	for (const auto &Point : G.Points)
	{
		if (Point.ParentQuery != INDEX_NONE)
		{
			auto &R = G.Queries[Point.ParentQuery];
			R.Layout = &G.Layouts[R.Id];
			R.Id = Point.ParentQuery;
		}
	}
	Stats.Points = M.Points.Num();
	Stats.Variables = M.Columns.Num();
	G.Ready = true;
	return true;
}
// These three history rows always have exactly the same support, including
// explicit zeros and any repeated parent columns. Preserve that order and
// keep the storage inside this interval, with no borrowed view across writes.
struct FPointHistory
{
	using FRow=FHistoryJacobian::FRow;
	FRow* First;
	bool Packed;

	FPointHistory(FHistoryJacobian& History,int32 Start,int64 Largest,bool Joined=false)
	    : First(History.Rows.GetData()+Start),Packed(Largest<=MAX_int32/(3*int64(sizeof(Hard::FCoefficient))))
	{
		if (Largest) ++(Packed ? History.PackedPoints : History.SeparatePoints);
		for (int8 Axis=0; Axis<3; ++Axis)
		{
			if (Packed) First[Axis].Axis=Axis;
			First[Axis].JoinedSupports=Joined;
		}
	}

	template<class F>
	void Write(Hard::FSparse FRow::*Member,int64 Count,F Emit)
	{
		if (!Count) return;
		if (!Packed)
		{
			Emit([&](int Axis,int K,double Value){ (First[Axis].*Member).Add({K,Value}); });
			return;
		}
		auto& Storage=First[0].*Member;
		const int32 Size=int32(Count);
		Storage.SetNumUninitialized(3*Size);
		auto* Data=Storage.GetData();
		int32 Index=0;
		Emit([&](int Axis,int K,double Value) {
			Data[Axis*Size+Index]={K,Value};
			Index+=int(Axis==2);
		});
		checkSlow(Index==Size);
	}
};
void PositionRows(const FGoalRow &Actual, const FGoalRow *Parent, const FVector &Error, double Weight,
                  TArray<Tracking::FResidual> &Out)
{
	const int First=Out.AddDefaulted(3);
	for (int Axis = 0; Axis < 3; ++Axis)
	{
		auto &R = Out[First+Axis];
		R.Value = Error[Axis] * Weight;
		R.Jacobian.Reserve(Actual.Columns.Num());
	}
	// All three components use exactly the same ordered column merge.
	int A = 0, B = 0;
	while (A < Actual.Columns.Num() || (Parent && B < Parent->Columns.Num()))
	{
		const auto *X = A < Actual.Columns.Num() ? &Actual.Columns[A] : nullptr;
		const auto *Y = Parent && B < Parent->Columns.Num() ? &Parent->Columns[B] : nullptr;
		const int K = X && (!Y || X->Variable <= Y->Variable) ? X->Variable : Y->Variable;
		FVector V=FVector::ZeroVector;
		if (X && X->Variable == K)
		{
			V += X->Motion;
			++A;
		}
		if (Y && Y->Variable == K)
		{
			V -= Y->Motion;
			++B;
		}
		for (int Axis=0; Axis<3; ++Axis)
			if (FMath::Abs(V[Axis])>1e-14)
				Out[First+Axis].Jacobian.Add({K,V[Axis]*Weight});
	}
}
void LocalRow(const FInfluenceGraph &Graph, int K, const FJointCoordinates &Value, const FJointCoordinates &Target,
              double L, double W, bool D, TArray<Tracking::FResidual> &Out, double ReferenceStep=0.)
{
	if (!W)
		return;
	const auto &V = Graph.Variables[K];
	auto &R = Out.AddDefaulted_GetRef();
	R.Value = W * (Difference(V, Value, Target, L)-ReferenceStep);
	if (!D)
		return;
	if (V.Field.Component != EJointComponent::Orientation)
	{
		R.Jacobian.Add({K, W});
		return;
	}
	const auto Log = Angular(Value.Orientation, Target.Orientation);
	for (int J : Graph.CoordinateVariables.FindChecked(V.Field))
	{
		FVector Axis = FVector::ZeroVector;
		Axis[Graph.Variables[J].Axis] = 1.;
		const double Val = Motion::Math::RotationDerivative(Log, Axis, true)[V.Axis] * W;
		if (Val != 0.)
			R.Jacobian.Add({J, Val});
	}
}
} // namespace
double Difference(const FVariable &V, const FJointCoordinates &Value, const FJointCoordinates &Base, double L)
{
	const auto C = V.Field.Component;
	if (C == EJointComponent::Orientation)
		return Angular(Value.Orientation, Base.Orientation)[V.Axis];
	const double A = RuleCompiler::ReadScalar(Value, C), B = RuleCompiler::ReadScalar(Base, C);
	return C >= EJointComponent::ScaleX   ? FMath::Loge(A / B)
	       : C >= EJointComponent::SlideX ? (A - B) / L
	                                      : FMath::DegreesToRadians(A - B);
}
void FHistory::Push(FAccepted State)
{
	if (Previous && Previous->Time == State.Time)
	{
		Previous = MoveTemp(State);
		return;
	}
	MeasuredEntry.Reset();
	Period.Reset();
	Before = MoveTemp(Previous);
	Previous = MoveTemp(State);
}
bool Capture(FGoalPose &Pose, const FTransform &Component, Input::FRational At, TConstArrayView<int32> Bones,
             FAccepted &Out, AssetEdit::FIssue &I)
{
	FAccepted Next;
	Next.Component = Component;
	Next.Time = At;
	Next.Local = Pose.Rules.GetPose();
	Next.World.Reserve(Bones.Num());
	for (int B : Bones)
	{
		if (!Pose.Program.Skeleton.Bones.IsValidIndex(B))
			return Invalid(I, TEXT("Invalid history bone."));
		auto Save = [&](int Id) {
			if (Id == INDEX_NONE || Next.World.Contains(Id))
				return true;
			FTransform C;
			if (!Pose.Rules.ReadComponentTransform(Id, C, I))
				return false;
			Next.World.Add(Id, C * Component);
			return true;
		};
		if (!Save(B) || !Save(Pose.Program.Skeleton.Bones[B].Parent))
			return false;
	}
	Out = MoveTemp(Next);
	return true;
}
void SeedInfluence(const FConstraintProgram &P, const FGoalPose &Pose, const FTransform &Component,
                   const Tracking::FSettings &S, const FParameters &Params, const FHistory &H, FInfluenceInputs &Out)
{
	if (!H.Previous)
		return;
	TSet<int32> Moving(Out.MovingBones);
	const auto &RateEnd = H.MeasuredEntry ? H.MeasuredEntry.GetValue() : H.Previous.GetValue();
	const bool ComponentMoves = !Component.Equals(H.Previous->Component, 1e-7) ||
	                            (H.Before && !RateEnd.Component.Equals(H.Before->Component, 1e-7));
	for (int B = 0; B < P.Skeleton.Bones.Num(); ++B)
	{
		const auto &Bone = P.Skeleton.Bones[B];
		if (Bone.MeshIndex == INDEX_NONE)
			continue;
		if (Bone.Parent == INDEX_NONE && (ComponentMoves || Params.DefaultGravityScale > 0.))
		{
			Moving.Add(B);
			continue;
		}
		for (int J = 0; J < int(EJointComponent::Count); ++J)
		{
			const auto C = EJointComponent(J);
			if (!Bone.Frame.IsOpen(C))
				continue;
			const FRuleScalar Field{B, C};
			const auto *Stiff = S.Stiffness.Find(Field);
			const auto *Rest = Params.Rest.Find(Field);
			const auto &Q = H.Previous->Local[B];
			auto Dist = [&](const FJointCoordinates &A, const FJointCoordinates &Base) {
				if (C == EJointComponent::Orientation)
					return Angular(A.Orientation, Base.Orientation).Size();
				return FMath::Abs(Difference({Field, 0}, A, Base, 1.));
			};
			const auto* Rate=H.Previous->Rates.Find(Field);
			if ((Rate ? !Rate->IsNearlyZero(1.e-9) : H.Before && Dist(RateEnd.Local[B], H.Before->Local[B]) > 1.e-9) ||
			    Dist(Pose.Rules.GetPose()[B], Q) > 1.e-8 ||
			    ((Stiff ? *Stiff : S.DefaultStiffness) > 0. && Dist(Q, Rest ? *Rest : FJointCoordinates()) > 1.e-8))
			{
				Moving.Add(B);
				break;
			}
		}
	}
	Out.MovingBones = Moving.Array();
}
bool Seed(const Hard::FPlan &P, FGoalPose &Pose, const Tracking::FSettings &S, const FHistory &H, AssetEdit::FIssue &I)
{
	if (!H.Previous || H.Previous->Local.Num() != Pose.Rules.GetPose().Num())
		return Invalid(I, TEXT("Invalid accepted entry coordinates."));
	P.ApplyRuleInputs(Pose.Rules);
	if (!Pose.Rules.EvaluateKnown(I)) return false;
	auto Q = Pose.Rules.GetPose();
	for (const auto& Group : P.Graph.Groups)
	{
		TArray<double> Delta;
		Delta.Reserve(Group.Variables.Num());
		for (int K : Group.Variables)
		{
			const auto &V = P.Graph.Variables[K];
			const int B = V.Field.Bone;
			Copy(V.Field, H.Previous->Local[B], Q[B]);
			Delta.Add(Carry(V,H,Group.LengthCm,S.Seconds));
		}
		AdvanceCarry(Q, P, Pose.Rules, Group, Group.Variables, Delta);
		for (int B : Group.Bones)
			Pose.Rules.SetPose(B, Q[B]);
	}
	return true;
}
Tracking::FConstrainedObjective Preference(const Hard::FPlan &P, const Tracking::FSettings &S,
                                           const FParameters &Params, const FHistory &H, TArray<FStatistics> &Stats,
                                           FHistoryJacobian* HistoryTerms)
{
	auto Work = MakeShared<TArray<FGroup>>();
	Work->SetNum(P.Graph.Groups.Num());
	Stats.Reset();
	Stats.SetNum(Work->Num());
	return [Work, &P, &S, &Params, &H, &Stats,HistoryTerms](const Tracking::FGroupMetric &M, FGoalPose &Base,
	                                           const Hard::FEvaluation &Hard, bool D, TArray<Tracking::FResidual> &Out,
	                                           AssetEdit::FIssue &Issue) {
		const double Begin = FPlatformTime::Seconds();
		auto &G = (*Work)[M.Group];
		auto &Stat = Stats[M.Group];
		Stat.Group = M.Group;
		if (HistoryTerms)
		{
			HistoryTerms->MaterialReuse=HistoryTerms->HistoryParentsSkipped=0;
			HistoryTerms->NumericMaterial=HistoryTerms->HistoryReuse=0;
		}
		const bool HasBasis=D && HistoryTerms && !G.Ready && !M.Points.IsEmpty() &&
		    HistoryTerms->Endpoint.Rows.Num()==M.Points.Num() && HistoryTerms->Endpoint.Rows[0].Group==M.Group;
		if (!G.Ready && !Prepare(P, M, Base, Hard, S, Params, H, G, Stat, Issue, HistoryTerms != nullptr))
			return false;
		TSharedPtr<FGoalPose> Probed;
		FGoalEvaluation Points;
		if (HasBasis)
		{
			for (const auto& R : HistoryTerms->Endpoint.Rows) HistoryTerms->NumericMaterial+=int(R.bNumericSupport);
			if (!ReadEndpoint(P,Base,G,HistoryTerms->Endpoint,Probed,HistoryTerms->MaterialReuse,Points,Issue)) return false;
		}
		else if (!EvaluateQueries(P.Graph, Base, P.ComponentWorld, G.Queries, D, Points, Issue))
			return false;
		auto& C=Probed ? *Probed : Base;
		TArray<FGoalRow> NativeRows;
		if (HasBasis && HistoryTerms->MetricSource && HistoryTerms->Chord)
			NativeRows=MoveTemp(HistoryTerms->Endpoint.Rows);
		if (HistoryTerms) HistoryTerms->Endpoint={};
		Stat.FK += Points.FK;
		Stat.Evaluations++;
		Stat.Jacobians += D;
		const double L = P.Graph.Groups[M.Group].LengthCm, W = 1. / FMath::Sqrt(double(FMath::Max(1, G.Points.Num())));
		FGoalEvaluation Prior,Before,EndRows;
		if (HistoryTerms) HistoryTerms->Materials.Reset();
		if (HistoryTerms) HistoryTerms->Inertia.Reset(M.Columns.Num());
		auto* Temporal=D && HistoryTerms && HistoryTerms->Previous ? HistoryTerms : nullptr;
		const int Estimated=Out.Num()+G.Points.Num()*(Params.ParentDrag>0. ? 6 : 3)+3*M.Columns.Num()+G.Margins.Num();
		Out.Reserve(Estimated);
		const bool Cycle=Temporal && Temporal->RateEnd && H.Period && H.MeasuredEntry;
		const auto* End=Cycle ? &H.MeasuredEntry.GetValue() : H.Previous ? &H.Previous.GetValue() : nullptr;
		const double Dt=H.Before && End ? End->Time.AsDouble()-H.Before->Time.AsDouble() : 0.;
		const double Ratio=Dt>0. && (!H.MeasuredEntry || Cycle) ? S.Seconds/Dt : 0.;
		if (Temporal)
		{
			Temporal->Rows.Reset();
			Temporal->Rows.Reserve(Estimated);
			auto Read=[&](const FGoalPose* From,const FAccepted& Accepted,FGoalEvaluation& Evaluation) {
				auto Input=*From;
				return EvaluateQueries(P.Graph,Input,Accepted.Component,G.Queries,true,Evaluation,Issue,true);
			};
			if (!ReadPrior(P,G,M.Group,H.Previous->Component,*Temporal,Prior,Issue)) return false;
			const bool NeedBefore=Temporal->Before && H.Before && Ratio>0.;
			auto Velocity=[&](const FGoalPose* From,const FAccepted& Accepted,FGoalEvaluation& Evaluation) {
				if (Temporal->Chord && ReadChord(P,G,M.Group,From,Accepted.Component,*Temporal->Chord,Evaluation))
				{
					Temporal->HistoryReuse+=G.Points.Num();
					Temporal->HistoryParentsSkipped+=G.Queries.Num()-G.Points.Num();
					return true;
				}
				// Parent drag uses only Prior. Other times still validate all
				// queries in order on both sides of every numeric perturbation.
				for (const auto& Point : G.Points)
					if (Point.ParentQuery!=INDEX_NONE) G.Queries[Point.ParentQuery].bValidateOnly=true;
				FGoalEvaluation Full;
				if (!Read(From,Accepted,Full)) return false;
				for (const auto& Point : G.Points)
					if (Point.ParentQuery!=INDEX_NONE) G.Queries[Point.ParentQuery].bValidateOnly=false;
				Temporal->HistoryParentsSkipped+=G.Queries.Num()-G.Points.Num();
				Evaluation.Rows.Reset();
				for (const auto& Point : G.Points) Evaluation.Rows.Add(MoveTemp(Full.Rows[Point.Query]));
				return true;
			};
			if (NeedBefore && !Velocity(Temporal->Before,*H.Before,Before)) return false;
			if (Cycle && !Velocity(Temporal->RateEnd,*H.MeasuredEntry,EndRows)) return false;
		}
		// One material frame may carry several quadrature points. The
		// prescribed coordinates and parent transport are common to the
		// frame, but child and parent point derivatives are still distinct.
		int PriorBone=INDEX_NONE,FrameBone=INDEX_NONE;
		bool Predicted=false;
		FTransform Now;
		const FTransform* At=nullptr;
		auto PointRows=[&](const FHistoryJacobian::FPointInput& Input,const FVector& Error) {
			// An endpoint-only balance also needs the actual material
			// Jacobian for D+ and the Gram, without a history pullback.
			if (!D || !HistoryTerms || Cycle || !HistoryTerms->Point || !HistoryTerms->Point(Out.Num(),Input))
			{
				if (Temporal) ++Temporal->ScalarPoints;
				PositionRows(Input.End,Input.Parent,Error,Input.Weight,Out);
				return false;
			}
			const int First=Out.AddDefaulted(3);
			for (int Axis=0; Axis<3; ++Axis) Out[First+Axis].Value=Error[Axis]*Input.Weight;
			return true;
		};
		for (int MaterialId=0; MaterialId<G.Points.Num(); ++MaterialId)
		{
			const auto &Ref=G.Points[MaterialId];
			const auto &Row = Points.Rows[Ref.Query];
			const auto Bone=G.Queries[Ref.Query].Target->Bone;
			const FVector Value(Row.Actual.X, Row.Actual.Y, Row.Actual.Z);
			if (HistoryTerms) HistoryTerms->Materials.Add({Out.Num(),Bone,Value,W/L});
			if (Temporal && PriorBone!=Bone)
			{
				PriorBone=Bone;
				Predicted=false;
				for (const auto& It : Params.ModelPrediction) Predicted|=P.Graph.Ancestor(It.Key.Bone,Bone);
				for (const auto& It : Params.DriveTargets) Predicted|=It.Key.Bone==Bone;
			}
			const bool Batched=PointRows({Row,nullptr,Temporal && !Predicted ? &Prior.Rows[Ref.Query] : nullptr,
			                               nullptr,!Predicted && !Before.Rows.IsEmpty() ? &Before.Rows[MaterialId] : nullptr,
			                               nullptr,nullptr,W,Ratio,W},(Value-Ref.World)/L);
			if (Temporal && !Batched)
			{
				Temporal->Rows.SetNum(Out.Num());
				if (!Predicted)
				{
					using FRow=FHistoryJacobian::FRow;
					const int32 Largest=FMath::Max3(Prior.Rows[Ref.Query].Columns.Num(),
					    Cycle ? EndRows.Rows[MaterialId].Columns.Num() : 0,
					    Before.Rows.IsEmpty() ? 0 : Before.Rows[MaterialId].Columns.Num());
					FPointHistory History(*Temporal,Out.Num()-3,Largest);
					auto Add=[&](const FGoalRow& Sample,double Scale,Hard::FSparse FRow::*Member) {
						History.Write(Member,Sample.Columns.Num(),[&](auto Store) {
							for (const auto& Term : Sample.Columns)
							{
								const auto V=Cycle && Member!=&FRow::Previous ? H.Period->InverseTransformVector(Term.Motion) : Term.Motion;
								for (int A=0; A<3; ++A) Store(A,Term.Variable,Scale*W*V[A]);
							}
						});
					};
					Add(Prior.Rows[Ref.Query],Cycle ? -1. : -1.-Ratio,&FRow::Previous);
					if (Cycle) Add(EndRows.Rows[MaterialId],-Ratio,&FRow::RateEnd);
					if (!Before.Rows.IsEmpty()) Add(Before.Rows[MaterialId],Ratio,&FRow::Before);
				}
			}
			if (Ref.Parent && Params.ParentDrag > 0.)
			{
				const auto *PR = Ref.ParentQuery != INDEX_NONE ? &Points.Rows[Ref.ParentQuery] : nullptr;
				const FVector Target = PR ? FVector(PR->Actual.X, PR->Actual.Y, PR->Actual.Z) : Ref.RootParent;
				if (Temporal && FrameBone!=Bone)
				{
					FrameBone=Bone;
					const int Parent=P.Program->Skeleton.Bones[Bone].Parent;
					At=Parent==INDEX_NONE ? &H.Previous->Component : H.Previous->World.Find(Parent);
					Now=P.ComponentWorld;
					if (Parent!=INDEX_NONE)
					{
						FTransform Local;
						if (!C.Rules.ReadComponentTransform(Parent,Local,Issue)) return false;
						Now=Local*P.ComponentWorld;
					}
				}
				const double Drag=FMath::Sqrt(Params.ParentDrag*S.Seconds);
				const bool Transported=PointRows({Row,PR,At ? &Prior.Rows[Ref.Query] : nullptr,
				                                   At && PR ? &Prior.Rows[Ref.ParentQuery] : nullptr,nullptr,
				                                   At,At ? &Now : nullptr,W*Drag,Drag,W},(Value-Target)/L);
				if (Temporal && !Transported)
				{
					Temporal->Rows.SetNum(Out.Num());
					if (At)
					{
						const auto& Child=Prior.Rows[Ref.Query].Columns;
						const auto* ParentTerms=PR ? &Prior.Rows[Ref.ParentQuery].Columns : nullptr;
						const int64 Num=int64(Child.Num())+(ParentTerms ? ParentTerms->Num() : 0);
						const bool Joined=ParentTerms && !ParentTerms->IsEmpty() && !Child.IsEmpty() &&
						    Child.Last().Variable>=(*ParentTerms)[0].Variable;
						FPointHistory History(*Temporal,Out.Num()-3,Num,Joined);
						History.Write(&FHistoryJacobian::FRow::Previous,Num,[&](auto Store) {
							auto Add=[&](const auto& Terms,double Sign) {
								for (const auto& Term : Terms)
								{
									const auto D0=Now.TransformVector(At->InverseTransformVector(Term.Motion));
									for (int A=0; A<3; ++A)
										Store(A,Term.Variable,Sign*D0[A]*W*FMath::Sqrt(Params.ParentDrag*S.Seconds));
								}
							};
							Add(Child,-1.);
							if (ParentTerms) Add(*ParentTerms,1.);
						});
					}
				}
			}
		}
		if (Temporal && Temporal->Chord)
		{
			// ReadEndpoint temporarily moved these exact analytic rows out of
			// the native metric. Return them after the point and parent loads
			// have been consumed. Never substitute a remeasured or perturbed
			// row. ReadPrior still checks source, layout, anchor and base value.
			for (int J=0; J<NativeRows.Num(); ++J)
				if (NativeRows[J].Goal==INDEX_NONE)
				{
					NativeRows[J]=MoveTemp(Points.Rows[G.Points[J].Query]);
					NativeRows[J].Goal=J;
				}
			auto& Next=*Temporal->Chord;
			SaveChord(P,G,M.Group,Temporal->Previous,H.Previous->Component,Prior,Next);
			Next.MetricSource=NativeRows.IsEmpty() ? nullptr : Temporal->MetricSource;
			Next.MetricComponent=P.ComponentWorld;
			Next.MetricRows=MoveTemp(NativeRows);
		}
		const double Inv = 1. / FMath::Sqrt(double(FMath::Max(1, M.CoordinateCount)));
		for (int K : M.Columns)
		{
			const auto &V = P.Graph.Variables[K];
			const int B = V.Field.Bone;
			const double *Stiff = S.Stiffness.Find(V.Field);
			const double Hs = S.Seconds * S.Omega * (Stiff ? *Stiff : S.DefaultStiffness);
			const auto &Q = C.Rules.GetPose()[B];
			auto LocalHistory=[&](double Weight,bool Momentum) {
				if (!Temporal || Weight==0.) return;
				Temporal->Rows.SetNum(Out.Num());
				auto& R=Temporal->Rows.Last();
				const auto& Prev=H.Previous->Local[B];
				const double Travel=Momentum && !Params.DriveTargets.Contains(V.Field) &&
				                    !Params.ModelPrediction.Contains(V.Field) ? Ratio : 0.;
				if (V.Field.Component!=EJointComponent::Orientation)
				{
					R.Previous.Add({K,Cycle ? -Weight : -Weight*(1.+Travel)});
					if (Cycle && Travel) R.RateEnd.Add({K,-Weight*Travel});
					if (Travel && Temporal->Before) R.Before.Add({K,Weight*Travel});
					return;
				}
				const auto& Target=Momentum ? G.Carry[B] : Prev;
				const auto Log=Angular(Q.Orientation,Target.Orientation);
				const auto Delta=Q.Orientation*Target.Orientation.Inverse();
				const auto Step=Target.Orientation*Prev.Orientation.Inverse();
				const auto& OldEnd=Cycle ? H.MeasuredEntry->Local[B] : Prev;
				const auto Old=Travel ? OldEnd.Orientation*H.Before->Local[B].Orientation.Inverse() : FQuat::Identity;
				const FVector A=Travel ? Angular(OldEnd.Orientation,H.Before->Local[B].Orientation) : FVector::ZeroVector;
				for (int J : P.Graph.CoordinateVariables.FindChecked(V.Field))
				{
					FVector E=FVector::ZeroVector;
					E[P.Graph.Variables[J].Axis]=1.;
					auto Compose=[&](FVector Spin) {
						return Motion::Math::RotationDerivative(Travel*A,Travel*Motion::Math::RotationDerivative(A,Spin,true),false);
					};
					auto Term=[&](FVector Spin) {
						return -Weight*Motion::Math::RotationDerivative(Log,Delta.RotateVector(Spin),true)[V.Axis];
					};
					R.Previous.Add({J,Term(Step.RotateVector(E)+(Cycle ? FVector::ZeroVector : Compose(E)))});
					if (Cycle && Travel) R.RateEnd.Add({J,Term(Compose(E))});
					if (Travel && Temporal->Before) R.Before.Add({J,Term(Compose(-Old.RotateVector(E)))});
				}
			};
			if (HistoryTerms) HistoryTerms->Inertia.Add(Out.Num());
			LocalRow(P.Graph, K, Q, G.Carry[B], L, Inv * FMath::Sqrt(S.LocalInertia), D, Out);
			LocalHistory(Inv*FMath::Sqrt(S.LocalInertia),true);
			if (S.Responses)
				if (const auto *Axis = M.ResponseAxes.Find(K))
				{
					LocalRow(P.Graph, K, Q, G.Rest[B], L, S.Seconds * FMath::Sqrt(Axis->K), D, Out);
					const auto *Rate = Params.ContinuousRestRates.Find(V.Field);
					const auto Cmp = V.Field.Component;
					const double Unit = Cmp >= EJointComponent::SlideX && Cmp < EJointComponent::ScaleX ? L : 1.;
					const double RefStep = Rate ? S.Seconds * (*Rate)[V.Axis] / Unit : 0.;
					LocalRow(P.Graph, K, Q, H.Previous->Local[B], L, FMath::Sqrt(S.Seconds * Axis->AddedDamping), D,
					         Out, RefStep);
					LocalHistory(FMath::Sqrt(S.Seconds*Axis->AddedDamping),false);
					continue;
				}
			LocalRow(P.Graph, K, Q, G.Rest[B], L, Inv * Hs, D, Out);
			LocalRow(P.Graph, K, Q, H.Previous->Local[B], L, Inv * FMath::Sqrt(2. * S.Zeta * Hs), D, Out);
			LocalHistory(Inv*FMath::Sqrt(2.*S.Zeta*Hs),false);
		}
		MarginResiduals(P, C, Hard, G.Margins, S.Seconds * Params.MarginOmega, D, Out);
		if (G.IncludeContactCost)
			S.ContactResiduals(C, M.Group, D, Out);
		Stat.Rows = Out.Num();
		Stat.Milliseconds += 1000. * (FPlatformTime::Seconds() - Begin);
		return true;
	};
}
bool Optimize(Tracking::FResult &R, FGoalPose &Pose, const Tracking::FSettings &S, const FParameters &Params,
              const FHistory &H, TArray<FStatistics> &Stats, AssetEdit::FIssue &I,
              TConstArrayView<Tracking::FContinuingTarget> PriorOffsets, Tracking::FProbeFollowTrials* ProbeFollow)
{
	if (!R.Plan || !H.Previous || H.Previous->Local.Num() != Pose.Program.Skeleton.Bones.Num() ||
	    (H.Before && (H.Before->Local.Num() != H.Previous->Local.Num() ||
	                  !(H.Before->Time < (H.MeasuredEntry ? H.MeasuredEntry->Time : H.Previous->Time)))) ||
	    !FMath::IsNearlyEqual(R.Plan->At.AsDouble() - H.Previous->Time.AsDouble(), S.Seconds, 1e-9) ||
	    !(S.Seconds > 0.))
		return Invalid(I,
		               TEXT("Follow requires the previous accepted pose on this binding and its actual elapsed time."));
	const auto E = Preference(*R.Plan, S, Params, H, Stats);
	TArray<int32> OldIterations;
	for(const auto& G:R.Groups)OldIterations.Add(G.Iterations);
	if (!Tracking::Refine(R, Pose, S, E, I, PriorOffsets, R.Plan->ProbeRule != INDEX_NONE ? ProbeFollow : nullptr))
		return false;
	for (int J = 0; J < Stats.Num(); ++J)
	{
		Stats[J].Iterations = R.Groups[J].Iterations - OldIterations[J];
		Stats[J].Before = R.Groups[J].SecondaryBefore;
		Stats[J].After = R.Groups[J].SecondaryAfter;
	}
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Solve::Follow
