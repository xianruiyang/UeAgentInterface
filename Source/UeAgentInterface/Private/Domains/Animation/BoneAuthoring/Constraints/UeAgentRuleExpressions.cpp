#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Algo/BinarySearch.h"

namespace UE::UAI::BoneAuthoring::RuleCompiler
{
bool Fail(AssetEdit::FIssue& Issue, FPath Path, FString Why)
{
	Issue = {TEXT("invalid_bone_rule"), MoveTemp(Why), MoveTemp(Path)};
	if (Issue.Key.IsEmpty() || Issue.Key[0] != TEXT("temporary_limits")) Issue.File = TEXT("skeleton-definition.hjson");
	return false;
}
ERuleUnit UnitOf(EJointComponent C)
{
	return C >= EJointComponent::ScaleX ? ERuleUnit::Ratio : C >= EJointComponent::SlideX ? ERuleUnit::Centimeters : ERuleUnit::Degrees;
}
static int32 Axis(EJointComponent C)
{
	if (C >= EJointComponent::ScaleX) return int(C)-int(EJointComponent::ScaleX);
	if (C >= EJointComponent::SlideX) return int(C)-int(EJointComponent::SlideX);
	if (C >= EJointComponent::RotX) return int(C)-int(EJointComponent::RotX);
	if (C >= EJointComponent::Twist) return int(C)-int(EJointComponent::Twist);
	return 0;
}
double ReadScalar(const FJointCoordinates& Pose, EJointComponent C)
{
	const auto& V = C >= EJointComponent::ScaleX ? Pose.Scale : C >= EJointComponent::SlideX ? Pose.Slide : Pose.Rotation;
	return V[Axis(C)];
}
void WriteScalar(FJointCoordinates& Pose, EJointComponent C, double Value)
{
	auto& V = C >= EJointComponent::ScaleX ? Pose.Scale : C >= EJointComponent::SlideX ? Pose.Slide : Pose.Rotation;
	V[Axis(C)] = Value;
}
bool Compute(ERuleOp Op, TConstArrayView<double> A, double& V)
{
	switch (Op)
	{
	case ERuleOp::Add: V = 0.; for (double X : A) V += X; break;
	case ERuleOp::Min: V = A[0]; for (double X : A) V = FMath::Min(V,X); break;
	case ERuleOp::Max: V = A[0]; for (double X : A) V = FMath::Max(V,X); break;
	case ERuleOp::Sub: V = A[0]-A[1]; break;
	case ERuleOp::Mul: V = A[0]*A[1]; break;
	case ERuleOp::Div: if (A[1] == 0.) return false; V = A[0]/A[1]; break;
	case ERuleOp::Neg: V = -A[0]; break;
	case ERuleOp::Abs: V = FMath::Abs(A[0]); break;
	case ERuleOp::Clamp: if (A[1] > A[2]) return false; V = FMath::Clamp(A[0],A[1],A[2]); break;
	case ERuleOp::Sqrt: if (A[0] < 0.) return false; V = FMath::Sqrt(A[0]); break;
	case ERuleOp::Sin: V = FMath::Sin(FMath::DegreesToRadians(A[0])); break;
	case ERuleOp::Cos: V = FMath::Cos(FMath::DegreesToRadians(A[0])); break;
	case ERuleOp::Atan2: if (A[0] == 0. && A[1] == 0.) return false; V = FMath::RadiansToDegrees(FMath::Atan2(A[0],A[1])); break;
	case ERuleOp::Asin: if (FMath::Abs(A[0]) > 1.) return false; V = FMath::RadiansToDegrees(FMath::Asin(A[0])); break;
	case ERuleOp::Acos: if (FMath::Abs(A[0]) > 1.) return false; V = FMath::RadiansToDegrees(FMath::Acos(A[0])); break;
	case ERuleOp::Lt: V=A[0]<A[1]; break;
	case ERuleOp::Le: V=A[0]<=A[1]; break;
	case ERuleOp::Eq: V=A[0]==A[1]; break;
	case ERuleOp::Ge: V=A[0]>=A[1]; break;
	case ERuleOp::Gt: V=A[0]>A[1]; break;
	default: return false;
	}
	return FMath::IsFinite(V);
}
double Curve(TConstArrayView<FVector2D> Points, double X)
{
	const int32 End = Algo::UpperBoundBy(Points, X, [](const FVector2D& Pt){return Pt.X;});
	if (End == 0) return Points[0].Y;
	if (End == Points.Num()) return Points.Last().Y;
	const auto& A=Points[End-1]; const auto& B=Points[End];
	return FMath::Lerp(A.Y,B.Y,(X-A.X)/(B.X-A.X));
}
static TOptional<ERuleUnit> ParseUnit(const FJsonObject& Obj)
{
	FString Name;
	if (!Obj.TryGetStringField(TEXT("unit"),Name)) return {};
	if (Name==TEXT("ratio")) return ERuleUnit::Ratio;
	if (Name==TEXT("deg")) return ERuleUnit::Degrees;
	if (Name==TEXT("cm")) return ERuleUnit::Centimeters;
	return {};
}
int32 FCompiler::Bone(const FValue& V, const FPath& K)
{
	FString Name;
	if (V && V->TryGetString(Name))
		if (const auto* I=P.Skeleton.IndexByName.Find(FName(*Name))) return *I;
	Bad(K,FString::Printf(TEXT("No compiled skeleton bone '%s' at this reference."),*Name));
	return INDEX_NONE;
}
bool FCompiler::Scalar(int32 B, const FString& Name, const FPath& K, FRuleScalar& Out)
{
	if(!P.Skeleton.Bones[B].Frame.bHasReference) return Bad(K,TEXT("This coordinate lacks its required mesh reference."));
	for (int32 N=0; N<int(EJointComponent::Count); ++N)
	{
		const auto C=EJointComponent(N);
		if (C!=EJointComponent::Orientation && ComponentName(C).ToString()==Name && P.Skeleton.Bones[B].Frame.IsOpen(C))
		{ Out={B,C}; return true; }
	}
	return Bad(K,FString::Printf(TEXT("'%s' is not a scalar coordinate on bone %s."),*Name,*P.Skeleton.Bones[B].Frame.Name.ToString()));
}
int32 FCompiler::ScalarExpr(FRuleScalar S, const FPath& K)
{
	FRuleExpr E;
	E.Op=ERuleOp::Scalar; E.Source=K; E.Scalar=S; E.Unit=UnitOf(S.Component); E.bConstant=false;
	return P.Expressions.Add(MoveTemp(E));
}
int32 FCompiler::Expression(const FValue& V, const FPath& K, TOptional<ERuleUnit> Expected)
{
	int32 I=Parse(V,K,Expected);
	if (I!=INDEX_NONE && Expected && P.Expressions[I].Unit!=*Expected)
	{ Bad(K,TEXT("Expression unit differs from the receiving coordinate.")); return INDEX_NONE; }
	return I;
}
int32 FCompiler::Parse(const FValue& V, const FPath& K, TOptional<ERuleUnit> LiteralUnit)
{
	auto Reject=[&](const TCHAR* Reason){ Bad(K,Reason); return INDEX_NONE; };
	FRuleExpr E;
	E.Source=K;
	const auto O=Obj(V);
	if (!O)
	{
		if (!LiteralUnit || !Finite(V,E.Number)) return Reject(TEXT("Use a typed expression, or a finite numeric bound in the receiving unit."));
		E.Unit=*LiteralUnit;
		return P.Expressions.Add(MoveTemp(E));
	}
	if (O->HasField(TEXT("value")))
	{
		const auto U=ParseUnit(*O);
		if (O->Values.Num()!=2 || !U || !Finite(O->TryGetField(TEXT("value")),E.Number)) return Reject(TEXT("A constant requires a finite value and unit deg, cm or ratio."));
		E.Unit=*U;
	}
	else if (O->HasField(TEXT("bone")))
	{
		int32 B=Bone(O->TryGetField(TEXT("bone")),At(K,TEXT("bone")));
		if (B==INDEX_NONE) return INDEX_NONE;
		FString Name; FRuleScalar S;
		if (O->Values.Num()!=2 || !O->TryGetStringField(TEXT("component"),Name)) return Reject(TEXT("A coordinate needs bone and component."));
		if (!Scalar(B,Name,At(K,TEXT("component")),S)) return INDEX_NONE;
		return ScalarExpr(S,K);
	}
	else if (O->HasField(TEXT("signal")))
	{
		FString Name;
		if (Group==INDEX_NONE || O->Values.Num()!=1 || !O->TryGetStringField(TEXT("signal"),Name) ||
			(E.Signal=P.SignalNames.IndexOfByKey(FName(*Name)))==INDEX_NONE) return Reject(TEXT("Use a declared action signal inside a temporary limit."));
		E.Op=ERuleOp::Signal; E.bConstant=false;
	}
	else if (O->HasField(TEXT("direction")))
	{
		const auto D=Child(*O,TEXT("direction")); FString Which;
		if (bDerived || O->Values.Num()!=1 || !D || D->Values.Num()!=4 || !D->TryGetStringField(TEXT("axis"),Which)) return Reject(TEXT("A direction requires from, to, space_bone and axis, and belongs to a limit."));
		const auto DK=At(K,TEXT("direction"));
		E.From=Bone(D->TryGetField(TEXT("from")),At(DK,TEXT("from"))); if(E.From==INDEX_NONE) return INDEX_NONE;
		E.To=Bone(D->TryGetField(TEXT("to")),At(DK,TEXT("to"))); if(E.To==INDEX_NONE) return INDEX_NONE;
		auto Space=D->TryGetField(TEXT("space_bone"));
		if (!Space) return Reject(TEXT("Specify the space bone or null for component axes."));
		if (Space->Type!=EJson::Null) { E.Space=Bone(Space,At(DK,TEXT("space_bone"))); if(E.Space==INDEX_NONE) return INDEX_NONE; }
		E.Axis=Which==TEXT("x")?0:Which==TEXT("y")?1:Which==TEXT("z")?2:INDEX_NONE;
		if(E.Axis==INDEX_NONE) return Reject(TEXT("Direction axis must be x, y or z."));
		E.Op=ERuleOp::Direction; E.bConstant=false;
	}
	else if (O->HasField(TEXT("curve")))
	{
		const auto C=Child(*O,TEXT("curve")); const auto CK=At(K,TEXT("curve"));
		const TArray<FValue>* Points=nullptr;
		if (O->Values.Num()!=1 || !C || C->Values.Num()!=3 || !C->TryGetArrayField(TEXT("points"),Points) || Points->IsEmpty() || !ParseUnit(*C))
			return Reject(TEXT("A curve needs an input, output unit, and one or more [x,y] points."));
		const int32 Input=Expression(C->TryGetField(TEXT("input")),At(CK,TEXT("input")));
		if (Input==INDEX_NONE) return INDEX_NONE;
		if(P.Expressions[Input].Unit==ERuleUnit::Boolean) return Reject(TEXT("Curve input must be numeric."));
		E.Op=ERuleOp::Curve; E.Args.Add(Input); E.Unit=*ParseUnit(*C); E.bConstant=P.Expressions[Input].bConstant;
		for (int32 I=0;I<Points->Num();++I)
		{
			const TArray<FValue>* Pair=nullptr; double X,Y;
			if (!(*Points)[I]->TryGetArray(Pair) || Pair->Num()!=2 || !Finite((*Pair)[0],X) || !Finite((*Pair)[1],Y) || (!E.Points.IsEmpty() && X<=E.Points.Last().X))
			{ Bad(At(At(CK,TEXT("points")),FString::FromInt(I)),TEXT("Curve points need strictly increasing finite x and finite y.")); return INDEX_NONE; }
			E.Points.Emplace(X,Y);
		}
		if(P.Expressions[Input].Op==ERuleOp::Constant) { E.Number=Curve(E.Points,P.Expressions[Input].Number); E.Op=ERuleOp::Constant; E.Args.Reset(); }
	}
	else
	{
		static const TMap<FString,ERuleOp> Ops={
			{TEXT("add"),ERuleOp::Add},{TEXT("sub"),ERuleOp::Sub},{TEXT("mul"),ERuleOp::Mul},{TEXT("div"),ERuleOp::Div},
			{TEXT("neg"),ERuleOp::Neg},{TEXT("abs"),ERuleOp::Abs},{TEXT("min"),ERuleOp::Min},{TEXT("max"),ERuleOp::Max},
			{TEXT("clamp"),ERuleOp::Clamp},{TEXT("sqrt"),ERuleOp::Sqrt},{TEXT("sin"),ERuleOp::Sin},{TEXT("cos"),ERuleOp::Cos},
			{TEXT("atan2"),ERuleOp::Atan2},{TEXT("asin"),ERuleOp::Asin},{TEXT("acos"),ERuleOp::Acos},{TEXT("if"),ERuleOp::If},
			{TEXT("lt"),ERuleOp::Lt},{TEXT("le"),ERuleOp::Le},{TEXT("eq"),ERuleOp::Eq},{TEXT("ge"),ERuleOp::Ge},{TEXT("gt"),ERuleOp::Gt}};
		FString Name; const TArray<FValue>* Args=nullptr;
		const auto* Op=O->TryGetStringField(TEXT("op"),Name)?Ops.Find(Name):nullptr;
		if (O->Values.Num()!=2 || !Op || !O->TryGetArrayField(TEXT("args"),Args)) return Reject(TEXT("Unknown operation or missing arguments."));
		E.Op=*Op;
		const bool Many=*Op==ERuleOp::Add || *Op==ERuleOp::Min || *Op==ERuleOp::Max;
		const bool One=*Op==ERuleOp::Neg || *Op==ERuleOp::Abs || *Op==ERuleOp::Sqrt || *Op==ERuleOp::Sin || *Op==ERuleOp::Cos || *Op==ERuleOp::Asin || *Op==ERuleOp::Acos;
		const int32 Required=One?1:(*Op==ERuleOp::Clamp || *Op==ERuleOp::If)?3:2;
		if (Many ? Args->Num()<2 : Args->Num()!=Required) return Reject(TEXT("Incorrect argument count for this operation."));
		bool AllFolded=true;
		for (int32 I=0; I<Args->Num(); ++I)
		{
			int32 A=Expression((*Args)[I],At(At(K,TEXT("args")),FString::FromInt(I)));
			if (A==INDEX_NONE) return INDEX_NONE;
			E.Args.Add(A); E.bConstant &= P.Expressions[A].bConstant; AllFolded &= P.Expressions[A].Op==ERuleOp::Constant;
		}
		const auto U=[&](int32 I){return P.Expressions[E.Args[I]].Unit;};
		const auto Ratio=ERuleUnit::Ratio, Deg=ERuleUnit::Degrees, Bool=ERuleUnit::Boolean;
		E.Unit=U(0);
		bool Valid=true;
		if (*Op==ERuleOp::If) { Valid=U(0)==Bool && U(1)==U(2); E.Unit=U(1); }
		else
		{
			for(int32 ChildId:E.Args) Valid &= P.Expressions[ChildId].Unit!=Bool;
			switch(*Op)
			{
			case ERuleOp::Mul: Valid &= U(0)==Ratio || U(1)==Ratio; E.Unit=U(0)==Ratio?U(1):U(0); break;
			case ERuleOp::Div: Valid &= U(1)==Ratio || U(0)==U(1); E.Unit=U(0)==U(1)?Ratio:U(0); break;
			case ERuleOp::Sqrt: Valid &= U(0)==Ratio; break;
			case ERuleOp::Sin: case ERuleOp::Cos: Valid &= U(0)==Deg; E.Unit=Ratio; break;
			case ERuleOp::Asin: case ERuleOp::Acos: Valid &= U(0)==Ratio; E.Unit=Deg; break;
			default:
				for (int32 A:E.Args) Valid &= P.Expressions[A].Unit==U(0);
				if (*Op>=ERuleOp::Lt) E.Unit=Bool;
				if (*Op==ERuleOp::Atan2) E.Unit=Deg;
			}
		}
		if (!Valid) return Reject(TEXT("Incompatible expression operand units."));
		if (*Op==ERuleOp::If && P.Expressions[E.Args[0]].Op==ERuleOp::Constant)
			return E.Args[P.Expressions[E.Args[0]].Number!=0.?1:2];
		if (AllFolded && *Op!=ERuleOp::If)
		{
			TArray<double,TInlineAllocator<4>> A; for(int32 I:E.Args) A.Add(P.Expressions[I].Number);
			if (Compute(*Op,A,E.Number)) { E.Op=ERuleOp::Constant; E.Args.Reset(); }
		}
	}
	return P.Expressions.Add(MoveTemp(E));
}
}
