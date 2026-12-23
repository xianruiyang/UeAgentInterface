#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"

namespace UE::UAI::BoneAuthoring::RuleCompiler
{
template<typename F> static void Visit(const FConstraintProgram& P, int32 I, const F& Fn)
{
	if(I==INDEX_NONE) return;
	const auto& E=P.Expressions[I]; Fn(E);
	for(int32 A:E.Args) Visit(P,A,Fn);
}
bool FCompiler::Finish()
{
	const int32 Count=P.Skeleton.Bones.Num();
	P.Children.SetNum(Count); P.RotationUsers.SetNum(Count); P.SlideUsers.SetNum(Count); P.ScaleUsers.SetNum(Count);
	P.SignalUsers.SetNum(P.SignalNames.Num());
	P.ZeroComponentRotation.SetNumUninitialized(Count);
	for(int32 B=0;B<Count;++B)
	{
		const auto& Bone=P.Skeleton.Bones[B]; const FQuat Q=Bone.Frame.ZeroLocal.GetRotation();
		if(Bone.Parent!=INDEX_NONE) P.Children[Bone.Parent].Add(B);
		P.ZeroComponentRotation[B]=Bone.Parent==INDEX_NONE?Q:(P.ZeroComponentRotation[Bone.Parent]*Q).GetNormalized();
	}
	TMap<FRuleScalar,int32> Owner;
	for(int32 I=0;I<P.Derived.Num();++I) Owner.Add(P.Derived[I].Target,I);
	TArray<uint8> Status; Status.SetNumZeroed(P.Derived.Num());
	TArray<int32> Stack,Order;
	auto Sort=[&](auto&& Self,int32 I)->bool
	{
		if(Status[I]==2) return true;
		if(Status[I]==1)
		{
			TArray<FString> Cycle;
			for(int32 J=Stack.Find(I);J<Stack.Num();++J) Cycle.Add(FString::Join(P.Derived[Stack[J]].Source,TEXT(".")));
			Cycle.Add(FString::Join(P.Derived[I].Source,TEXT(".")));
			return Bad(P.Derived[I].Source,TEXT("Derived coordinate cycle: ")+FString::Join(Cycle,TEXT(" -> ")));
		}
		Status[I]=1; Stack.Add(I);
		bool Ok=true;
		Visit(P,P.Derived[I].Expression,[&](const FRuleExpr& E)
		{
			if(Ok && E.Op==ERuleOp::Scalar) if(const int32* Next=Owner.Find(E.Scalar)) Ok=Self(Self,*Next);
		});
		if(!Ok) return false;
		Stack.Pop(EAllowShrinking::No); Status[I]=2; Order.Add(I); return true;
	};
	for(int32 I=0;I<P.Derived.Num();++I) if(!Sort(Sort,I)) return false;
	TArray<FDerivedCoordinate> Sorted;
	for(int32 I:Order) Sorted.Add(MoveTemp(P.Derived[I]));
	P.Derived=MoveTemp(Sorted);
	auto Track=[&](int32 Id,int32 User)
	{
		Visit(P,Id,[&](const FRuleExpr& E)
		{
			if(E.Op==ERuleOp::Scalar) P.ScalarUsers.FindOrAdd(E.Scalar).AddUnique(User);
			else if(E.Op==ERuleOp::Signal) P.SignalUsers[E.Signal].AddUnique(User);
			else if(E.Op==ERuleOp::Direction)
			{
				// An endpoint's own rotation or scale cannot move its origin. A reference
				// orientation is independent of every ancestor's scale and translation.
				for(int32 Endpoint:{E.From,E.To})
				{
					P.SlideUsers[Endpoint].AddUnique(User);
					for(int32 B=P.Skeleton.Bones[Endpoint].Parent;B!=INDEX_NONE;B=P.Skeleton.Bones[B].Parent)
					{
						P.SlideUsers[B].AddUnique(User);
						P.RotationUsers[B].AddUnique(User);
						P.ScaleUsers[B].AddUnique(User);
					}
				}
				for(int32 B=E.Space;B!=INDEX_NONE;B=P.Skeleton.Bones[B].Parent) P.RotationUsers[B].AddUnique(User);
			}
		});
	};
	for(int32 I=0;I<P.Derived.Num();++I)
	{
		const auto& D=P.Derived[I];
		Track(D.Expression,~I);
		P.ScalarUsers.FindOrAdd(D.Target).AddUnique(~I);
	}
	TMap<FRuleScalar,FEffectiveInterval> StaticRanges;
	for(int32 I=0;I<P.Rules.Num();++I)
	{
		const auto& R=P.Rules[I];
		if(R.Measured!=INDEX_NONE && P.Expressions[R.Measured].Op==ERuleOp::Scalar)
			P.IntervalRules.FindOrAdd(P.Expressions[R.Measured].Scalar).Add(I);
		for(int32 Id:{R.Measured,R.Lower,R.Upper}) Track(Id,I);
		for(const auto* Array:{&R.Axes,&R.Center,&R.Negative,&R.Positive}) for(int32 Id:*Array) Track(Id,I);
		auto Constant=[&](int32 Id)->TOptional<double>
		{
			if(Id!=INDEX_NONE && P.Expressions[Id].Op==ERuleOp::Constant) return P.Expressions[Id].Number;
			return {};
		};
		auto Min=Constant(R.Lower),Max=Constant(R.Upper);
		if(Min && Max && *Min>*Max) return Bad(R.Source,TEXT("The constant lower bound exceeds the upper bound."));
		if(R.Group==INDEX_NONE && R.Measured!=INDEX_NONE && P.Expressions[R.Measured].Op==ERuleOp::Scalar)
		{
			auto& Range=StaticRanges.FindOrAdd(P.Expressions[R.Measured].Scalar);
			if(Min && (!Range.Lower || *Min>*Range.Lower)) { Range.Lower=Min; Range.LowerRule=I; }
			if(Max && (!Range.Upper || *Max<*Range.Upper)) { Range.Upper=Max; Range.UpperRule=I; }
			if(Range.IsEmpty()) return Bad(R.Source,FString::Printf(TEXT("Constant bounds do not intersect: %s and %s."),*FString::Join(P.Rules[Range.LowerRule].Source,TEXT(".")),*FString::Join(P.Rules[Range.UpperRule].Source,TEXT("."))));
		}
	}
	return true;
}
}

namespace UE::UAI::BoneAuthoring
{
bool FConstraintProgram::Compile(FCompiledSkeletonDefinition Skeleton,const FJsonObject& Definition,TConstArrayView<FTemporaryRuleSet> Temporary,
	TConstArrayView<FName> Signals,FConstraintProgram& Out,AssetEdit::FIssue& Issue)
{
	using namespace RuleCompiler;
	FConstraintProgram P; P.Skeleton=MoveTemp(Skeleton);
	P.SignalNames.Append(Signals.GetData(),Signals.Num());
	FCompiler C{P,Issue}; C.bHasMesh=P.Skeleton.DeclaredMeshLODCount!=INDEX_NONE;
	auto Block=[&](const FJsonObject& Obj,const TCHAR* Key,const FPath& Parent,auto&& Fn)
	{
		if(!Obj.HasField(Key)) return true;
		const auto O=Child(Obj,Key); auto K=At(Parent,Key);
		if(!O) return C.Bad(K,TEXT("Expected a keyed object."));
		return Fn(*O,K);
	};
	if(!Block(Definition,TEXT("bones"),{},[&](const FJsonObject& O,const FPath& K){return C.BoneRows(O,K,false);}) ||
		!Block(Definition,TEXT("couplings"),{},[&](const FJsonObject& O,const FPath& K){return C.Couplings(O,K);})) return false;
	for(const auto& T:Temporary)
	{
		FPath K={TEXT("temporary_limits"),T.Name};
		if(!T.Fields || T.Name.IsEmpty() || P.Groups.Contains(T.Name)) return C.Bad(K,TEXT("Supply a distinct named temporary group."));
		C.Group=P.Groups.Add(T.Name);
		if(!T.Fields->HasField(TEXT("bones")) && !T.Fields->HasField(TEXT("couplings")) && !T.Fields->HasField(TEXT("supports"))) return C.Bad(K,TEXT("A temporary group needs bones, couplings or supports."));
		if(!Block(*T.Fields,TEXT("bones"),K,[&](const FJsonObject& O,const FPath& Path){return C.BoneRows(O,Path,true);}) ||
			!Block(*T.Fields,TEXT("couplings"),K,[&](const FJsonObject& O,const FPath& Path){return C.Couplings(O,Path);}) ||
			!Block(*T.Fields,TEXT("supports"),K,[&](const FJsonObject& O,const FPath& Path){return C.Anchors(O,Path);})) return false;
	}
	if(!C.Finish()) return false;
	for(auto& Rule : P.Rules) Rule.SharedSource=MakeShared<TArray<FString>>(Rule.Source);
	Out=MoveTemp(P); return true;
}
}
