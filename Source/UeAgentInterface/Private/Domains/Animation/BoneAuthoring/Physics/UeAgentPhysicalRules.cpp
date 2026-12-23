#include "Domains/Animation/BoneAuthoring/Physics/UeAgentPhysicalRules.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneGoalSystem.h"
#include "UeAgentAssetEdit.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace Boundary
{
static double Unit(const FNumericConstraint& Rule)
{
	if (Rule.Kind==EConstraintKind::Region) return 1.;
	if (Rule.Unit==ERuleUnit::Degrees) return UE_DOUBLE_PI/180.;
	if (Rule.Unit==ERuleUnit::Centimeters) return .01;
	return 1.;
}
static bool Lock(const FConstraintProgram& P,const FNumericConstraint& R)
{
	if (R.Kind==EConstraintKind::Lock) return true;
	if (R.Lower<0 || R.Upper<0) return false;
	const auto& A=P.Expressions[R.Lower];
	const auto& B=P.Expressions[R.Upper];
	return R.Lower==R.Upper || (A.Op==ERuleOp::Constant && B.Op==ERuleOp::Constant && A.Number==B.Number);
}
static double Gap(const FConstraintValue& V,bool Region,bool Lower)
{
	return Region ? 1.-FMath::Sqrt(FMath::Max(0.,V.Measured)) : Lower ? V.LowerSlack() : V.UpperSlack();
}
static void Change(const FConstraintProgram& P,const FCoordinate& C,FJointCoordinates& Value,double Amount)
{
	if (C.IsLinear()) Value.Slide[C.Dimension]+=Amount/C.ToSI();
	else if (P.Skeleton.Bones[C.Bone].Frame.Rotation==EJointRotation::Orientation)
	{
		FVector V=FVector::ZeroVector;
		V[C.Dimension]=Amount;
		Value.Orientation=(ExpRotation(V)*Value.Orientation).GetNormalized();
	}
	else Value.Rotation[C.Dimension]+=Amount/C.ToSI();
}
// A convex interval on up to three independent chart coordinates
// can be projected in the inverse-inertia metric inside the impulse
// iteration itself. Conditional or derived radii stay on the general path.
static bool DirectRegion(const FConstraintProgram& P,const FDefinition& Def,const TMap<FRuleScalar,int>& Index,
	TConstArrayView<int32> Map,const FNumericConstraint& R,FRuleStencil& L)
{
	if (R.Kind!=EConstraintKind::Region || R.Axes.IsEmpty() || R.Axes.Num()>3) return false;
	FJointEllipsoid E;
	for (int K=0;K<R.Axes.Num();++K)
	{
		const auto& Axis=P.Expressions[R.Axes[K]];
		const auto& C=P.Expressions[R.Center[K]];
		const auto& N=P.Expressions[R.Negative[K]];
		const auto& U=P.Expressions[R.Positive[K]];
		if (Axis.Op!=ERuleOp::Scalar || C.Op!=ERuleOp::Constant || N.Op!=ERuleOp::Constant ||
			U.Op!=ERuleOp::Constant || !(N.Number>0.) || !(U.Number>0.)) return false;
		const int* A=Index.Find(Axis.Scalar);
		if (!A) return false;
		const auto& D=Def.Coordinates[*A];
		if (!D.IsLinear() && P.Skeleton.Bones[D.Bone].Frame.Rotation==EJointRotation::Orientation) return false;
		for (int J=0;J<K;++J) if (E.Column[J]==Map[*A]) return false;
		E.Column[K]=Map[*A];
		E.Center[K]=C.Number*D.ToSI();
		E.Negative[K]=1./(N.Number*D.ToSI());
		E.Positive[K]=1./(U.Number*D.ToSI());
	}
	E.Count=R.Axes.Num();
	L.Domain=E;
	for (int I:R.Axes) L.Inputs.Add(Index.FindChecked(P.Expressions[I].Scalar));
	return true;
}
}

bool FRuleLines::Prepare(const FConstraintProgram& P,const FDefinition& Def,TConstArrayView<int32> Map,AssetEdit::FIssue& Issue)
{
	Margin.Init(0.,Def.Coordinates.Num());
	TMap<FRuleScalar,int> Index;
	for (int J=0;J<Def.Coordinates.Num();++J)
	{
		const auto& C=Def.Coordinates[J];
		Index.Add({C.Bone,C.Component},J);
	}
	Solve::FInfluenceInputs Uses;
	for (int G=0;G<P.Groups.Num();++G) Uses.ActiveRuleGroups.Add(G);
	for (int I=0;I<P.Rules.Num();++I)
	{
		auto& L=Stencils.AddDefaulted_GetRef();
		L.Id=I;
		const auto& R=P.Rules[I];
		if (Boundary::DirectRegion(P,Def,Index,Map,R,L)) {++Curved;continue;}
		if (R.Measured>=0 && P.Expressions[R.Measured].Op==ERuleOp::Scalar &&
			(R.Lower<0 || P.Expressions[R.Lower].bConstant) && (R.Upper<0 || P.Expressions[R.Upper].bConstant))
			if (const auto* Axis=Index.Find(P.Expressions[R.Measured].Scalar)) L.Scalar=*Axis;
		if (L.Scalar<0) Uses.ChangedRules.Add(I);
		// Compile the actual scalar chart of a piecewise-linear envelope.
		// General expressions continue through the authoritative evaluator.
		if (R.Kind!=EConstraintKind::Interval || R.Measured<0 || Boundary::Lock(P,R)) continue;
		const auto& E=P.Expressions[R.Measured];
		if (E.Op!=ERuleOp::Scalar) continue;
		const int* Out=Index.Find(E.Scalar);
		if (!Out) continue;
		for (int Side=0;Side<2;++Side)
		{
			int Bound=Side?R.Upper:R.Lower;
			if (Bound<0) continue;
			double Sign=1.;
			while (P.Expressions[Bound].Op==ERuleOp::Neg)
			{
				Sign=-Sign;
				Bound=P.Expressions[Bound].Args[0];
			}
			const auto& Curve=P.Expressions[Bound];
			if (Curve.Op!=ERuleOp::Curve || Curve.Points.Num()<2) continue;
			const auto& Arg=P.Expressions[Curve.Args[0]];
			if (Arg.Op!=ERuleOp::Scalar) continue;
			const int* In=Index.Find(Arg.Scalar);
			if (!In || *In==*Out || Map[*In]==Map[*Out]) continue;
			auto Direct=[&](int J)
			{
				const auto& Q=Def.Coordinates[J];
				return Q.IsLinear() || P.Skeleton.Bones[Q.Bone].Frame.Rotation!=EJointRotation::Orientation;
			};
			if (!Direct(*In) || !Direct(*Out)) continue;
			auto& C=Curves.Add_GetRef({I,Side && R.Lower>=0?1:0,Map[*Out],Map[*In],Side==0,true,{}});
			bool Up=false,Down=false;
			for (FVector2D K:Curve.Points)
			{
				K.X*=Def.Coordinates[*In].ToSI();
				K.Y*=Sign*Def.Coordinates[*Out].ToSI();
				if (!C.Knots.IsEmpty())
				{
					Up|=K.Y>C.Knots.Last().Y;
					Down|=K.Y<C.Knots.Last().Y;
				}
				C.Knots.Add(K);
			}
			C.Monotone=!Up || !Down;
		}
	}
	if (Uses.ChangedRules.IsEmpty()) return true;
	Solve::FInfluenceGraph Graph;
	if (!Solve::FInfluenceGraph::Compile(P,{},Uses,Graph,Issue)) return false;
	for (int I:Uses.ChangedRules)
	{
		auto& L=Stencils[I];
		for (int V:Graph.RuleVariables[I])
		{
			const auto& X=Graph.Variables[V];
			if (const int* J=Index.Find(X.Field)) L.Inputs.AddUnique(*J);
			else if (X.Field.Component==EJointComponent::Orientation)
				for (int A:Def.ByBone[X.Field.Bone])
					if (!Def.Coordinates[A].IsLinear() && Def.Coordinates[A].Dimension==X.Axis) L.Inputs.AddUnique(A);
		}
		if (!L.Inputs.IsEmpty()) ++Curved;
	}
	// Differentiate a sparse row once per referenced coordinate. Two
	// coordinates can share a probe exactly when no rule reads both of
	// them (including derived and FK dependencies). There is only one
	// perturbation on a bone per probe, also for an orientation chart.
	TArray<int32> Color;
	Color.Init(INDEX_NONE,Def.Coordinates.Num());
	TArray<TArray<int32>> Users;
	Users.SetNum(Def.Coordinates.Num());
	for (auto& L:Stencils)
	{
		if (L.Domain.Count) continue;
		L.Slopes.SetNumZeroed(L.Inputs.Num());
		for (int A:L.Inputs) Users[A].Add(L.Id);
	}
	for (int A=0;A<Color.Num();++A)
	{
		if (Users[A].IsEmpty()) continue;
		int C=0;
		auto Conflict=[&]()
		{
			for (int J:Def.ByBone[Def.Coordinates[A].Bone]) if (Color[J]==C) return true;
			for (int L:Users[A])
				for (int J:Stencils[L].Inputs) if (Color[J]==C) return true;
			return false;
		};
		while (Conflict()) ++C;
		Color[A]=C;
		if (C>=Probes.Num()) Probes.SetNum(C+1);
		auto& Probe=Probes[C];
		Probe.Axes.AddDefaulted_GetRef().Axis=A;
		for (int L:Users[A])
			Probe.Reads.Add({L,Stencils[L].Inputs.IndexOfByKey(A),{}});
	}
	return true;
}

bool FRuleLines::ProjectEntry(TConstArrayView<FRow> Rows,const FModel& Model,FState& State)
{
	// Normalize turns and travel in the same metric as motion entry.
	constexpr double MetresPerRadian=FMotionResolution::EntryPosition/FMotionResolution::EntryRotation;
	auto Mobility=[&](int J){return Model.Axes[J].Slide ? MetresPerRadian*MetresPerRadian : 1.;};
	const auto Origin=State.Q;
	bool Changed=false;
	for (const auto& Row:Rows)
	{
		if (Row.Region)
		{
			// A ray preserves each component's sign. The opposing radii
			// can differ, so projecting onto an axis-aligned box is wrong.
			const auto& E=*Row.Region;
			double Norm2=0.;
			for (int K=0;K<E.Count;++K)
			{
				const double Y=State.Q[E.Column[K]]-E.Center[K];
				Norm2+=FMath::Square(Y*E.Inverse(K,Y));
			}
			if (Norm2<=1.) continue;
			const double Radius=1./FMath::Sqrt(Norm2);
			for (int K=0;K<E.Count;++K)
			{
				auto& Y=State.Q[E.Column[K]];
				Y=E.Center[K]+(Y-E.Center[K])*Radius;
			}
			Changed=true;
			continue;
		}
		double Error=Row.Target,Norm2=0.;
		for (const auto& T:Row.J)
		{
			Error-=T.Value*(State.Q[T.Column]-Origin[T.Column]);
			Norm2+=Mobility(T.Column)*T.Value*T.Value;
		}
		if ((!Row.Bilateral && Error<=0.) || Error==0. || !(Norm2>0.)) continue;
		const double Delta=Error/Norm2;
		if (!FMath::IsFinite(Delta)) continue;
		for (const auto& T:Row.J) State.Q[T.Column]+=Delta*Mobility(T.Column)*T.Value;
		Changed=true;
	}
	return Changed;
}

double FRuleLines::Violation(const FConstraintProgram& P,const FRuleCandidate& Candidate,int* Witness,double* Fraction,
	TArray<int32>* Unreliable,TConstArrayView<int32> Map) const
{
	double Peak=0.;
	if (Fraction) *Fraction=0.;
	for (const auto& L:Stencils)
	{
		const auto& V=Candidate.GetRows()[L.Id];
		if (!V.bActive) continue;
		const auto& R=P.Rules[L.Id];
		const double U=Boundary::Unit(R);
		const bool Region=R.Kind==EConstraintKind::Region;
		const double Low=V.Lower ? -U*V.LowerSlack() : 0.;
		const double High=V.Upper ? -U*Boundary::Gap(V,Region,false) : 0.;
		const double Value=FMath::Max3(0.,Low,High);
		const double Budget=Region?FMotionResolution::Region:
			(R.Unit==ERuleUnit::Degrees?FMotionResolution::Angle:FMotionResolution::Distance);
		if (Unreliable && Value>Budget)
		{
			if (Map.IsValidIndex(L.Scalar)) Unreliable->AddUnique(Map[L.Scalar]);
			for (int J:L.Inputs) if (Map.IsValidIndex(J)) Unreliable->AddUnique(Map[J]);
		}
		if (Fraction)
		{
			if (Value>*Fraction*Budget)
			{
				*Fraction=Value/Budget;
				if (Witness) *Witness=L.Id;
			}
		}
		else if (Witness && Value>Peak) *Witness=L.Id;
		Peak=FMath::Max(Peak,Value);
	}
	return Peak;
}

// For a straight drift to (x,y), the point K between the ends imposes
//   S*(y-y0) >= |x-x0| * S*(K.y-y0)/|K.x-x0|.
// On either side the quotient of an affine segment by distance is
// monotone. Its running maximum is therefore attained at a previous
// vertex or at x. Their intersection is at most one new knot per piece.
// This is the exact feasible set of this drift, not a convex hull of the
// original admissible poses. The next left state has its own feasible set.
void FJointEnvelope::Visibility(double X0,double Y0,FJointEnvelope& Out) const
{
	if (Out.Original==this && X0==Out.LeftX && Y0==Out.LeftY) return;
	Out.Original=this;
	Out.LeftX=X0;Out.LeftY=Y0;
	Out.Rule=Rule;Out.Side=Side;Out.Input=Input;Out.Output=Output;
	Out.Lower=Lower;Out.Monotone=Monotone;
	Out.Knots.Reset();
	Out.Knots.Reserve(Knots.Num()+2);
	const int Middle=Find(X0);
	const double S=Sign(),At=Value(Middle,X0);
	// Compensate only endpoint roundoff in the reference for a ray.
	// The actual initial pose and the underlying bound are not modified.
	const double Base=S*(Y0-At)>=0.?Y0:At;
	auto Sweep=[&](int Dir,int Start)
	{
		double M=-DBL_MAX;
		double Prev=0.,Prior=S*(At-Base);
		for (int I=Start;I>=0 && I<Knots.Num();I+=Dir)
		{
			const auto& K=Knots[I];
			const double U=Dir*(K.X-X0);
			if (U<=0.) continue;
			const double B=S*(K.Y-Base);
			if (M>-DBL_MAX)
			{
				const double D0=M*Prev-Prior,D1=B-M*U;
				if (D0>0. && D1>0.)
				{
					const double T=Prev+(U-Prev)*(D0/(D0+D1));
					const double X=X0+Dir*T;
					if (Dir*(X-Out.Knots.Last().X)>0. && Dir*(K.X-X)>0.)
						Out.Knots.Emplace(X,Base+S*(M*T));
				}
			}
			const double NewSlope=B/U;
			if (NewSlope>=M) { M=NewSlope; Out.Knots.Add(K); }
			else Out.Knots.Emplace(K.X,Base+S*(M*U));
			Prev=U;Prior=B;
		}
		if (M==-DBL_MAX) return 0.;
		if (M>=0.) return S*Dir*M;
		if (M*Prev>Prior)
		{
			const double X=X0+Dir*(Prior/M);
			if (Dir*(X-Out.Knots.Last().X)>0.) Out.Knots.Emplace(X,Base+S*Prior);
		}
		return 0.;
	};
	Out.LeftSlope=Sweep(-1,Middle-1);
	for (int I=0,J=Out.Knots.Num()-1;I<J;++I,--J) Out.Knots.Swap(I,J);
	if (Middle && Knots[Middle-1].X==X0) Out.Knots.Add(Knots[Middle-1]);
	Out.RightSlope=Sweep(1,Middle);
}

// Intersect a sampled limit with the exact prescribed subspace before
// projecting impulses. At a horizontal end of f, linearizing y <= f(x)
// locally gives no way to move x. For fixed y and monotone f the inverse
// feasible set is a half-line. The segment at its edge gives BOTH the
// exact half-line and the proper boundary reaction in the original axes.
void FRuleLines::Substitute(const FState& State,double H,TArray<FRow>& Rows,TConstArrayView<FRow> Boundaries,bool End)
{
	if (Curves.IsEmpty() || Boundaries.IsEmpty()) return;
	Known.Reset();
	for (const auto& R:Boundaries) if (R.Category==FRow::ECategory::Retained)
	{
		if (Known.IsEmpty()) Known.SetNum(State.Q.Num());
		const int J=R.J[0].Column;
		Known[J]=State.Q[J]+H*(R.Target-(End?State.V[J]:0.));
	}
	if (Known.IsEmpty()) return;
	for (const auto& C:Visible)
	{
		const int First=Stencils[C.Rule].FirstRow;
		if (First<0) continue;
		const auto& X=Known[C.Input];
		const auto& Y=Known[C.Output];
		const double S=C.Lower?1.:-1.;
		const auto& P=C.Knots;
		double K=0.,B=0.;
		auto Segment=[&](int I)
		{
			K=(P[I].Y-P[I-1].Y)/(P[I].X-P[I-1].X);
			B=P[I-1].Y-K*P[I-1].X;
		};
		if (X.IsSet())
		{
			const int I=C.Find(*X);
			K=C.Slope(I);B=C.Value(I,0.);
		}
		else if (Y.IsSet() && C.Monotone)
		{
			const bool OK=S*(*Y-P[0].Y)>=0.;
			int I=1;
			while (I<P.Num() && (S*(*Y-P[I].Y)>=0.)==OK) ++I;
			if (I<P.Num()) Segment(I);
			else if ((OK?1.:-1.)*S*C.LeftSlope<0.)
			{ K=C.LeftSlope;B=C.Value(0,0.); }
			else if ((OK?1.:-1.)*S*C.RightSlope>0.)
			{ K=C.RightSlope;B=C.Value(P.Num(),0.); }
			else if (OK) B=S*P[0].Y>S*P.Last().Y?P[0].Y:P.Last().Y;
			else continue;
		}
		else continue;
		auto& R=Rows[First+C.Side];
		R.Envelope=nullptr;
		R.J.Reset();
		R.Add(C.Output,S);
		R.Add(C.Input,-S*K);
		R.Target=S*(K*State.Q[C.Input]+B-State.Q[C.Output])/H;
		if (End) R.Target+=R.Dot(State.V);
	}
}

bool FRuleLines::Build(const FConstraintProgram& P,const FDefinition& Def,FRuleCandidate& Candidate,
	TConstArrayView<int32> Map,const FState& State,double H,TArray<FRow>& Rows,bool LinearizingEnd,AssetEdit::FIssue& Issue)
{
	using namespace Boundary;
	if (!LinearizingEnd) Margin.Init(0.,Map.Num());
	// Central differences still use the authoritative evaluator, including
	// conditional curves, temporary groups and multi-bone surfaces.
	for (auto& Probe:Probes)
	{
		for (auto& A:Probe.Axes)
			A.Before=Candidate.GetPose()[Def.Coordinates[A.Axis].Bone];
		auto Sample=[&](double Sign)
		{
			for (auto& A:Probe.Axes)
			{
				const auto& C=Def.Coordinates[A.Axis];
				auto Q=A.Before;
				if (Sign) Change(P,C,Q,Sign*(C.IsLinear()?1.e-7:1.e-6));
				Candidate.SetPose(C.Bone,Q);
			}
			return Candidate.EvaluateKnown(Issue);
		};
		if (!Sample(-1.)) return false;
		for (auto& X:Probe.Reads) X.Minus=Candidate.GetRows()[X.Stencil];
		if (!Sample(1.)) return false;
		for (const auto& X:Probe.Reads)
		{
			auto& L=Stencils[X.Stencil];
			const auto& Plus=Candidate.GetRows()[X.Stencil];
			const auto& R=P.Rules[X.Stencil];
			const bool Region=R.Kind==EConstraintKind::Region;
			const double E=Def.Coordinates[L.Inputs[X.Local]].IsLinear()?1.e-7:1.e-6;
			auto Derive=[&](bool Low)
			{
				return Unit(R)*(Gap(Plus,Region,Low)-Gap(X.Minus,Region,Low))/(2.*E);
			};
			L.Slopes[X.Local]={Plus.Lower && X.Minus.Lower?Derive(true):0.,
				Plus.Upper && X.Minus.Upper?Derive(false):0.};
		}
		if (!Sample(0.)) return false;
	}
	for (auto& L:Stencils)
	{
		L.FirstRow=INDEX_NONE;
		const auto V=Candidate.GetRows()[L.Id];
		if (!V.bActive) continue;
		const auto& R=P.Rules[L.Id];
		const bool Region=R.Kind==EConstraintKind::Region,Equal=Lock(P,R);
		const double UnitSize=Unit(R);
		const int Start=L.FirstRow=Rows.Num();
		auto Side=[&](bool Lower)
		{
			auto& Row=Rows.AddDefaulted_GetRef();
			Row.Target=-Gap(V,Region,Lower)*UnitSize/H;
			Row.Bilateral=Equal;
			Row.Category=FRow::ECategory::Limit;
			if (L.Scalar>=0) Row.Add(Map[L.Scalar],Lower?1.:-1.);
		};
		if (V.Lower) Side(true);
		if (V.Upper && !Equal) Side(false);
		if (L.Domain.Count)
		{
			const auto& E=L.Domain;
			auto& Row=Rows[Start];
			Row.Region=&E;
			const double Length=FMath::Sqrt(FMath::Max(0.,V.Measured));
			// All columns belong to the island, including a currently zero
			// derivative at the centre. This gradient also drives soft margins.
			for (int K=0;K<E.Count;++K)
			{
				const int J=E.Column[K];
				const double X=State.Q[J]-E.Center[K];
				const double D=Length>1.e-15 ? -X*FMath::Square(E.Inverse(K,X))/Length : 0.;
				Row.J.Add({J,D});
			}
		}
		else for (int Index=0;Index<L.Inputs.Num();++Index)
		{
			const auto D=L.Slopes[Index];
			const int Column=Map[L.Inputs[Index]];
			int J=Start;
			if (V.Lower)
			{
				if (FMath::Abs(D.X)>1.e-12) Rows[J].Add(Column,D.X);
				++J;
			}
			if (V.Upper && !Equal && FMath::Abs(D.Y)>1.e-12) Rows[J].Add(Column,D.Y);
		}
		const double Span=Region ? 1. : (V.Lower && V.Upper ? *V.Upper-*V.Lower : R.MarginScale)*UnitSize;
		const double Soft=Span*FMath::Clamp(R.MarginSource.IsEmpty()?.1:R.Margin,0.,.5);
		for (int J=Start;J<Rows.Num();++J)
		{
			auto& Row=Rows[J];
			if (LinearizingEnd) Row.Target+=Row.Dot(State.V);
			else if (!Equal && Soft>0. && Soft+Row.Target*H>0.)
			{
				// Apply the gradient to every contributing axis. A region's
				// dimensionless gradient is converted with its local metric.
				const double X=Soft+Row.Target*H;
				double D=0.;
				for (auto T:Row.J) D+=T.Value*T.Value;
				const double Step=Region ? X/FMath::Max(D,1.e-20) : X;
				if (L.Scalar>=0) Margin[L.Scalar]+=Step*Row.J[0].Value;
				else for (auto T:Row.J)
					for (int A:L.Inputs) if (Map[A]==T.Column) { Margin[A]+=Step*T.Value; break; }
			}
		}
	}
	if (!LinearizingEnd) Visible.SetNum(Curves.Num());
	for (int I=0;I<Curves.Num();++I)
	{
		const auto& C=Curves[I];
		if (!LinearizingEnd) C.Visibility(State.Q[C.Input],State.Q[C.Output],Visible[I]);
		const int First=Stencils[C.Rule].FirstRow;
		if (First>=0)
		{
			auto& R=Rows[First+C.Side];
			R.Envelope=&Visible[I];
			R.Piece=INDEX_NONE;
		}
	}
	return true;
}

// The two material coordinates move by h W p. Project the free end
// onto each admissible face in that metric. At a convex vertex the
// reaction can be any positive combination of its two incident normals.
// Only the direction of that combined reaction enters the scalar block.
// The full graph, not its supporting line, is checked after other rows.
bool FStep::EnforceEnvelope(const FModel& Model,const FState& State,double H,FRow& R)
{
	const auto& C=*R.Envelope;
	const int A=C.Input,B=C.Output;
	const double S=C.Sign();
	const double X0=State.Q[A],Y0=State.Q[B];
	const double X=X0+H*(Predicted[A]-(R.Impulse?R.Response[A]*R.Impulse:0.));
	const double Y=Y0+H*(Predicted[B]-(R.Impulse?R.Response[B]*R.Impulse:0.));
	// Unchanged piece: the ordinary scalar projection already is exact.
	if (R.Effective>0. && C.Contains(R.Piece,X))
	{
		const double Next=FMath::Max(0.,R.Impulse+(R.Target-R.Dot(Predicted))/R.Effective);
		if (C.Contains(R.Piece,X+H*R.Response[A]*Next))
		{
			Projection::Apply(R,Next,Predicted);
			return true;
		}
	}
	if (S*(Y-C.Value(C.Find(X),X))>=0.)
	{
		if (R.Impulse) Projection::Apply(R,0.,Predicted);
		return true;
	}

	const auto& U=AxisResponse(Model,A);
	const auto& V=AxisResponse(Model,B);
	const double XX=U[A],XY=(U[B]+V[A])*.5,YY=V[B];
	const double Det=XX*YY-XY*XY;
	double Best=DBL_MAX,P=0.,K=0.,Offset=0.;
	int Piece=INDEX_NONE;
	for (int I=0;I<=C.Knots.Num();++I)
	{
		const double D=C.Slope(I);
		const double Gap=S*(C.Value(I,X)-Y);
		const double Mobility=YY+D*(XX*D-2.*XY);
		if (Gap>0. && Mobility>0.)
		{
			const double T=Gap/Mobility;
			const double At=X+S*T*(XY-D*XX);
			if (C.Contains(I,At) && Gap*T<Best)
			{
				Best=Gap*T;
				P=T; K=D; Offset=C.Value(I,0.); Piece=I;
			}
		}
		if (!I || Det<=1.e-13*XX*YY) continue;
		const double Other=C.Slope(I-1);
		if (S*(D-Other)<=0.) continue;
		const auto& Point=C.Knots[I-1];
		const double Dx=Point.X-X,Dy=Point.Y-Y;
		const double Px=(YY*Dx-XY*Dy)/Det,Py=(XX*Dy-XY*Dx)/Det;
		if (!(S*Py>0.)) continue;
		const double Gradient=-Px/Py;
		if (S*(Gradient-Other)<0. || S*(D-Gradient)<0.) continue;
		const double Cost=Px*Dx+Py*Dy;
		if (Cost>=0. && Cost<Best)
		{
			Best=Cost;
			P=S*Py; K=Gradient; Offset=Point.Y-Gradient*Point.X; Piece=INDEX_NONE;
		}
	}
	if (Best==DBL_MAX || !FMath::IsFinite(P/H)) return false;
	++EnvelopeUpdates;
	if (Piece==INDEX_NONE) ++EnvelopeCorners;
	const double Old=R.Impulse,Next=P/H;
	R.J.Reset();
	R.J.Add({B,S});
	R.J.Add({A,-S*K});
	R.Target=S*(K*X0+Offset-Y0)/H;
	R.Piece=Piece;
	R.ActiveAxes.Reset();
	R.Response.SetNumUninitialized(Predicted.Num());
	for (int I=0;I<Predicted.Num();++I)
	{
		const double Prior=Old?R.Response[I]*Old:0.;
		R.Response[I]=S*(V[I]-K*U[I]);
		Predicted[I]+=Next*R.Response[I]-Prior;
	}
	R.Effective=R.Dot(R.Response);
	R.Impulse=Next;
	return true;
}
}
