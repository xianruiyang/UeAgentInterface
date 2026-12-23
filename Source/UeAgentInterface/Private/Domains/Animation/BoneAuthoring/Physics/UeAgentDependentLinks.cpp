#include "Domains/Animation/BoneAuthoring/Physics/UeAgentDependentLinks.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace Dependent
{
struct FChart
{
	const FConstraintProgram& P;
	const FDefinition& Definition;
	TConstArrayView<FJointCoordinates> Initial;
	TConstArrayView<int32> Dofs;
	// All rows in this map are in the expression's public units. SI
	// conversion belongs at the two endpoints, never inside an addition.
	TMap<FRuleScalar,FDependentLink> Compiled;

	bool Read(int Index,FDependentLink& M,double Gain) const
	{
		using Op=ERuleOp;
		const auto& E=P.Expressions[Index];
		switch (E.Op)
		{
		case Op::Constant: M.Offset+=Gain*E.Number;return true;
		case Op::Scalar:
		{
			const auto& S=E.Scalar;
			if (const auto* Known=Compiled.Find(S))
			{
				M.Offset+=Gain*Known->Offset;
				for (const auto& C:Known->Terms) M.Terms.Add({C.Index,Gain*C.Gain});
				return true;
			}
			if (P.Derived.ContainsByPredicate([&](const auto& D){return S==D.Target;})) return false;
			for (int I:Definition.ByBone[S.Bone])
			{
				const auto& C=Definition.Coordinates[I];
				if (C.Component!=S.Component) continue;
				if (!C.IsLinear() && P.Skeleton.Bones[S.Bone].Frame.Rotation==EJointRotation::Orientation) return false;
				M.Terms.Add({Dofs[I],Gain/C.ToSI()});return true;
			}
			if (S.Component>=EJointComponent::ScaleX) return false;
			M.Offset+=Gain*RuleCompiler::ReadScalar(Initial[S.Bone],S.Component);return true;
		}
		case Op::Add:
			for (int I:E.Args) if (!Read(I,M,Gain)) return false;
			return true;
		case Op::Neg: return Read(E.Args[0],M,-Gain);
		case Op::Sub: return Read(E.Args[0],M,Gain) && Read(E.Args[1],M,-Gain);
		case Op::Mul:
			for (int K=0;K<2;++K)
				if (const auto& C=P.Expressions[E.Args[K]];C.Op==Op::Constant) return Read(E.Args[1-K],M,Gain*C.Number);
			return false;
		case Op::Div:
			if (const auto& C=P.Expressions[E.Args[1]];C.Op==Op::Constant && C.Number!=0.) return Read(E.Args[0],M,Gain/C.Number);
			return false;
		default:return false;
		}
	}
};
}

void BindDependent(FModel& Model,const FConstraintProgram& Program,TConstArrayView<FJointCoordinates> Initial,
	TConstArrayView<int32> Dofs,int Begin,TArray<FString>& Uncovered,const FString& Alias)
{
	if (Program.Derived.IsEmpty()) return;
	const auto& T=Program.Skeleton;
	const auto& Def=*T.Physical;
	Dependent::FChart C{Program,Def,Initial,Dofs,{}};
	TBitArray<> Dynamic(false,T.Bones.Num()),Massive(false,T.Bones.Num());
	for (const auto& Body:Def.Bodies) Massive[Body.Bone]=true;
	for (int B=T.Bones.Num()-1;B>=0;--B)
	{
		if (!Def.ByBone[B].IsEmpty()) Dynamic[B]=true;
		const int P=T.Bones[B].Parent;
		if (P>=0 && Dynamic[B]) Dynamic[P]=true;
		if (P>=0 && Massive[B]) Massive[P]=true;
	}
	for (const auto& D:Program.Derived)
	{
		const int B=D.Target.Bone;
		auto& Link=Model.Links[Begin+B];
		const auto& Frame=T.Bones[B].Frame;
		const auto Key=D.Target.Component;
		FDependentLink Row;
		const bool Slide=Key>=EJointComponent::SlideX && Key<=EJointComponent::SlideZ;
		const bool Hinge=Key==EJointComponent::Angle && Frame.Rotation==EJointRotation::Hinge;
		auto Set=[&]()
		{
			if (Dynamic[B] || !(Hinge || Slide) || !C.Read(D.Expression,Row,1.)) return false;
			if (Program.Derived.ContainsByPredicate([&](const auto& O){return B==O.Target.Bone && &D!=&O;})) return false;
			// An inertial attachment driven by ancestors preserves the tree's
			// existing nonzero pattern. A cross-branch gear requires extra fill.
			if (Massive[B]) for (const auto& Term:Row.Terms)
			{
				int Ancestor=Link.Parent;
				while (Ancestor>=0 && Ancestor!=Model.Axes[Term.Index].Node) Ancestor=Model.Links[Ancestor].Parent;
				if (Ancestor<0) return false;
			}
			auto Zero=Initial[B];
			RuleCompiler::WriteScalar(Zero,Key,0.);
			if (Slide && (!Zero.Rotation.IsZero() || !Zero.Orientation.Equals(FQuat::Identity))) return false;
			// Constants in all other components remain exactly as authored.
			FTransform Origin;
			FString Why;
			if (!BuildLocalPose(Frame,Zero,Origin,Why)) return false;
			C.Compiled.Add(D.Target,Row);
			const double Unit=Slide?.01:UE_DOUBLE_PI/180.;
			Row.Offset*=Unit;
			for (auto& K:Row.Terms) K.Gain*=Unit;
			if (Slide) Row.Slide=int(Key)-int(EJointComponent::SlideX);
			Link.Map=Model.Dependent.Add(MoveTemp(Row));
			Origin.SetTranslation(Origin.GetTranslation()*.01);
			Link.Rest=Origin;Link.Basis=Frame.Basis;Link.Rotation=Frame.Rotation;
			return true;
		};
		if (!Set()) Uncovered.AddUnique(Alias+TEXT(".derived_display_only.")+Frame.Name.ToString());
	}
}
}
