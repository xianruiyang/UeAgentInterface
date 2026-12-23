#include "Domains/Animation/BoneAuthoring/Solve/UeAgentBoneGoalSystem.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "Algo/Sort.h"

namespace UE::UAI::BoneAuthoring::Solve
{
namespace
{
using FSet = TSet<int32>;
struct FIslands
{
	TArray<int32> Parent;
	explicit FIslands(int32 N)
	{
		Parent.SetNumUninitialized(N);
		for (int32 I = 0; I < N; ++I)
			Parent[I] = I;
	}
	int32 Find(int32 X)
	{
		while (X != Parent[X])
		{
			Parent[X] = Parent[Parent[X]];
			X = Parent[X];
		}
		return X;
	}
	void Join(int32 A, int32 B)
	{
		A = Find(A);
		B = Find(B);
		if (A != B)
			Parent[FMath::Max(A, B)] = FMath::Min(A, B);
	}
	void Connect(const FSet &S)
	{
		int32 First = INDEX_NONE;
		for (int32 X : S)
		{
			if (First == INDEX_NONE)
				First = X;
			else
				Join(First, X);
		}
	}
};
TArray<int32> Ordered(const FSet &S)
{
	auto A = S.Array();
	A.Sort();
	return A;
}
} // namespace
int32 AxisOf(EJointComponent C)
{
	if (C >= EJointComponent::ScaleX)
		return int32(C) - int32(EJointComponent::ScaleX);
	if (C >= EJointComponent::SlideX)
		return int32(C) - int32(EJointComponent::SlideX);
	if (C >= EJointComponent::RotX && C <= EJointComponent::RotZ)
		return int32(C) - int32(EJointComponent::RotX);
	if (C >= EJointComponent::Twist && C <= EJointComponent::SwingZ)
		return int32(C) - int32(EJointComponent::Twist);
	return 0;
}
void FInfluenceInputs::AddRetained(const Input::FInputSnapshot &S, const FCompiledSkeletonDefinition &Tree,
                                   Input::FRational At, bool Left)
{
	for (const auto &R : S.Retained)
	{
		if (!(Left ? R.Window.ContainsLeftLimit(At) : R.Window.Contains(At)))
			continue;
		const auto *B = Tree.IndexByName.Find(R.Bone);
		if (!B)
			continue;
		for (int32 C = 0; C < int32(EJointComponent::Count); ++C)
			if (ComponentName(EJointComponent(C)) == R.Component)
			{
				Fixed.Add({*B, EJointComponent(C)});
				break;
			}
	}
}
bool FInfluenceGraph::Compile(const FConstraintProgram &P, TArray<FGoal> InputGoals, const FInfluenceInputs &In,
                              FInfluenceGraph &Out, AssetEdit::FIssue &Issue)
{
	auto Data=MakeShared<FInfluenceStorage>();
	auto& G=Data.Get();
	TBitArray<> ActiveGroups;
	G.Goals = MoveTemp(InputGoals);
	const auto &Bones = P.Skeleton.Bones;
	const int32 N = Bones.Num();
	auto Invalid = [&](TArray<FString> Source, FString Why) {
		Issue = {TEXT("animation_influence_invalid"), MoveTemp(Why), MoveTemp(Source)};
		Issue.File = TEXT("animation.hjson");
		return false;
	};
	if (P.Children.Num() != N)
		return Invalid({}, TEXT("Use a compiled constraint program on this binding."));
	auto Known = [&](int32 B) { return Bones.IsValidIndex(B); };
	for (const auto &T : G.Goals)
		if (!Known(T.Bone) || (T.ReferenceBone != INDEX_NONE && !Known(T.ReferenceBone)) || T.Axes == 0 ||
		    (T.Axes & ~7) || (T.Channel == EGoalChannel::Orientation && T.Axes != 7) || !FMath::IsFinite(T.Weight) ||
		    T.Weight < 0. || !T.Anchor.IsValid() || !T.ReferenceAnchor.IsValid())
			return Invalid(T.Source, TEXT("Invalid target bone, reference, axes, weight or anchor transform."));
	TSet<int32> Active(In.ActiveRuleGroups);
	ActiveGroups.Init(false, P.Groups.Num());
	for (auto Group : Active)
		if (!P.Groups.IsValidIndex(Group))
			return Invalid({}, TEXT("Unknown temporary rule group."));
	for (int32 Id : Active)
		ActiveGroups[Id] = true;
	auto Enabled = [&](int32 Id) { return Id == INDEX_NONE || Active.Contains(Id); };
	TSet<FRuleScalar> Fixed = In.Fixed;
	for (const auto &R : P.Rules)
	{
		if (!Enabled(R.Group) || R.Measured == INDEX_NONE || R.Lower == INDEX_NONE || R.Upper == INDEX_NONE)
			continue;
		const auto &X = P.Expressions[R.Measured];
		const auto &L = P.Expressions[R.Lower];
		const auto &U = P.Expressions[R.Upper];
		if (X.Op == ERuleOp::Scalar && L.Op == ERuleOp::Constant && U.Op == ERuleOp::Constant && L.Number == U.Number)
			Fixed.Add(X.Scalar);
	}
	TMap<FRuleScalar, FSet> Sources;
	TSet<FRuleScalar> Derived;
	for (const auto &D : P.Derived)
		Derived.Add(D.Target);
	for (int32 B = 0; B < N; ++B)
		for (int32 I = 0; I < int32(EJointComponent::Count); ++I)
		{
			const auto C = EJointComponent(I);
			FRuleScalar S{B, C};
			if (!Bones[B].Frame.IsOpen(C) || Fixed.Contains(S) || Derived.Contains(S) ||
			    Bones[B].MeshIndex == INDEX_NONE)
				continue;
			auto &Set = Sources.Add(S);
			const int32 Count = C == EJointComponent::Orientation ? 3 : 1;
			for (int32 A = 0; A < Count; ++A)
				Set.Add(G.Variables.Add({S, Count == 3 ? A : AxisOf(C)}));
		}
	// 03 has already indexed every scalar read and spatial-expression dependency. Reverse those typed users once.
	TArray<TArray<FRuleScalar>> DerivedReads;
	DerivedReads.SetNum(P.Derived.Num());
	for (const auto &Pair : P.ScalarUsers)
		for (auto User : Pair.Value)
			if (User < 0 && Pair.Key != P.Derived[~User].Target)
				DerivedReads[~User].Add(Pair.Key);
	for (int32 I = 0; I < P.Derived.Num(); ++I)
	{
		FSet Set;
		for (auto S : DerivedReads[I])
			if (const auto *Inputs = Sources.Find(S))
				Set.Append(*Inputs);
		Sources.Add(P.Derived[I].Target, MoveTemp(Set));
	}
	TArray<FSet> Local, ViaDerived, World, RuleVars, GeometryVars;
	Local.SetNum(N);
	ViaDerived.SetNum(N);
	World.SetNum(N);
	RuleVars.SetNum(P.Rules.Num());
	GeometryVars.SetNum(P.Geometry.Num());
	for (const auto &Pair : Sources)
	{
		const auto &S = Pair.Key;
		const auto &Set = Pair.Value;
		Local[S.Bone].Append(Set);
		if (Derived.Contains(S))
			ViaDerived[S.Bone].Append(Set);
		if (const auto *Users = P.ScalarUsers.Find(S))
			for (auto I : *Users)
				if (I >= 0 && Enabled(P.Rules[I].Group))
					RuleVars[I].Append(Set);
		const auto &Spatial = S.Component >= EJointComponent::ScaleX   ? P.ScaleUsers
		                      : S.Component >= EJointComponent::SlideX ? P.SlideUsers
		                                                               : P.RotationUsers;
		for (auto I : Spatial[S.Bone])
			if (I >= 0 && Enabled(P.Rules[I].Group))
				RuleVars[I].Append(Set);
	}
	G.Preorder.SetNumUninitialized(N);
	G.SubtreeEnd.SetNumUninitialized(N);
	int32 Order = 0;
	auto Visit = [&](auto &&Self, int32 B) -> void {
		G.Preorder[B] = Order++;
		for (auto C : P.Children[B])
			Self(Self, C);
		G.SubtreeEnd[B] = Order;
	};
	for (int32 B = 0; B < N; ++B)
	{
		const int32 Parent = Bones[B].Parent;
		if (Parent != INDEX_NONE)
		{
			World[B] = World[Parent];
			ViaDerived[B].Append(ViaDerived[Parent]);
		}
		else
			Visit(Visit, B);
		World[B].Append(Local[B]);
	}
	const int32 NumVars = G.Variables.Num();
	FIslands Islands(NumVars + G.Goals.Num());
	FSet Seeds;
	// Moving an ancestor carries its descendants. A fixed shared parent alone does not couple two child branches.
	for (int32 B = 0; B < N; ++B)
		if (!Local[B].IsEmpty())
			Islands.Connect(World[B]);
	for (int32 I = 0; I < P.Rules.Num(); ++I)
		Islands.Connect(RuleVars[I]);
	for (int32 I = 0; I < P.Geometry.Num(); ++I)
		if (P.Geometry[I].Kind != EGeometryRule::HandIntersection && Enabled(P.Geometry[I].Group))
		{
			for (auto B : P.Geometry[I].Bones)
				if (Known(B))
					GeometryVars[I].Append(World[B]);
			if (const auto *Bend = Sources.Find(P.Geometry[I].Bend))
				GeometryVars[I].Append(*Bend);
			Islands.Connect(GeometryVars[I]);
		}
	for (const auto &Pair : In.BoneLinks)
	{
		FSet S;
		for (int32 B : Pair)
		{
			if (!Known(B))
				return Invalid({}, TEXT("Unknown linked bone."));
			S.Append(World[B]);
		}
		Islands.Connect(S);
		Seeds.Append(S);
	}
	G.Layout.SetNum(G.Goals.Num());
	for (int32 I = 0; I < G.Goals.Num(); ++I)
	{
		const auto &T = G.Goals[I];
		FSet V = World[T.Bone], D = ViaDerived[T.Bone];
		if (T.ReferenceBone != INDEX_NONE)
		{
			V.Append(World[T.ReferenceBone]);
			D.Append(ViaDerived[T.ReferenceBone]);
		}
		G.Layout[I].Possible = Ordered(V);
		G.Layout[I].ViaDerived = Ordered(D);
		const int32 Marker = NumVars + I;
		for (int32 C : V)
			Islands.Join(C, Marker);
		Seeds.Add(Marker);
	}
	if (!In.MovingBones.IsEmpty())
	{
		TBitArray<> Moving(false, N);
		for (int32 B : In.MovingBones)
		{
			if (!Known(B))
				return Invalid({}, TEXT("Unknown motion source bone."));
			Moving[B] = true;
		}
		for (int32 B = 0; B < N; ++B)
		{
			if (Bones[B].Parent != INDEX_NONE && Moving[Bones[B].Parent])
				Moving[B] = true;
			if (Moving[B])
				Seeds.Append(World[B]);
		}
	}
	for (auto I : In.ChangedRules)
	{
		if (!P.Rules.IsValidIndex(I))
			return Invalid({}, TEXT("Unknown changed constraint."));
		Seeds.Append(RuleVars[I]);
	}
	FSet Used;
	for (auto S : Seeds)
		Used.Add(Islands.Find(S));
	TMap<int32, int32> Index;
	for (auto Root : Ordered(Used))
		Index.Add(Root, G.Groups.AddDefaulted());
	G.VariableGroup.Init(INDEX_NONE, NumVars);
	for (int32 I = 0; I < NumVars; ++I)
		if (const auto *Id = Index.Find(Islands.Find(I)))
		{
			G.VariableGroup[I] = *Id;
			G.Groups[*Id].Variables.Add(I);
		}
	TArray<FSet> GroupBones;
	GroupBones.SetNum(G.Groups.Num());
	auto AddAncestors = [&](int32 B, FSet &Set) {
		for (; B != INDEX_NONE && !Set.Contains(B); B = Bones[B].Parent)
			Set.Add(B);
	};
	for (int32 I = 0; I < G.Goals.Num(); ++I)
	{
		const int32 Id = Index.FindChecked(Islands.Find(NumVars + I));
		G.Layout[I].Group = Id;
		G.Groups[Id].Goals.Add(I);
		AddAncestors(G.Goals[I].Bone, GroupBones[Id]);
		AddAncestors(G.Goals[I].ReferenceBone, GroupBones[Id]);
	}
	auto GroupFor = [&](const FSet &Vars) -> int32 {
		if (Vars.IsEmpty())
			return INDEX_NONE;
		return G.VariableGroup[*Vars.CreateConstIterator()];
	};
	for (int32 B = 0; B < N; ++B)
	{
		const auto Id = GroupFor(World[B]);
		if (Id != INDEX_NONE)
			AddAncestors(B, GroupBones[Id]);
	}
	for (int32 I = 0; I < RuleVars.Num(); ++I)
	{
		const auto Id = GroupFor(RuleVars[I]);
		if (Id != INDEX_NONE)
			G.Groups[Id].Rules.Add(I);
	}
	for (int32 I = 0; I < G.Groups.Num(); ++I)
	{
		auto &Group = G.Groups[I];
		Group.Bones = Ordered(GroupBones[I]);
		TArray<double> Lengths;
		for (int32 B : Group.Bones)
			if (Bones[B].Parent != INDEX_NONE && Bones[B].Frame.bHasReference)
			{
				const double L = Bones[B].Frame.ReferenceLocal.GetTranslation().Size();
				if (L > 1e-9)
					Lengths.Add(L);
			}
		if (!Lengths.IsEmpty())
		{
			Lengths.Sort();
			const int32 M = Lengths.Num() / 2;
			Group.LengthCm = FMath::Max(.1, .5 * (Lengths[M] + Lengths[(Lengths.Num() - 1) / 2]));
		}
	}
	for (const auto &V : RuleVars)
		G.RuleVariables.Add(Ordered(V));
	for (const auto &V : GeometryVars)
		G.GeometryVariables.Add(Ordered(V));
	for (const auto &V : World)
		G.BoneVariables.Add(Ordered(V));
	for (const auto &V : ViaDerived)
		G.BoneDerivedVariables.Add(Ordered(V));
	for (const auto &Pair : Sources)
		G.CoordinateVariables.Add(Pair.Key, Ordered(Pair.Value));
	Out.Program=&P;
	Out.Goals=G.Goals;
	Out.Variables=G.Variables;
	Out.Layout=G.Layout;
	Out.Groups=G.Groups;
	Out.Preorder=G.Preorder;
	Out.SubtreeEnd=G.SubtreeEnd;
	Out.VariableGroup=G.VariableGroup;
	Out.RuleVariables=G.RuleVariables;
	Out.GeometryVariables=G.GeometryVariables;
	Out.BoneVariables=G.BoneVariables;
	Out.BoneDerivedVariables=G.BoneDerivedVariables;
	Out.ActiveRuleGroups=MoveTemp(ActiveGroups);
	Out.CoordinateVariables.Storage=Data;
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Solve
