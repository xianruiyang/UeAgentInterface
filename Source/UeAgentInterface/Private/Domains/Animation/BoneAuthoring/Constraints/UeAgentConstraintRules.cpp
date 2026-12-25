#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "UeAgentJsonFields.h"

namespace UE::UAI::BoneAuthoring::RuleCompiler
{
static TArray<FString> Ordered(const FJsonObject& O)
{
	TArray<FString> Names; UaiJson::GetKeys(O.Values, Names); Names.Sort(); return Names;
}
static bool Only(const FJsonObject& O, std::initializer_list<const TCHAR*> Keys)
{
	for (const auto& Pair:O.Values)
	{
		bool Found=false; for (const TCHAR* Key:Keys) Found |= UaiJson::Name(Pair.Key)==Key;
		if(!Found) return false;
	}
	return true;
}
static bool Margin(FCompiler& C, FNumericConstraint& R, const FValue& V, const FPath& K)
{
	const bool Two=R.Kind==EConstraintKind::Interval && R.Lower!=INDEX_NONE && R.Upper!=INDEX_NONE;
	R.Margin=Two?.10:.15;
	if (!V) return true;
	if(!Finite(V,R.Margin) || R.Margin<=0. || R.Margin>(Two?.5:1.)) return C.Bad(K,TEXT("Soft margin exceeds its normalized range."));
	R.MarginSource=K;
	return true;
}
bool FCompiler::Region(FNumericConstraint& R, const FJsonObject& O, int32 B, const FPath& K, bool Three)
{
	const TArray<FValue>* Axes=nullptr; const TArray<FValue>* Centers=nullptr;
	const int32 N=Three?3:2;
	if(!O.TryGetArrayField(TEXT("axes"),Axes) || Axes->Num()!=N || !O.TryGetArrayField(TEXT("center"),Centers) || Centers->Num()!=N)
		return Bad(K,TEXT("Use equally sized axes and center arrays with the dimension of the region."));
	const auto Radii=O.TryGetField(TEXT("radii")); const auto Split=Obj(Radii);
	const TArray<FValue>* Minus=nullptr; const TArray<FValue>* Plus=nullptr;
	if(Split)
	{
		if(Split->Values.Num()!=2 || !Split->TryGetArrayField(TEXT("negative"),Minus) || !Split->TryGetArrayField(TEXT("positive"),Plus)) return Bad(At(K,TEXT("radii")),TEXT("Provide both signed radius arrays."));
	}
	else if(Radii && Radii->TryGetArray(Minus)) Plus=Minus;
	if(!Minus || !Plus || Minus->Num()!=N || Plus->Num()!=N) return Bad(At(K,TEXT("radii")),TEXT("One radius per region axis is required for each side."));
	TSet<FRuleScalar> Seen;
	for(int32 I=0; I<N; ++I)
	{
		const FString Index=FString::FromInt(I);
		const auto AK=At(At(K,TEXT("axes")),Index); FRuleScalar S; int32 Expr=INDEX_NONE;
		if(B==INDEX_NONE)
		{
			Expr=Expression((*Axes)[I],AK);
			if(Expr==INDEX_NONE) return false;
			if(P.Expressions[Expr].Op!=ERuleOp::Scalar) return Bad(AK,TEXT("A cross-bone region axis needs a scalar bone and component."));
			S=P.Expressions[Expr].Scalar;
		}
		else
		{
			FString Name; if(!(*Axes)[I]->TryGetString(Name)) return Bad(AK,TEXT("Use a local scalar component name."));
			if(!Scalar(B,Name,AK,S)) return false;
			Expr=ScalarExpr(S,AK);
		}
		if(Seen.Contains(S) || (I && R.Unit!=UnitOf(S.Component))) return Bad(AK,TEXT("Region axes must be distinct and use the same unit."));
		Seen.Add(S); R.Unit=UnitOf(S.Component); R.Axes.Add(Expr);
		const int32 Center=Expression((*Centers)[I],At(At(K,TEXT("center")),Index),R.Unit);
		if(Center==INDEX_NONE) return false;
		R.Center.Add(Center);
		const auto RK=At(K,TEXT("radii"));
		auto Radius=[&](const FValue& V, const FPath& Path, auto& Dest)
		{
			const int32 Id=Expression(V,Path,R.Unit);
			if(Id==INDEX_NONE) return false;
			if(P.Expressions[Id].Op==ERuleOp::Constant && P.Expressions[Id].Number<=0.) return Bad(Path,TEXT("Constant radius must be positive."));
			Dest.Add(Id); return true;
		};
		if(!Radius((*Minus)[I],At(Split?At(RK,TEXT("negative")):RK,Index),R.Negative)) return false;
		if(!Split) R.Positive.Add(R.Negative.Last());
		else if(!Radius((*Plus)[I],At(At(RK,TEXT("positive")),Index),R.Positive)) return false;
	}
	R.Kind=EConstraintKind::Region;
	R.Unit=ERuleUnit::Ratio; // The hard row is 1 - sum(u²); input expressions retain their physical units.
	return true;
}
bool FCompiler::Limits(int32 B,const FJsonObject& O,const FPath& K,const FObject& Margins,const FPath& MK)
{
	if(!Only(O,{TEXT("axes"),TEXT("regions")})) return Bad(K,TEXT("Limits contain axes or regions."));
	for(const bool IsRegion:{false,true})
	{
		const FString Block=IsRegion?TEXT("regions"):TEXT("axes");
		const auto Table=Child(O,Block);
		if(!Table) { if(O.HasField(Block)) return Bad(At(K,Block),TEXT("Expected a keyed limit object.")); continue; }
		const auto Soft=Margins?Child(*Margins,Block):nullptr;
		for(const auto& Name:Ordered(*Table))
		{
			const auto Path=At(At(K,Block),Name);
			const auto Item=Child(*Table,Name);
			if(!Item) return Bad(Path,TEXT("Expected a limit declaration."));
			FNumericConstraint R; R.Source=Path; R.Group=Group;
			FString Kind;
			if(IsRegion)
			{
				if(!Item->TryGetStringField(TEXT("type"),Kind) || (Kind!=TEXT("ellipse") && Kind!=TEXT("ellipsoid")) ||
					!Only(*Item,{TEXT("type"),TEXT("axes"),TEXT("center"),TEXT("radii")})) return Bad(Path,TEXT("Expected ellipse or ellipsoid."));
				if(!Region(R,*Item,B,Path,Kind==TEXT("ellipsoid"))) return false;
			}
			else
			{
				FRuleScalar S; if(!Scalar(B,Name,Path,S)) return false;
				R.Unit=UnitOf(S.Component); R.Measured=ScalarExpr(S,Path);
				if(!Item->TryGetStringField(TEXT("kind"),Kind)) return Bad(Path,TEXT("Choose free, locked or limited."));
				if(Kind==TEXT("free") && Item->Values.Num()==1) continue;
				if(Kind==TEXT("locked"))
				{
					double Lock;
					if(Item->Values.Num()!=2 || !Finite(Item->TryGetField(TEXT("value")),Lock)) return Bad(At(Path,TEXT("value")),TEXT("A locked coordinate takes one finite numeric value."));
					R.Kind=EConstraintKind::Lock;
					R.Lower=Expression(Item->TryGetField(TEXT("value")),At(Path,TEXT("value")),R.Unit); R.Upper=R.Lower;
				}
				else if(Kind==TEXT("limited") && Only(*Item,{TEXT("kind"),TEXT("min"),TEXT("max")}))
				{
					R.Lower=Expression(Item->TryGetField(TEXT("min")),At(Path,TEXT("min")),R.Unit); if(R.Lower==INDEX_NONE) return false;
					R.Upper=Expression(Item->TryGetField(TEXT("max")),At(Path,TEXT("max")),R.Unit); if(R.Upper==INDEX_NONE) return false;
				}
				else return Bad(Path,TEXT("Choose free, locked with value, or limited with min and max."));
			}
			if(!Margin(*this,R,Soft?Soft->TryGetField(Name):nullptr,At(At(MK,Block),Name))) return false;
			P.Rules.Add(MoveTemp(R));
		}
	}
	return true;
}
bool FCompiler::BoneRows(const FJsonObject& Bones,const FPath& K,bool Temporary)
{
	for(const auto& Name:Ordered(Bones))
	{
		const auto BK=At(K,Name); const auto Row=Child(Bones,Name);
		if(!Row) return Bad(BK,TEXT("Expected a bone definition object."));
		const bool HasRules=Temporary || Row->HasField(TEXT("limits")) || Row->HasField(TEXT("derived")) || Row->HasField(TEXT("margin"));
		if(!HasRules) continue;
		const int32* B=P.Skeleton.IndexByName.Find(FName(*Name));
		if(!B) return Bad(BK,TEXT("Rule names an unknown bone."));
		const auto LimitsObj=Temporary?Row:Child(*Row,TEXT("limits"));
		const auto Soft=Temporary?nullptr:Child(*Row,TEXT("margin"));
		if(!Temporary && Row->HasField(TEXT("margin")) && !Soft) return Bad(At(BK,TEXT("margin")),TEXT("Expected a margin object."));
		if(Soft)
		{
			if(!Only(*Soft,{TEXT("axes"),TEXT("regions")})) return Bad(At(BK,TEXT("margin")),TEXT("Margin contains axes or regions."));
			for(const TCHAR* Block:{TEXT("axes"),TEXT("regions")})
			{
				if(!Soft->HasField(Block)) continue;
				const auto M=Child(*Soft,Block); const auto MK=At(At(BK,TEXT("margin")),Block);
				if(!M) return Bad(MK,TEXT("Expected keyed margins."));
				for(const auto& Pair:M->Values)
				{
					const FString& PairName = UaiJson::Name(Pair.Key);
					double X; const auto Key=At(MK,PairName); const bool IsAxis=FCString::Strcmp(Block,TEXT("axes"))==0;
					if(!Finite(Pair.Value,X) || X<=0. || X>(IsAxis?.5:1.)) return Bad(Key,TEXT("Margin exceeds its normalized range."));
					if(IsAxis) { FRuleScalar S; if(!Scalar(*B,PairName,Key,S)) return false; P.AxisMargins.Add(S,X); }
				}
			}
		}
		if(!LimitsObj && Row->HasField(TEXT("limits"))) return Bad(At(BK,TEXT("limits")),TEXT("Expected a limits object."));
		if(LimitsObj && !Limits(*B,*LimitsObj,Temporary?BK:At(BK,TEXT("limits")),Soft,At(BK,TEXT("margin")))) return false;
		if(!Temporary && Row->HasField(TEXT("derived")))
		{
			const auto D=Child(*Row,TEXT("derived")); const auto DK=At(BK,TEXT("derived"));
			if(!D) return Bad(DK,TEXT("Expected keyed derived coordinates."));
			TGuardValue<bool> Scope(bDerived,true);
			for(const auto& C:Ordered(*D))
			{
				FDerivedCoordinate Derived; Derived.Source=At(DK,C); const auto Entry=Child(*D,C);
				if(!Scalar(*B,C,Derived.Source,Derived.Target)) return false;
				if(!Entry || Entry->Values.Num()!=1 || !Entry->HasField(TEXT("expr"))) return Bad(Derived.Source,TEXT("A derived scalar requires its expression."));
				const auto V=Entry->TryGetField(TEXT("expr")); if(!Obj(V)) return Bad(At(Derived.Source,TEXT("expr")),TEXT("Use a typed derived expression."));
				Derived.Expression=Expression(V,At(Derived.Source,TEXT("expr")),UnitOf(Derived.Target.Component));
				if(Derived.Expression==INDEX_NONE) return false;
				P.Derived.Add(MoveTemp(Derived));
			}
		}
	}
	return true;
}
bool FCompiler::Couplings(const FJsonObject& O,const FPath& K)
{
	for(const auto& Name:Ordered(O))
	{
		const auto Path=At(K,Name); const auto D=Child(O,Name); FString Type;
		if(!D || !D->TryGetStringField(TEXT("type"),Type)) return Bad(Path,TEXT("A coupling requires its type."));
		if(Type==TEXT("support_chain") || Type==TEXT("hand_intersection"))
		{
			if(Group!=INDEX_NONE) return Bad(Path,TEXT("An action may reference declared supports and add numeric couplings."));
			if(!Geometry(Name,Type,*D,Path)) return false;
			continue;
		}
		FNumericConstraint R; R.Source=Path; R.Group=Group;
		if(Type==TEXT("range"))
		{
			if(!Only(*D,{TEXT("type"),TEXT("value"),TEXT("min"),TEXT("max"),TEXT("margin"),TEXT("margin_scale")}))
				return Bad(Path,TEXT("Unknown range coupling field."));
			R.Measured=Expression(D->TryGetField(TEXT("value")),At(Path,TEXT("value"))); if(R.Measured==INDEX_NONE) return false;
			R.Unit=P.Expressions[R.Measured].Unit;
			if(R.Unit==ERuleUnit::Boolean || (!D->HasField(TEXT("min")) && !D->HasField(TEXT("max")))) return Bad(Path,TEXT("A range needs a numeric measurement and at least one bound."));
			if(D->HasField(TEXT("min"))) { R.Lower=Expression(D->TryGetField(TEXT("min")),At(Path,TEXT("min")),R.Unit); if(R.Lower==INDEX_NONE) return false; }
			if(D->HasField(TEXT("max"))) { R.Upper=Expression(D->TryGetField(TEXT("max")),At(Path,TEXT("max")),R.Unit); if(R.Upper==INDEX_NONE) return false; }
			if(D->HasField(TEXT("margin_scale")) && (!Finite(D->TryGetField(TEXT("margin_scale")),R.MarginScale) || R.MarginScale<=0.))
				return Bad(At(Path,TEXT("margin_scale")),TEXT("A one-sided margin scale must be finite and positive."));
		}
		else if(Type==TEXT("ellipse") || Type==TEXT("ellipsoid"))
		{
			if(!Only(*D,{TEXT("type"),TEXT("axes"),TEXT("center"),TEXT("radii"),TEXT("margin")})) return Bad(Path,TEXT("Unknown region coupling field."));
			if(!Region(R,*D,INDEX_NONE,Path,Type==TEXT("ellipsoid"))) return false;
		}
		else return Bad(At(Path,TEXT("type")),TEXT("Unknown coupling type."));
		if(!Margin(*this,R,D->TryGetField(TEXT("margin")),At(Path,TEXT("margin")))) return false;
		P.Rules.Add(MoveTemp(R));
	}
	return true;
}
}
