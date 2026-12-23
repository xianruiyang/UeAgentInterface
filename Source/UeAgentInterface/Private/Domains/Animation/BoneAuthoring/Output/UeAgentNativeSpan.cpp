#include "Domains/Animation/BoneAuthoring/Output/UeAgentNativeSpan.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"

namespace UE::UAI::BoneAuthoring::Output::NativeSpan
{
static FBand Product(FBand A,FBand B)
{
	const double U=A.Low*B.Low,V=A.High*B.High,X=A.Low*B.High,Y=A.High*B.Low;
	return {FMath::Min(FMath::Min(U,V),FMath::Min(X,Y)),FMath::Max(FMath::Max(U,V),FMath::Max(X,Y))};
}
FBand Compute(const FRuleExpr& E,TConstArrayView<FBand> Values)
{
	using Op=ERuleOp;
	if (E.Op==Op::Constant) return FBand::Point(E.Number);
	for (auto I:E.Args) if (!Values.IsValidIndex(I) || !Values[I].Known()) return {};
	if (E.Args.IsEmpty()) return {};
	FBand A=Values[E.Args[0]],B;
	if (E.Args.Num()>1) B=Values[E.Args[1]];
	switch (E.Op)
	{
	case Op::Curve:
	{
		if (!E.Points.Num()) return {};
		FBand Out=FBand::Hull(RuleCompiler::Curve(E.Points,A.Low),RuleCompiler::Curve(E.Points,A.High));
		for (auto P:E.Points) if (P.X>A.Low && P.X<A.High)
		{
			Out.Low=FMath::Min(Out.Low,P.Y);
			Out.High=FMath::Max(Out.High,P.Y);
		}
		return Out;
	}
	case Op::Add:case Op::Min:case Op::Max:
		for (int I=1;I<E.Args.Num();++I)
		{
			const auto C=Values[E.Args[I]];
			if (E.Op==Op::Add) A={A.Low+C.Low,A.High+C.High};
			else if (E.Op==Op::Min) A={FMath::Min(A.Low,C.Low),FMath::Min(A.High,C.High)};
			else A={FMath::Max(A.Low,C.Low),FMath::Max(A.High,C.High)};
		}
		return A;
	case Op::Neg:return {-A.High,-A.Low};
	case Op::Sub:return {A.Low-B.High,A.High-B.Low};
	case Op::Mul:return Product(A,B);
	case Op::Div:
		if (B.AbsMin()>0.) return Product(A,{1./B.High,1./B.Low});
		break;
	case Op::Abs:return {A.AbsMin(),A.AbsMax()};
	case Op::Sqrt:if (A.Low>=0.) return {FMath::Sqrt(A.Low),FMath::Sqrt(A.High)};break;
	case Op::Sin:case Op::Cos:
	{
		const double Mid=FMath::DegreesToRadians(.5*(A.Low+A.High));
		const double F=E.Op==Op::Sin?FMath::Sin(Mid):FMath::Cos(Mid);
		const double R=FMath::DegreesToRadians(.5*(A.High-A.Low));
		return {FMath::Max(-1.,F-R),FMath::Min(1.,F+R)};
	}
	case Op::Asin:case Op::Acos:
		if (A.Low>=-1. && A.High<=1.)
		{
			auto Angle=[&](double D){return FMath::RadiansToDegrees(E.Op==Op::Acos?FMath::Acos(D):FMath::Asin(D));};
			return FBand::Hull(Angle(A.Low),Angle(A.High));
		}
		break;
	case Op::Clamp:
	{
		const FBand C=Values[E.Args[2]];
		if (B.High<=C.Low) return {FMath::Clamp(A.Low,B.Low,C.Low),FMath::Clamp(A.High,B.High,C.High)};
		break;
	}
	case Op::If:
	{
		const FBand C=Values[E.Args[2]];
		return {FMath::Min(B.Low,C.Low),FMath::Max(B.High,C.High)};
	}
	case Op::Lt:case Op::Le:case Op::Gt:case Op::Ge:case Op::Eq:return {0.,1.};
	default:break;
	}
	return {};
}
FBand Radius(const FNumericConstraint& Rule,TConstArrayView<FBand> Values)
{
	double Low=0.,High=0.;
	for (int I=0;I<Rule.Axes.Num();++I)
	{
		const auto X=Values[Rule.Axes[I]],C=Values[Rule.Center[I]];
		if (!X.Known() || !C.Known()) return {};
		const FBand D{X.Low-C.High,X.High-C.Low};
		double Lower=DBL_MAX,Upper=0.;
		auto Visit=[&](int Index,double Lo,double Hi)
		{
			const auto R=Values[Index];
			if (!R.Known() || !(R.Low>0.)) return false;
			Lower=FMath::Min(Lower,Lo/R.High);
			Upper=FMath::Max(Upper,Hi/R.Low);
			return true;
		};
		if (D.Low<0. && !Visit(Rule.Negative[I],FMath::Max(0.,-D.High),-D.Low)) return {};
		if (D.High>=0. && !Visit(Rule.Positive[I],FMath::Max(0.,D.Low),D.High)) return {};
		Low+=Lower*Lower;
		High+=Upper*Upper;
	}
	return {FMath::Sqrt(Low),FMath::Sqrt(High)};
}
// UE's shortest-path normalized linear blend. Rotating a unit vector
// covers no more distance than integrating this SO(3) speed bound.
double FArc::SpeedBound(const FQuat& A,const FQuat& B)
{
	const FQuat P=A.GetNormalized();
	auto Q=B.GetNormalized();
	if ((P|Q)<0.) Q*=-1.;
	return 2.*(Q-P).Size()/FMath::Sqrt(.5*(1.+(P|Q)));
}
void FArc::Build(const FJointFrame& Frame,const FTransform& A,const FTransform& B,
	const FJointCoordinates& Center,double Reach)
{
	using E=EJointRotation;
	Speed=SpeedBound(A.GetRotation(),B.GetRotation());
	const double D=Speed*Reach;
	const double Deg=FMath::RadiansToDegrees(D);
	auto Scale=[](double X){return X>1.e-8?X/FMath::Sin(X):1.+1.e-14;};
	if (Frame.Rotation==E::Ball)
	{
		// log on the sphere has tangential factor theta/sin(theta);
		// twist=2 atan2(qx,qw) and |(qx,qw)|=cos(theta/2).
		const double Theta=FMath::DegreesToRadians(FVector2D(Center.Rotation.Y,Center.Rotation.Z).Size())+D;
		if (Theta>=UE_DOUBLE_PI-1.e-9) {for (double& V:Angular) V=-1.;return;}
		Angular[1]=Angular[2]=Deg*Scale(Theta);
		Angular[0]=Deg/FMath::Cos(.5*Theta);
		if (FMath::Abs(Center.Rotation.X)+Angular[0]>=180.) Angular[0]=-1.;
	}
	else if (Frame.Rotation==E::RotationVector)
	{
		const double Theta=FMath::DegreesToRadians(Center.Rotation.Size())+D;
		for (double& V:Angular) V=Theta<UE_DOUBLE_PI-1.e-9?Deg*Scale(.5*Theta):-1.;
	}
	else if (Frame.Rotation==E::Hinge)
	{
		// The reader extracts atan2((Q y).z,(Q y).y), including any
		// off-axis residual. Bound the projected norm from below.
		const FQuat Q=(Frame.ZeroLocal.GetRotation()*Frame.Basis).Inverse()*A.GetRotation()*Frame.Basis;
		const FVector Y=Q.RotateVector(FVector::YAxisVector);
		const double R=FVector2D(Y.Y,Y.Z).Size()-Speed;
		Angular[0]=R>1.e-10 && Speed<UE_DOUBLE_PI*R?Deg/R:-1.;
	}
}
}
