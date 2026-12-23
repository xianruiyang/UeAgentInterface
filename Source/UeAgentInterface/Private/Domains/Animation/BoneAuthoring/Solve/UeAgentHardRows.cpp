#include "Domains/Animation/BoneAuthoring/Solve/UeAgentHardDomain.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationInput.h"
#include <cmath>

namespace UE::UAI::BoneAuthoring::Solve::Hard
{
namespace
{
constexpr double Rad = UE_DOUBLE_PI / 180.;
enum class ESide : uint8
{
	Lock,
	Lower,
	Upper,
	Region,
	Fixed
};
struct FNumeric
{
	int32 Row = 0, Rule = INDEX_NONE, Fixed = INDEX_NONE;
	ESide Side = ESide::Lock;
};
double Raw(const FNumeric &N, const FRuleCandidate &C, const FPlan &P)
{
	if (N.Fixed != INDEX_NONE)
	{
		const auto &F = P.Fixed[N.Fixed];
		return RuleCompiler::ReadScalar(C.GetPose()[F.Field.Bone], F.Field.Component) -
		       RuleCompiler::ReadScalar(F.Value, F.Field.Component);
	}
	const auto &R = C.GetRows()[N.Rule];
	if (N.Side == ESide::Region)
		return 1. - R.Measured;
	return N.Side == ESide::Upper ? R.UpperSlack() : R.LowerSlack();
}
const TCHAR *Unit(ERuleUnit U)
{
	return U == ERuleUnit::Degrees ? TEXT("deg") : U == ERuleUnit::Centimeters ? TEXT("cm") : TEXT("ratio");
}
double Tolerance(ERuleUnit U)
{
	return U == ERuleUnit::Ratio ? 1e-5 : .001;
}
int32 GroupOf(const FInfluenceGraph &G, TConstArrayView<int32> V)
{
	return V.IsEmpty() ? INDEX_NONE : G.VariableGroup[V[0]];
}
void Add(FRow::FTerms &D, int32 K, double V)
{
	if (FMath::Abs(V) > 1e-12)
		D.Add({K, V});
}
// A scalar bound f(q_j) only needs two coordinates. Evaluate the same
// two-sided stencil as the general rule path, including knots and clamped
// tails, without perturbing FK or invalidating unrelated rule consumers.
// Derived fields and nonlinear expressions keep the full evaluator.
constexpr double RuleStep = 1.e-4;
bool ScalarCurve(const FPlan& P, const FRuleCandidate& Pose, FRuleScalar Field,
                 const FRuleExpr& Bound, ESide Side, TConstArrayView<int32> Columns, FRow::FTerms& Out)
{
	if (Bound.Op != ERuleOp::Curve || Bound.Args.Num() != 1) return false;
	const auto& Driver = P.Program->Expressions[Bound.Args[0]];
	if (Driver.Op != ERuleOp::Scalar) return false;
	const auto Input = Driver.Scalar;
	const auto& Graph = P.Graph;
	auto Direct = [&](FRuleScalar Q) {
		const auto* Vars = Graph.CoordinateVariables.Find(Q);
		if (Vars && Vars->Num()) return Vars->Num() == 1 && Graph.Variables[(*Vars)[0]].Field == Q;
		return !P.Program->Derived.ContainsByPredicate([&](const auto& D){ return D.Target == Q; });
	};
	if (!Direct(Field) || !Direct(Input)) return false;
	const auto& Chart = Pose.GetPose();
	FRow::FTerms Terms;
	for (int K : Columns)
	{
		const auto& Variable = Graph.Variables[K];
		if (Variable.Field != Field && Variable.Field != Input) continue;
		const double L = Graph.Groups[Graph.VariableGroup[K]].LengthCm;
		auto Value = [&](double Step, double& Result) {
			auto Q = Chart[Variable.Field.Bone];
			if (!Increment(Variable, Step, L, Q)) return false;
			auto At = [&](FRuleScalar S) {
				return RuleCompiler::ReadScalar(S == Variable.Field ? Q : Chart[S.Bone], S.Component);
			};
			const double Delta = At(Field) - RuleCompiler::Curve(Bound.Points, At(Input));
			Result = Side == ESide::Upper ? -Delta : Delta;
			return FMath::IsFinite(Result);
		};
		double High, Low;
		if (!Value(RuleStep, High) || !Value(-RuleStep, Low)) return false;
		Add(Terms, K, (High - Low) / (2. * RuleStep));
	}
	Out = MoveTemp(Terms);
	return true;
}
bool UniformPositive(FVector S)
{
	return S.X > 0. && S.Y > 0. && S.Z > 0. && FMath::Abs(S.X - S.Y) <= 1e-10 * S.X &&
	       FMath::Abs(S.X - S.Z) <= 1e-10 * S.X;
}
} // namespace
FVector ContactError(bool Angular, uint8 Axes, const FVector4d& Target, const FVector4d& Actual)
{
	if (Angular)
	{
		const FQuat A(Target.X,Target.Y,Target.Z,Target.W), B(Actual.X,Actual.Y,Actual.Z,Actual.W);
		FQuat D = (A.Inverse()*B).GetNormalized();
		if (D.W < 0.) D = D * -1.;
		const FVector V(D.X,D.Y,D.Z);
		const double S = V.Size();
		return S == 0. ? FVector::ZeroVector : V * (2.*FMath::Atan2(S,D.W)/(S*Rad));
	}
	FVector Error = FVector(Actual) - FVector(Target);
	for (int AxisId=0; AxisId<3; ++AxisId)
		if (!(Axes & (1 << AxisId))) Error[AxisId] = 0.;
	return Error;
}
namespace
{
double RoundUpper(double X) { return std::nextafter(X, DBL_MAX); }
double RoundLower(double X) { return std::nextafter(X, -DBL_MAX); }
FString ProofTime(const FPlan& P, const FFrame& Frame)
{
	return FString::Printf(TEXT("%s at %lld/%lld s (%s)"),
		Frame.Snapshot ? *Frame.Snapshot->Owner : TEXT("binding in lock source"),
		P.At.Numerator, P.At.Denominator, P.Left ? TEXT("incoming") : TEXT("outgoing"));
}
bool ExplicitAnchor(const FPlan& P, const FFrame& F, int J)
{
	const int Id = P.ContactRows[J].Contact;
	if (P.ContactRows[J].Soft || !F.Contacts.IsValidIndex(Id) || F.Contacts[Id].Keep) return false;
	return P.Graph.Goals[J].ReferenceBone != INDEX_NONE ||
	       !F.EditedExternalBindings.Contains(F.Contacts[Id].Reference.Binding);
}
FQuat DesiredRotation(const FPlan& P, int J)
{
	const auto& G = P.Graph.Goals[J];
	const auto R = G.ReferenceBone == INDEX_NONE ? P.Samples[J].FrozenReferenceWorld.GetRotation() :
	                                              G.ReferenceAnchor.GetRotation();
	const auto& V = P.Samples[J].Expected.Value;
	return (R * FQuat(V.X,V.Y,V.Z,V.W) * G.Anchor.GetRotation().Inverse()).GetNormalized();
}
// atan2 of the vector and scalar parts avoids the acos condition number near
// identity. Budget arithmetic on normalized doubles, rounding all gaps down.
bool Separated(const FQuat& A, const FQuat& B, double Radius, FString& Detail)
{
	const FQuat D = (A.Inverse()*B).GetNormalized();
	const double Angle = FMath::RadiansToDegrees(2.*FMath::Atan2(FVector(D.X,D.Y,D.Z).Size(), FMath::Abs(D.W)));
	constexpr double RoundoffDegrees = 1.e-6;
	const double Gap = RoundLower(RoundLower(Angle-RoundoffDegrees) - RoundUpper(Radius+AngularContactToleranceDegrees));
	if (!(Gap>0.)) return false;
	Detail = FString::Printf(TEXT("Centers %s and %s, distance %.12g deg, radii %.12g + %.12g deg, numerical allowance %.9g deg, strict gap %.12g deg."),
		*A.ToString(), *B.ToString(), Angle, Radius, AngularContactToleranceDegrees, RoundoffDegrees, Gap);
	return true;
}
} // namespace

void CheckFixedContacts(FPlan& P, const FFrame& Frame)
{
	for (int J=0; J<P.Samples.Num(); ++J)
	{
		const auto& G = P.Graph.Goals[J];
		if (G.Channel!=EGoalChannel::Orientation || G.Axes!=7 || !ExplicitAnchor(P,Frame,J)) continue;
		const auto& Bone = P.Program->Skeleton.Bones[G.Bone];
		const FQuat Wanted = DesiredRotation(P,J);
		FString Detail;
		for (int I=0; I<J; ++I)
		{
			const auto& H = P.Graph.Goals[I];
			if (H.Bone!=G.Bone || H.Channel!=G.Channel || H.Axes!=7 || H.ReferenceBone!=G.ReferenceBone ||
			    !ExplicitAnchor(P,Frame,I)) continue;
			if (!Separated(Wanted,DesiredRotation(P,I),AngularContactToleranceDegrees,Detail)) continue;
			P.CertifiedLockConflict = FEvidence{G.Source,H.Source,FString::Printf(
				TEXT("%s: two simultaneous orientation locks on %s, anchor offsets removed in %s. %s"),
				*ProofTime(P,Frame), *Bone.Frame.Name.ToString(), G.ReferenceBone==INDEX_NONE ? TEXT("frozen world") :
				*P.Program->Skeleton.Bones[G.ReferenceBone].Frame.Name.ToString(), *Detail)};
			return;
		}

		if (G.ReferenceBone==INDEX_NONE || Bone.Parent!=G.ReferenceBone || !Bone.Frame.bHasReference ||
		    Bone.Frame.Rotation==EJointRotation::Orientation) continue;
		// In a fixed chart the exponential is nonexpansive in rotation-vector
		// coordinates. For swing*twist add the two distances by bi-invariance.
		// Conservatively include the full fixed-orientation tolerance too.
		FJointCoordinates Center;
		double Radius = AngularContactToleranceDegrees;
		bool Bounded = true;
		TArray<FString> Bounds;
		for (int C=0; C<int(EJointComponent::Orientation); ++C)
		{
			const auto Component=EJointComponent(C);
			if (!Bone.Frame.IsOpen(Component)) continue;
			bool Found=false;
			for (int R : P.Rules)
			{
				const auto& Rule=P.Program->Rules[R];
				if (Rule.Measured==INDEX_NONE || Rule.Lower==INDEX_NONE || Rule.Upper==INDEX_NONE) continue;
				const auto& M=P.Program->Expressions[Rule.Measured];
				const auto& Lo=P.Program->Expressions[Rule.Lower];
				const auto& Hi=P.Program->Expressions[Rule.Upper];
				if (M.Op!=ERuleOp::Scalar || M.Scalar!=FRuleScalar{G.Bone,Component} ||
				    Lo.Op!=ERuleOp::Constant || Hi.Op!=ERuleOp::Constant || Lo.Number>Hi.Number ||
				    FMath::Max(FMath::Abs(Lo.Number),FMath::Abs(Hi.Number))>36000.) continue;
				const double Mid=(Lo.Number+Hi.Number)*.5;
				RuleCompiler::WriteScalar(Center,Component,Mid);
				Radius=RoundUpper(Radius+RoundUpper(RoundUpper(FMath::Max(Mid-Lo.Number,Hi.Number-Mid))+Tolerance(Rule.Unit)));
				Bounds.Add(FString::Printf(TEXT("%s [%.12g,%.12g] +/- %.9g deg"),
					*FString::Join(Rule.Source,TEXT(".")),Lo.Number,Hi.Number,Tolerance(Rule.Unit)));
				Found=true;
				break;
			}
			if (!Found) { Bounded=false; break; }
		}
		FTransform Local;
		FString Why;
		if (!Bounded || Radius>=180. || !BuildLocalPose(Bone.Frame,Center,Local,Why) ||
		    !Separated(Wanted,Local.GetRotation(),Radius,Detail)) continue;
		P.CertifiedLockConflict=FEvidence{G.Source,{TEXT("bones"),Bone.Frame.Name.ToString()},
			FString::Printf(TEXT("%s: explicit orientation on %s relative to parent %s, both anchors removed. %s Fixed precision %.9g deg. Bounds: %s."),
				*ProofTime(P,Frame),*Bone.Frame.Name.ToString(),*P.Program->Skeleton.Bones[Bone.Parent].Frame.Name.ToString(),
				*Detail,AngularContactToleranceDegrees,Bounds.IsEmpty()?TEXT("fixed joint"):*FString::Join(Bounds,TEXT(", ")))};
		return;
	}
}
void CheckLockedChain(FPlan& P, const FFrame& Frame)
{
	if (P.CertifiedLockConflict || P.Samples.Num()<2 || !UniformPositive(P.ComponentWorld.GetScale3D())) return;
	const auto& Bones=P.Program->Skeleton.Bones;
	auto Locked=[&](int J) {
		const auto& G=P.Graph.Goals[J];
		return G.Channel==EGoalChannel::Position && G.Axes==7 && G.ReferenceBone==INDEX_NONE &&
		       ExplicitAnchor(P,Frame,J) && P.Graph.Groups.IsValidIndex(P.Graph.Layout[J].Group);
	};
	auto Target=[&](int J) {
		const auto& S=P.Samples[J];
		return S.FrozenReferenceWorld.GetLocation()+S.FrozenReferenceWorld.GetRotation().RotateVector(FVector(S.Expected.Value));
	};
	auto Tol=[&](int J) { return PositionContactToleranceCm(P.Graph.Groups[P.Graph.Layout[J].Group].LengthCm); };
	for (int Tip=0; Tip<P.Samples.Num(); ++Tip)
	{
		if (!Locked(Tip)) continue;
		for (int Base=0; Base<P.Samples.Num(); ++Base)
		{
			if (Tip==Base || !Locked(Base)) continue;
			const int A=P.Graph.Goals[Base].Bone, B=P.Graph.Goals[Tip].Bone;
			if (A==B) continue;
			TArray<int, TInlineAllocator<32>> Chain;
			for (int I=B; I!=INDEX_NONE; I=Bones[I].Parent) Chain.Add(I);
			const int Start=Chain.IndexOfByKey(A);
			if (Start==INDEX_NONE) continue;
			// Bound segment lengths from the definition, never from a trial pose.
			// Allow all rotations and the scalar precision of every closed axis.
			double SMin=P.ComponentWorld.GetScale3D().GetMin(), SMax=P.ComponentWorld.GetScale3D().GetMax();
			double Sum=0., Largest=0.;
			TArray<FString> Segments;
			auto Segment=[&](const FString& Name, double Length, double Error) {
				const double Lo=FMath::Max(0., RoundLower(RoundLower(Length-Error)*SMin));
				const double Hi=RoundUpper(RoundUpper(Length+Error)*SMax);
				Sum=RoundUpper(Sum+Hi);
				Largest=FMath::Max(Largest,RoundLower(Lo+Hi));
				Segments.Add(FString::Printf(TEXT("%s [%.12g,%.12g]"),*Name,Lo,Hi));
			};
			bool Rigid=true;
			for (int K=Chain.Num()-1; K>=0; --K)
			{
				const int I=Chain[K];
				const auto& F=Bones[I].Frame;
				if (!F.bHasReference || F.ScaleAxes || !UniformPositive(F.ZeroLocal.GetScale3D()) ||
				    (K<Start && F.SlideAxes) || P.Program->Derived.ContainsByPredicate([&](const auto& D) {
					    return D.Target.Bone==I && D.Target.Component>=EJointComponent::SlideX;
				    }))
				{ Rigid=false; break; }
				if (K<Start) Segment(F.Name.ToString(),F.ZeroLocal.GetTranslation().Size(),.001*FMath::Sqrt(3.));
				SMin=RoundLower(RoundLower(SMin*F.ZeroLocal.GetScale3D().GetMin())*(1.-1.e-5));
				SMax=RoundUpper(RoundUpper(SMax*F.ZeroLocal.GetScale3D().GetMax())*(1.+1.e-5));
				if (I==A || I==B)
				{
					const auto Offset=P.Graph.Goals[I==A ? Base : Tip].Anchor.GetTranslation();
					if (!Offset.IsZero()) Segment(F.Name.ToString()+TEXT(".anchor"),Offset.Size(),0.);
				}
			}
			if (!Rigid) continue;
			const double Min=FMath::Max(0.,RoundLower(Largest-Sum)), Max=Sum;
			const auto U=Target(Base), V=Target(Tip);
			const double D=FVector::Distance(U,V);
			const double Error=RoundUpper(1.e-8*(1.+Sum+U.Size()+V.Size()+FVector(P.Samples[Base].Expected.Value).Size()+
			                                FVector(P.Samples[Tip].Expected.Value).Size())*(Chain.Num()+1));
			const double Allowance=RoundUpper(RoundUpper(Tol(Base)+Tol(Tip))+Error);
			const double Lo=FMath::Max(0.,RoundLower(D-Allowance)), Hi=RoundUpper(D+Allowance);
			const double Gap=RoundLower(FMath::Max(Min-Hi,Lo-Max));
			if (!(Gap>0.) || !FMath::IsFinite(Gap)) continue;
			P.CertifiedLockConflict=FEvidence{P.Graph.Goals[Base].Source,P.Graph.Goals[Tip].Source,
				FString::Printf(TEXT("%s: simultaneous position locks %s and %s. Frozen world centers %s, %s; distance %.12g cm, radii %.12g + %.12g cm, numerical allowance %.12g cm. Required [%.12g,%.12g], reachable enclosure [%.12g,%.12g] cm, strict gap %.12g cm. All rotations, fixed scales and offsets: %s."),
					*ProofTime(P,Frame),*Bones[A].Frame.Name.ToString(),*Bones[B].Frame.Name.ToString(),*U.ToString(),*V.ToString(),
					D,Tol(Base),Tol(Tip),Error,Lo,Hi,Min,Max,Gap,*FString::Join(Segments,TEXT(", ")))};
			return;
		}
	}
}
bool FPlan::ReachShell(int32 Tip, FGoalPose &P, FReachShell &Out, AssetEdit::FIssue &I) const
{
	if (!FixedReachGoals.Contains(Tip) || !UniformPositive(ComponentWorld.GetScale3D()))
		return false;
	const auto &Tree = Program->Skeleton;
	const int Knee = Tree.Bones[Tip].Parent, Hip = Tree.Bones[Knee].Parent;
	// An upstream rotation can move the hip whenever a nonzero lever lies between the two pivots.
	bool AtHip = false, Lever = false;
	for (int B = Tip; B != INDEX_NONE; B = Tree.Bones[B].Parent)
	{
		const auto &F = Tree.Bones[B].Frame;
		const auto &Q = P.Rules.GetPose()[B];
		if (!UniformPositive(F.ZeroLocal.GetScale3D() * Q.Scale))
			return false;
		if (AtHip && Lever)
		{
			for (int K = 0; K < int(EJointComponent::SlideX); ++K)
				if (const auto *V = Graph.CoordinateVariables.Find({B, EJointComponent(K)}); V && !V->IsEmpty())
					return false;
		}
		AtHip |= B == Hip;
		if (AtHip)
			Lever |= !F.ZeroLocal.GetTranslation().IsZero() || !Q.Slide.IsZero();
	}
	FTransform Th, Tk, Tf;
	if (!P.Rules.ReadComponentTransform(Hip, Th, I) || !P.Rules.ReadComponentTransform(Knee, Tk, I) ||
	    !P.Rules.ReadComponentTransform(Tip, Tf, I))
		return false;
	Th = Th * ComponentWorld;
	Tk = Tk * ComponentWorld;
	Tf = Tf * ComponentWorld;
	const FVector U = Tk.GetTranslation() - Th.GetTranslation(), V = Tf.GetTranslation() - Tk.GetTranslation();
	FReachShell C;
	C.Origin = Th.GetTranslation();
	C.FirstCm = U.Size();
	C.SecondCm = V.Size();
	C.MinCm = FMath::Abs(C.FirstCm - C.SecondCm);
	C.MaxCm = C.FirstCm + C.SecondCm;
	const auto &F = Tree.Bones[Knee].Frame;
	const FRuleScalar Bend{Knee, EJointComponent::Angle};
	if (F.Rotation == EJointRotation::Hinge)
		if (const auto *Bounds = P.Rules.GetIntervals().Find(Bend); Bounds && Bounds->Lower && Bounds->Upper)
		{
			const auto &L = Program->Rules[Bounds->LowerRule];
			const auto &R = Program->Rules[Bounds->UpperRule];
			if (!MovableExpression[L.Lower] && !MovableExpression[R.Upper] && *Bounds->Upper >= *Bounds->Lower &&
			    *Bounds->Upper - *Bounds->Lower < 360.)
			{
				const double Angle = P.Rules.GetPose()[Knee].Rotation.X;
				const FVector Axis =
				    (Th.GetRotation() * F.ZeroLocal.GetRotation() * F.Basis).RotateVector(FVector::XAxisVector);
				const double Axial = U.Dot(Axis) * V.Dot(Axis), A = U.Dot(V) - Axial, B = U.Dot(Axis.Cross(V));
				// Enclose the actual authored interval including the native angle-row tolerance.
				const double Low = FMath::DegreesToRadians(*Bounds->Lower - .001 - Angle),
				             High = FMath::DegreesToRadians(*Bounds->Upper + .001 - Angle);
				auto Dot = [&](double T) { return Axial + A * FMath::Cos(T) + B * FMath::Sin(T); };
				double Min = FMath::Min(Dot(Low), Dot(High)), Max = FMath::Max(Dot(Low), Dot(High));
				const double Phase = FMath::Atan2(B, A);
				for (int K = 0; K < 2; ++K)
				{
					double T = Phase + K * UE_DOUBLE_PI;
					T += 2. * UE_DOUBLE_PI * FMath::CeilToDouble((Low - T) / (2. * UE_DOUBLE_PI));
					if (T <= High)
					{
						Min = FMath::Min(Min, Dot(T));
						Max = FMath::Max(Max, Dot(T));
					}
				}
				const double Squares = U.SizeSquared() + V.SizeSquared();
				C.MinCm = FMath::Sqrt(FMath::Max(0., Squares + 2. * Min));
				C.MaxCm = FMath::Sqrt(FMath::Max(0., Squares + 2. * Max));
				C.Source = L.Source;
				C.UpperSource = R.Source;
			}
		}
	Out = MoveTemp(C);
	return true;
}
void CheckFixedLengths(const FPlan &H, FGoalPose &P, FEvaluation &E, AssetEdit::FIssue &I, int OnlyGroup)
{
	for (const auto &It : H.FixedReachGoals)
	{
		bool Needed = false;
		for (int J : It.Value)
			if (J < H.Samples.Num() && (OnlyGroup == INDEX_NONE || H.Graph.Layout[J].Group == OnlyGroup))
			{
				Needed = true;
				break;
			}
		if (!Needed)
			continue;
		const int Before = P.Rules.EvaluatedFK;
		FReachShell S;
		const bool Known = H.ReachShell(It.Key, P, S, I);
		E.FK += P.Rules.EvaluatedFK - Before;
		if (!Known)
		{
			if (!I.Code.IsEmpty())
				return;
			continue;
		}
		for (int J : It.Value)
		{
			if (J >= H.Samples.Num() || (OnlyGroup != INDEX_NONE && H.Graph.Layout[J].Group != OnlyGroup))
				continue;
			const auto &X = H.Samples[J];
			const auto V = X.Expected.Value;
			const double D =
			    FVector::Dist(S.Origin, X.FrozenReferenceWorld.GetTranslation() +
			                                X.FrozenReferenceWorld.GetRotation().RotateVector({V.X, V.Y, V.Z}));
			const double Tol = PositionContactToleranceCm(H.Graph.Groups[H.Graph.Layout[J].Group].LengthCm);
			if (D >= S.MinCm - Tol && D <= S.MaxCm + Tol)
				continue;
			auto Source = S.Source;
			if (Source.IsEmpty() && H.ContactRows[J].Support != INDEX_NONE)
				Source = H.Program->Geometry[H.Program->Geometry[H.ContactRows[J].Support].Support].Source;
			E.Proofs.Add({H.Graph.Goals[J].Source, Source,
			              FString::Printf(TEXT("With fixed hip, target and lengths %.9g and %.9g cm, distance %.9g cm "
			                                   "is outside [%.9g, %.9g] cm."),
			                              S.FirstCm, S.SecondCm, D, S.MinCm, S.MaxCm)});
			if (S.UpperSource != Source && !S.UpperSource.IsEmpty())
				E.Proofs.Add({H.Graph.Goals[J].Source, S.UpperSource,
				              TEXT("This bound also defines the fixed-hinge distance certificate.")});
		}
	}
}
bool FPlan::CheckCancelled(AssetEdit::FIssue &Issue) const
{
	if (!StopRequested || !StopRequested())
		return false;
	Issue = {TEXT("operation_cancelled"), TEXT("Bone animation sampling was cancelled."), {}};
	return true;
}
void FPlan::ApplyRuleInputs(FRuleCandidate& C) const
{
	for (int J = 0; J < Program->SignalNames.Num(); ++J)
	{
		if (const double *X = Signals.Find(J))
			C.SetSignal(J, *X);
		else
			C.ClearSignal(J);
	}
	for (int J = 0; J < Graph.ActiveRuleGroups.Num(); ++J)
		C.SetGroup(J, Graph.ActiveRuleGroups[J]);
}
bool FPlan::Evaluate(FGoalPose &Pose, bool Derivatives, FEvaluation &Out, AssetEdit::FIssue &I, int32 OnlyGroup,FGoalEvaluation* ContactEvaluation,
                     TArray<FRow>* SamePlanScratch,bool Endpoint,bool DeferSoftPoints,FContactProbe Guides) const
{
	if (CheckCancelled(I)) return false;
	if (Program != &Pose.Program)
	{
		I = {TEXT("animation_hard_input_invalid"), TEXT("Candidate and hard program differ."), {}};
		return false;
	}
	const auto &P = *Program;
	auto &C = Pose.Rules;
	FEvaluation E;
	E.AnalyticEndpoint = Endpoint && !Derivatives && Samples.IsEmpty() && ProbeRule == INDEX_NONE;
	if (SamePlanScratch) E.Rows=MoveTemp(*SamePlanScratch);
	int32 Written=0;
	auto Emit=[&](FRow&& R) {
		if (Written<E.Rows.Num()) E.Rows[Written]=MoveTemp(R);
		else E.Rows.Add(MoveTemp(R));
		++Written;
	};
	// The caller relinquishes the previous evaluation only when the
	// compiled plan was transferred intact. Row order may still change
	// with activation. Reuse storage and labels, never measured values,
	// derivatives, proof or geometry from the previous pose.
	auto Recycle=[&](FRow& Row,int RuleId,int FixedId,const TCHAR* Side) {
		if (!E.Rows.IsValidIndex(Written)) return false;
		auto& Old=E.Rows[Written];
		if (Old.Rule!=RuleId || Old.Fixed!=FixedId || Old.Side!=Side) return false;
		Row.Path=MoveTemp(Old.Path);
		Row.Side=Old.Side;
		Row.Unit=Old.Unit;
		Row.Jacobian=MoveTemp(Old.Jacobian);
		Row.Jacobian.Reset();
		++E.ReusedLabels;
		return true;
	};
	E.Uncovered = Missing;
	E.Proofs = Proofs;
	ApplyRuleInputs(C);
	FGoalEvaluation Contacts;
	TArray<double> PointWeights;
	// Limit-only probes still differentiate every hard rule below.
	// Never omit a lock, a requested contact evaluation or a group.
	if (DeferSoftPoints && !ContactEvaluation && OnlyGroup==INDEX_NONE &&
	    ContactRows.Num()==Samples.Num() && !ContactRows.ContainsByPredicate([](const auto& Row){return !Row.Soft;}))
	{
		if (!C.EvaluateKnown(I)) return false;
	}
	else if (OnlyGroup != INDEX_NONE)
	{
		if (!Graph.Groups.IsValidIndex(OnlyGroup))
			return false;
		TArray<FGoalQuery> Queries;
		for (int J : Graph.Groups[OnlyGroup].Goals)
			if (J < Samples.Num())
				Queries.Add({&Graph.Goals[J], &Graph.Layout[J], &Samples[J], J});
		if (!EvaluateQueries(Graph, Pose, ComponentWorld, Queries, Derivatives, Contacts, I, true))
			return false;
	}
	else if (ContactEvaluation && !Footprints.IsEmpty())
	{
		if (!EvaluateFootprints(Pose,Derivatives,Contacts,PointWeights,I,Guides)) return false;
	}
	else if (!EvaluateGoalPrefix(Graph, Pose, ComponentWorld, Samples, Derivatives, Contacts, I, true))
		return false;
	E.FK += Contacts.FK;
	E.RulesRead += Contacts.EvaluatedRules;
	E.DerivedRead += Contacts.EvaluatedDerived;
	for (const auto &M : Contacts.Rows)
	{
		const int J = M.Goal;
		if (ContactRows[J].Soft)
			continue;
		const auto &G = Graph.Goals[J];
		const auto &V = Samples[J].Expected.Value;
		const bool Rot = G.Channel == EGoalChannel::Orientation;
		const double L = Graph.Groups[M.Group].LengthCm, Factor = Rot ? 1. / Rad : L;
		const FQuat Desired = Rot ? FQuat(V.X, V.Y, V.Z, V.W) : FQuat::Identity;
		const FVector Error = ContactError(Rot,G.Axes,V,M.Actual);
		const double Tol = Rot ? AngularContactToleranceDegrees : PositionContactToleranceCm(L);
		const double Norm = Error.Size();
		bool First = true;
		for (int AxisId = 0; AxisId < 3; ++AxisId)
			if (G.Axes & (1 << AxisId))
			{
				FRow R;
				R.Goal = J;
				R.Group = M.Group;
				R.Path = MakeShared<FSource>(G.Source);
				static constexpr const TCHAR* Orient[] = {TEXT("orientation.x"),TEXT("orientation.y"),TEXT("orientation.z")};
				static constexpr const TCHAR* Position[] = {TEXT("position.x"),TEXT("position.y"),TEXT("position.z")};
				R.Side = Rot ? Orient[AxisId] : Position[AxisId];
				R.Unit = Rot ? TEXT("deg") : TEXT("cm");
				R.Equality = true;
				R.Tolerance = Tol;
				R.Raw = Error[AxisId];
				R.BlockNorm = Norm;
				R.BlockFirst = First;
				First = false;
				R.StructurallyFixed = Graph.Layout[J].Possible.IsEmpty();
				for (const auto &D : M.Columns)
					Add(R.Jacobian, D.Variable, Desired.UnrotateVector(D.Residual)[AxisId] * Factor);
				Emit(MoveTemp(R));
			}
	}
	TArray<TArray<FNumeric>> Affected;
	if (Derivatives)
		Affected.SetNum(Graph.Variables.Num());
	TSet<FRuleScalar> Measured;
	for (int Id : Rules)
	{
		if (const auto *Miss = C.GetUncoveredRules().Find(Id))
		{
			E.Uncovered.Add({P.Rules[Id].Source, Miss->Source, Miss->Reason});
			continue;
		}
		const auto &V = C.GetRows()[Id];
		if (!V.bActive)
			continue;
		const auto &Def = P.Rules[Id];
		const auto &Columns = Graph.RuleVariables[Id];
		const bool Scalar = Def.Measured != INDEX_NONE && P.Expressions[Def.Measured].Op == ERuleOp::Scalar;
		FRuleScalar Field;
		if (Scalar)
		{
			Field = P.Expressions[Def.Measured].Scalar;
			if (!RequiredCalibration.IsEmpty()) Measured.Add(Field);
		}
		if (!RequiredCalibration.IsEmpty()) for (int A : Def.Axes)
			if (P.Expressions[A].Op == ERuleOp::Scalar)
				Measured.Add(P.Expressions[A].Scalar);
		if (OnlyGroup != INDEX_NONE && GroupOf(Graph, Columns) != OnlyGroup)
			continue;
		auto Side = [&](ESide Which, int Bound) {
			FRow R;
			R.Rule = Id;
			R.Group = GroupOf(Graph, Columns);
			R.StructurallyFixed = Columns.IsEmpty();
			const TCHAR* Label = Which == ESide::Region  ? TEXT("region")
			         : Which == ESide::Lower ? TEXT("min")
			         : Which == ESide::Upper ? TEXT("max")
			                                 : TEXT("lock");
			if (!Recycle(R,Id,INDEX_NONE,Label))
			{
				R.Path = Def.SharedSource ? Def.SharedSource : TSharedPtr<const FSource>(MakeShared<FSource>(Def.Source));
				R.Side = Label;
				R.Unit = Which == ESide::Region ? TEXT("unitless") : Unit(Def.Unit);
			}
			R.Equality = Which == ESide::Lock;
			R.Tolerance = Which == ESide::Region ? 1e-6 : Tolerance(Def.Unit);
			FNumeric N{Written, Id, INDEX_NONE, Which};
			R.Raw = Raw(N, C, *this);
			if ((Derivatives || E.AnalyticEndpoint) && !Columns.IsEmpty())
			{
				bool Analytic = false;
				if (Which==ESide::Region)
				{
					FRow::FTerms Gradient;
					Analytic=true;
					for (int A=0; A<Def.Axes.Num(); ++A)
					{
						const auto& AxisExpr=P.Expressions[Def.Axes[A]];
						const auto& Center=P.Expressions[Def.Center[A]];
						if (AxisExpr.Op!=ERuleOp::Scalar || Center.Op!=ERuleOp::Constant)
						{ Analytic=false; break; }
						const auto AxisField=AxisExpr.Scalar;
						const double X=RuleCompiler::ReadScalar(C.GetPose()[AxisField.Bone],AxisField.Component);
						const auto& Radius=P.Expressions[X<Center.Number ? Def.Negative[A] : Def.Positive[A]];
						if (Radius.Op!=ERuleOp::Constant || !(Radius.Number>0.))
						{ Analytic=false; break; }
						const auto* Vars=Graph.CoordinateVariables.Find(AxisField);
						if (!Vars || Vars->IsEmpty()) continue;
						if (Vars->Num()!=1 || Graph.Variables[(*Vars)[0]].Field!=AxisField)
						{ Analytic=false; break; }
						const int K=(*Vars)[0];
						const auto Component=AxisField.Component;
						const double Units=Component>=EJointComponent::ScaleX ? X :
							Component>=EJointComponent::SlideX ? Graph.Groups[Graph.VariableGroup[K]].LengthCm : 1./Rad;
						Add(Gradient,K,-2.*(X-Center.Number)*Units/FMath::Square(Radius.Number));
					}
					if (Analytic) R.Jacobian=MoveTemp(Gradient);
				}
				if (Scalar && Bound != INDEX_NONE && P.Expressions[Bound].bConstant)
					if (const auto *Vars = Graph.CoordinateVariables.Find(Field);
					    Vars && Vars->Num() == 1 && Graph.Variables[(*Vars)[0]].Field == Field)
					{
						const auto K = (*Vars)[0];
						const auto Cmp = Field.Component;
						const double D =
						    Cmp >= EJointComponent::ScaleX   ? RuleCompiler::ReadScalar(C.GetPose()[Field.Bone], Cmp)
						    : Cmp >= EJointComponent::SlideX ? Graph.Groups[Graph.VariableGroup[K]].LengthCm
						                                     : 1. / Rad;
						Add(R.Jacobian, K, Which == ESide::Upper ? -D : D);
						Analytic = true;
					}
				if (!Analytic && Scalar && Bound != INDEX_NONE)
					Analytic = ScalarCurve(*this, C, Field, P.Expressions[Bound], Which, Columns, R.Jacobian);
				if (!Analytic)
				{
					E.AnalyticEndpoint = false;
					if (Derivatives) for (int K : Columns) Affected[K].Add(N);
				}
			}
			Emit(MoveTemp(R));
		};
		if (Def.Kind == EConstraintKind::Region)
			Side(ESide::Region, INDEX_NONE);
		else if (Def.Lower != INDEX_NONE && Def.Upper != INDEX_NONE &&
		         (Def.Lower == Def.Upper ||
		          (P.Expressions[Def.Lower].bConstant && P.Expressions[Def.Upper].bConstant && V.Lower == V.Upper)))
			Side(ESide::Lock, Def.Lower);
		else
		{
			if (V.Lower)
				Side(ESide::Lower, Def.Lower);
			if (V.Upper)
				Side(ESide::Upper, Def.Upper);
		}
	}
	for (const auto &Pair : C.GetIntervals())
	{
		const auto &T = Pair.Value;
		if (!T.IsEmpty())
			continue;
		const auto &Lo = P.Rules[T.LowerRule];
		const auto &Hi = P.Rules[T.UpperRule];
		if (!MovableExpression[Lo.Lower] && !MovableExpression[Hi.Upper] &&
		    *T.Lower - *T.Upper > 2. * Tolerance(Lo.Unit))
			E.Proofs.Add({Lo.Source, Hi.Source,
			              FString::Printf(TEXT("Invariant lower bound %.9g exceeds upper bound %.9g %s."), *T.Lower,
			                              *T.Upper, Unit(Lo.Unit))});
	}
	for (int Id = 0; Id < Fixed.Num(); ++Id)
	{
		const auto &F = Fixed[Id];
		const auto &X = C.GetPose()[F.Field.Bone];
		const bool Quat = F.Field.Component == EJointComponent::Orientation;
		const auto *Vars = Graph.CoordinateVariables.Find(F.Field);
		const bool Movable = Vars && !Vars->IsEmpty();
		if (OnlyGroup != INDEX_NONE && (!Movable || GroupOf(Graph, *Vars) != OnlyGroup))
			continue;
		FQuat Delta = Quat ? X.Orientation * F.Value.Orientation.Inverse() : FQuat::Identity;
		if (Delta.W < 0)
			Delta = Delta * -1.;
		const FVector Angular = Delta.ToRotationVector() / Rad;
		for (int J = 0; J < (Quat ? 3 : 1); ++J)
		{
			FRow R;
			R.Fixed = Id;
			static constexpr const TCHAR* Locked[] = {TEXT("locked.x"),TEXT("locked.y"),TEXT("locked.z")};
			const TCHAR* Label = Quat ? Locked[J] : TEXT("locked");
			if (!Recycle(R,INDEX_NONE,Id,Label))
			{
				R.Path = MakeShared<FSource>(F.Source);
				R.Side = Label;
				R.Unit = Quat ? TEXT("deg") : ComponentUnit(F.Field.Component);
			}
			R.Equality = true;
			R.StructurallyFixed = !Movable;
			R.Group = Movable ? GroupOf(Graph, *Vars) : INDEX_NONE;
			R.Tolerance = Quat ? AngularContactToleranceDegrees : Tolerance(RuleCompiler::UnitOf(F.Field.Component));
			if (Quat)
			{
				R.BlockNorm = Angular.Size();
				R.BlockFirst = J == 0;
			}
			FNumeric N{Written, INDEX_NONE, Id, ESide::Fixed};
			R.Raw = Quat ? Angular[J] : Raw(N, C, *this);
			if (Movable && !Quat)
			{
				E.AnalyticEndpoint = false;
				if (Derivatives) for (int K : *Vars) Affected[K].Add(N);
			}
			Emit(MoveTemp(R));
		}
	}
	E.Rows.SetNum(Written,EAllowShrinking::No);
	for (const auto &S : RequiredCalibration)
		if (!Measured.Contains(S))
			E.Uncovered.Add({{TEXT("bones"), P.Skeleton.Bones[S.Bone].Frame.Name.ToString(), TEXT("limits"),
			                  ComponentName(S.Component).ToString()},
			                 {},
			                 TEXT("No measured bound for this requested coordinate in the selected scope.")});
	// The common scalar/ellipsoid-only plan never needs a mutable pose.
	TOptional<FRuleCandidate> Stencil;
	for (int K = 0; K < Affected.Num(); ++K)
	{
		const auto &Work = Affected[K];
		if (Work.IsEmpty())
			continue;
		if (Samples.IsEmpty() && !Stencil) Stencil.Emplace(C);
		auto& Probe = Stencil ? *Stencil : C;
		const auto &Var = Graph.Variables[K];
		const int B = Var.Field.Bone;
		const auto Original = Probe.GetPose()[B];
		const double L = Graph.Groups[Graph.VariableGroup[K]].LengthCm, H = RuleStep;
		auto Side = [&](double Step, TArray<TOptional<double>> &Values) {
			Values.SetNum(Work.Num());
			auto Q = Original;
			AssetEdit::FIssue Local;
			if (!Increment(Var, Step, L, Q))
				return;
			Probe.SetPose(B, Q);
			if (!Probe.EvaluateKnown(Local))
				return;
			E.FK += Probe.EvaluatedFK;
			E.RulesRead += Probe.EvaluatedRules;
			E.DerivedRead += Probe.EvaluatedDerived;
			for (int J = 0; J < Work.Num(); ++J)
				if (Work[J].Rule == INDEX_NONE || Probe.GetRows()[Work[J].Rule].bActive)
					Values[J] = Raw(Work[J], Probe, *this);
		};
		TArray<TOptional<double>> Plus, Minus;
		Side(H, Plus);
		Side(-H, Minus);
		Probe.SetPose(B, Original);
		if (!Probe.EvaluateKnown(I))
			return false;
		E.FK += Probe.EvaluatedFK;
		E.RulesRead += Probe.EvaluatedRules;
		E.DerivedRead += Probe.EvaluatedDerived;
		for (int J = 0; J < Work.Num(); ++J)
		{
			auto &R = E.Rows[Work[J].Row];
			const int Count = int(Plus[J].IsSet()) + int(Minus[J].IsSet());
			if (Count)
				Add(R.Jacobian, K, (Plus[J].Get(R.Raw) - Minus[J].Get(R.Raw)) / (Count * H));
			else
				E.Uncovered.Add({R.Source(), {}, TEXT("Neither local perturbation gave a valid derivative.")});
		}
	}
	if (ProbeRule != INDEX_NONE)
		for (int32 J = E.Rows.Num() - 1; J >= 0; --J)
		{
			auto &Row = E.Rows[J];
			if (Row.Rule != ProbeRule || !Row.Side.Equals(ProbeSide, ESearchCase::IgnoreCase) || Row.Equality)
				continue;
			if (Derivatives)
				E.ReleasedMarginRows.Add(MoveTemp(Row));
			E.Rows.RemoveAt(J, 1, EAllowShrinking::No);
		}
	for (const auto &R : E.Rows)
	{
		if (!R.BlockFirst) continue;
		const double V = R.Violation();
		E.MaxViolation = FMath::Max(E.MaxViolation, V);
		E.Merit += .5 * V * V;
		if (R.StructurallyFixed && V > 1.)
			E.Proofs.Add({R.Source(), {}, R.FixedViolationDetail()});
	}
	AssetEdit::FIssue Reach;
	CheckFixedLengths(*this, Pose, E, Reach, OnlyGroup);
	if (!Reach.Code.IsEmpty())
	{
		I = MoveTemp(Reach);
		return false;
	}
	if (ContactEvaluation)
	{
		if (OnlyGroup == INDEX_NONE && HasMaterialBlend) AssembleMaterialPoints(Contacts,PointWeights);
		*ContactEvaluation = MoveTemp(Contacts);
	}
	Out = MoveTemp(E);
	return true;
}
TOptional<FTwoLinkRate> FixedPlanarRate(double L1, double L2, FVector Hip, FVector Foot, FVector HipV, FVector FootV,
                                        double Min, double Max, double Tol, double SpeedTol)
{
	if (!(L1 > 0. && L2 > 0. && Min >= 0. && Max <= 180. && Min <= Max && Tol >= 0. && SpeedTol >= 0.) ||
	    !FMath::IsFinite(L1 + L2) || Hip.ContainsNaN() || Foot.ContainsNaN() || HipV.ContainsNaN() ||
	    FootV.ContainsNaN())
		return {};
	const FVector Ray = Hip - Foot;
	FTwoLinkRate R;
	R.Distance = Ray.Size();
	auto D = [&](double Angle) {
		return FMath::Sqrt(FMath::Max(0., L1 * L1 + L2 * L2 + 2. * L1 * L2 * FMath::Cos(Angle * Rad)));
	};
	const double Inner = D(Max), Outer = D(Min);
	R.OutsideDistance = R.Distance < Inner - Tol || R.Distance > Outer + Tol;
	R.DistanceRate = R.Distance > 1e-10 ? FVector::DotProduct(Ray, HipV - FootV) / R.Distance : (HipV - FootV).Size();
	R.ExitsBoundary = (R.Distance <= Inner + Tol && R.DistanceRate < -SpeedTol) ||
	                  (R.Distance >= Outer - Tol && R.DistanceRate > SpeedTol);
	const double Cos = (R.Distance * R.Distance - L1 * L1 - L2 * L2) / (2. * L1 * L2);
	if (Cos >= -1. - 1e-12 && Cos <= 1. + 1e-12)
	{
		const double B = FMath::Acos(FMath::Clamp(Cos, -1., 1.));
		R.BendDegrees = B / Rad;
		const double Sin = FMath::Sin(B);
		if (FMath::Abs(Sin) > 1e-8)
			R.BendRateDegrees = -R.Distance * R.DistanceRate / (L1 * L2 * Sin * Rad);
	}
	return R;
}
FVelocitySystem VelocityRows(const FEvaluation &E, TConstArrayView<TOptional<double>> Dt, int32 N, double H,bool RevealEqualities)
{
	FVelocitySystem V;
	TSet<int32> Used;
	if (H <= 0.)
		return V;
	for (int I = 0; I < E.Rows.Num(); ++I)
	{
		const auto &R = E.Rows[I];
		if (!R.Equality && R.Raw > R.Tolerance)
			continue;
		if (!Dt.IsValidIndex(I) || !Dt[I])
		{
			V.Missing.Add({R.Source(), {}, TEXT("Explicit time derivative at fixed free pose is unavailable.")});
			continue;
		}
		const double Unit = H / R.Tolerance;
		FLinearRow L;
		L.Source = I;
		L.Equality = R.Equality;
		L.B = -(*Dt[I]) * Unit;
		for (auto C : R.Jacobian)
		{
			C.Value *= Unit;
			L.A.Add(C);
			Used.Add(C.Column);
		}
		(R.Equality ? V.Equations : V.Boundaries).Add(MoveTemp(L));
	}
	V.Columns = Used.Array();
	V.Columns.Sort();
	TMap<int32, int32> Index;
	for (int J = 0; J < V.Columns.Num(); ++J)
		Index.Add(V.Columns[J], J);
	for (auto *Group : {&V.Equations, &V.Boundaries})
		for (auto &R : *Group)
			for (auto &C : R.A)
				C.Column = Index.FindChecked(C.Column);
	if (RevealEqualities)
		V.EqualitySpace = Reveal(V.Columns.Num(), V.Equations);
	return V;
}
} // namespace UE::UAI::BoneAuthoring::Solve::Hard
