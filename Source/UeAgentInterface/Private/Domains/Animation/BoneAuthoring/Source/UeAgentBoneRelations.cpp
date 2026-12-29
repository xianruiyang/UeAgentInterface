#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneRelations.h"
#include "UeAgentAssetSearchText.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentRelationBundle.h"
#include "Domains/Animation/BoneAuthoring/Pose/UeAgentRelationLayout.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Components/SkeletalMeshComponent.h"

namespace UE::UAI::BoneAuthoring::Relations
{
using namespace Source;
namespace
{
bool ReadSide(FSourceValidator& V,const FNode& SourceRow,const FNode& N,FSide& Side)
{
	if (!N.Object()) return V.Fail(N,TEXT("Select a set, region or participating object."));
	if (!V.Fields(N,{TEXT("binding"),TEXT("set"),TEXT("region")})) return false;
	Side.Binding=SourceRow.Key.Last();
	for (auto It:{TPair<FString,FString*>(TEXT("binding"),&Side.Binding),{TEXT("set"),&Side.Set},{TEXT("region"),&Side.Region}})
	{
		const auto Entry=N.At(It.Key);
		if (!Entry.Value) continue;
		if (!Entry.Text()) return V.Fail(Entry,TEXT("Supply an existing nonempty name."));
		*It.Value=Entry.Value->AsString();
	}
	if (!Side.Region.IsEmpty() && !Side.Set.IsEmpty()) return V.Fail(N,TEXT("Select either set or region."));
	const bool Local=SourceRow.Key.Last()==Side.Binding;
	if (Side.IsExternalObject())
		return (!Local && V.Bindings.ByAlias.Contains(Side.Binding)) || V.Fail(N,TEXT("A bare binding must identify another bound object."));
	const auto Owner=Local?SourceRow:V.Authoring.At(Side.Binding);
	if (!Owner.Object()) return V.Fail(N,TEXT("The selected binding has no authored definition."));
	const auto* D=V.ProfileFor(Owner,true);
	if (!D) return false;
	if (!D->Physical) return V.Fail(N,TEXT("Select a definition with a physical set or region."));
	if (!Side.Set.IsEmpty())
	{
		const auto* Set=D->Physical->Sets.Find(Side.Set);
		if (!Set) return V.Fail(N.At(TEXT("set")),TEXT("No such member set in the selected definition."));
		Side.Members=*Set;
	}
	else
	{
		const auto* Region=D->Physical->Regions.Find(Side.Region);
		if (!Region) return V.Fail(N.At(TEXT("region")),TEXT("No such region in the selected definition."));
		auto& M=Side.Members.Members.AddDefaulted_GetRef();
		M.Id=M.Region=Side.Region;
		M.Bone=Region->Bone;
	}
	return true;
}
}

bool Read(FSourceValidator& V,const FNode& Row,const Input::FTimeWindow& Window,TArray<FRequest>& Requests)
{
	const auto Map=Row.At(TEXT("relations"));
	if (!V.Map(Map)) return false;
	if (!Map.Object()) return true;
	for (const auto& Pair:Map.Object()->Values)
	{
		const auto R=Map.At(UaiJson::Name(Pair.Key));
		if (!V.Fields(R,{TEXT("pattern"),TEXT("from"),TEXT("to"),TEXT("range"),TEXT("hold"),TEXT("result"),TEXT("order"),TEXT("coverage")})) return false;
		auto& Q=Requests.AddDefaulted_GetRef();
		Q.Key=R.Key;
		const auto Kind=R.At(TEXT("pattern")),Result=R.At(TEXT("result")),Hold=R.At(TEXT("hold"));
		if (!Kind.Named({TEXT("fit"),TEXT("wrap"),TEXT("interleave")})) return V.Fail(Kind,TEXT("Choose fit, wrap or interleave."));
		Q.Pattern=Kind.Named({TEXT("wrap")})?EPattern::Wrap:Kind.Named({TEXT("fit")})?EPattern::Fit:EPattern::Interleave;
		if (Result.Value && !Result.Named({TEXT("pose"),TEXT("response")})) return V.Fail(Result,TEXT("Choose pose or response."));
		if (!V.Range(R.At(TEXT("range")),&Window,Q.Range,true)) return false;
		Q.Hold={Q.Range.End,Q.Range.End};
		if (Hold.Value)
		{
			if (Hold.Value->Type!=EJson::Array || Hold.Value->AsArray().Num()!=2) return V.Fail(Hold,TEXT("Supply [begin,end] in display frames."));
			if (!V.Time(Hold.At(0),Q.Hold.Begin) || !V.Time(Hold.At(1),Q.Hold.End)) return false;
			if (Q.Hold.Begin<Q.Range.Begin || Q.Hold.End<Q.Hold.Begin || Q.Hold.End>Q.Range.End)
				return V.Fail(Hold,TEXT("Keep the ordered hold endpoints within range."));
		}
		auto& A=Q.Sides[0]; auto& B=Q.Sides[1];
		if (!ReadSide(V,Row,R.At(TEXT("from")),A) || !ReadSide(V,Row,R.At(TEXT("to")),B)) return false;
		if (A.Binding==B.Binding && A.Set==B.Set && A.Region==B.Region) return V.Fail(R,TEXT("A surface cannot be its own opposite side."));
		Q.Response=Result.Named({TEXT("response")}) || A.IsExternalObject() || B.IsExternalObject();
		const auto Order=R.At(TEXT("order"));
		if (Order.Value)
		{
			if (Order.Value->Type!=EJson::Array) return V.Fail(Order,TEXT("Use an ordered array of {from:member} or {to:member}."));
			for (int i=0;i<Order.Value->AsArray().Num();++i)
			{
				const auto Entry=Order.At(i);
				const int Side=Entry.At(TEXT("from")).Text()?0:1;
				const auto Id=Entry.At(Side==0?TEXT("from"):TEXT("to"));
				if (!Id.Text() || !Entry.Object() || Entry.Object()->Values.Num()!=1 ||
					!Q.Sides[Side].Members.Members.ContainsByPredicate([&](const auto& M){return M.Id==Id.Value->AsString();}))
					return V.Fail(Entry,TEXT("Use one existing member on the named side."));
				Q.Order.Emplace(Side,Id.Value->AsString());
			}
		}
		const auto Coverage=R.At(TEXT("coverage"));
		if (!V.Map(Coverage)) return false;
		if (Coverage.Object()) for (const auto& KV:Coverage.Object()->Values)
		{
			const FString& KVName = UaiJson::Name(KV.Key);
			const auto X=Coverage.At(KVName);
			FString Prefix,Name;
			if (!KVName.Split(TEXT("."),&Prefix,&Name) || (Prefix!=TEXT("from") && Prefix!=TEXT("to")) ||
				!Q.Sides[Prefix==TEXT("from")?0:1].Members.Members.ContainsByPredicate([&](const auto& M){return !Name.IsEmpty() && (M.Region==Name || M.Id==Name);}) ||
				!X.Number() || X.Value->AsNumber()<0. || X.Value->AsNumber()>1.)
				return V.Fail(X,TEXT("Choose a side.member or side.region and a fraction in [0,1]."));
			Q.Coverage.Add(KVName,X.Value->AsNumber());
		}
	}
	return true;
}

bool Describe(FSourceValidator& V,const FNode& Row,const FPath& Key,const FString& Want,
	const FString& Text,bool Template,const FObject& At,const FObject& Out)
{
	const auto* Tree=V.ProfileFor(Row,false);
	if (!Tree) return false;
	TArray<FValue> Items;
	const auto Map=Row.At(TEXT("relations"));
	if (Want==TEXT("addable"))
	{
		TArray<FString> Names;
		if (Tree->Physical) Tree->Physical->Sets.GetKeys(Names);
		Names.Sort();
		const UE::UAI::FAssetSearchText SearchText(Text);
		auto Add=[&](const FString& Pattern,const FString& A,const FString& B,bool Object)
		{
			if (!SearchText.MatchesAny({Pattern,A,B})) return;
			if (Object)
			{
				// As with the source row, resolve the actual binding lazily.
				// An unvisited entry has neither its object nor its mesh yet.
				const auto* Other=V.Bindings.Find(B);
				if (!Other || !Other->Object || Other->Mesh) return;
			}
			auto R=MakeShared<FJsonObject>(),Input=MakeShared<FJsonObject>(),Output=MakeShared<FJsonObject>();
			Input->SetStringField(TEXT("set"),A);
			Output->SetStringField(Object?TEXT("binding"):TEXT("set"),B);
			const FString Base=Pattern+TEXT("_")+A+TEXT("_")+B;
			FString Name=Base;
			for (int j=2;Map.At(Name).Value;++j) Name=Base+TEXT("_")+FString::FromInt(j);
			R->SetStringField(TEXT("_kind"),TEXT("bone"));
			R->SetStringField(TEXT("name"),Name);
			if (Template)
			{
				auto Entry=MakeShared<FJsonObject>(),Spec=MakeShared<FJsonObject>();
				Spec->SetStringField(TEXT("pattern"),Pattern);
				Spec->SetObjectField(TEXT("from"),Input);Spec->SetObjectField(TEXT("to"),Output);
				Entry->SetObjectField(Name,Spec);
				R->SetObjectField(TEXT("into"),At);R->SetObjectField(TEXT("entry"),Entry);
			}
			Items.Add(MakeShared<FJsonValueObject>(R));
		};
		for (int a=0;a<Names.Num();++a)
		{
			for (int b=a+1;b<Names.Num();++b)
			{
				Add(TEXT("interleave"),Names[a],Names[b],false);
				Add(TEXT("fit"),Names[a],Names[b],false);
			}
			for (const auto& Other:V.Bindings.Entries)
				if (Other.Alias!=Row.Key.Last()) Add(TEXT("wrap"),Names[a],Other.Alias,true);
		}
		Out->SetArrayField(TEXT("items"),MoveTemp(Items));
		return true;
	}
	FWindow Window;
	TArray<FRequest> Specs;
	if (!V.Range(Row.At(TEXT("range")),nullptr,Window) || !Read(V,Row,Window,Specs)) return false;
	const auto Rule=MakeShared<FJsonObject>();
	Rule->SetObjectField(TEXT("at"),At);
	Rule->SetStringField(TEXT("fields"),TEXT("from/to: {set|region, binding?} or participating {binding}; pattern: fit|wrap|interleave; range?,hold?: [begin,end] display frames; result?: pose|response; order?: [{from:member},{to:member},...]; coverage?: {side.member: fraction}"));
	Rule->SetStringField(TEXT("scope"),TEXT("reference component geometry, cm; no generated axes, contacts or locks"));
	TArray<FTransform> Locals,Components;
	for (const auto& Bone:Tree->Bones) Locals.Add(Bone.Frame.ReferenceLocal);
	FString Why;
	if (!Tree->BuildComponentPose(Locals,Components,Why)) return V.Fail(Row,Why);
	auto* Bound=V.Bindings.Find(Row.Key.Last());
	TSharedPtr<const Collision::FMeshLOD> Skin;
	if (!Specs.IsEmpty() && Bound && Bound->Component)
		Skin=Collision::FMeshLOD::ReadObserved(*Bound->Component,0,Why);
	for (const auto& Q:Specs)
	{
		if (Key.Num()>3 && Key[3]!=Q.Key.Last()) continue;
		auto R=MakeShared<FJsonObject>();
		R->SetStringField(TEXT("name"),Q.Key.Last());
		R->SetStringField(TEXT("source"),FString::Join(Q.Key,TEXT("/")));
		R->SetStringField(TEXT("intent"),Q.Response?TEXT("response"):TEXT("pose"));
		R->SetObjectField(TEXT("entry"),Map.At(Q.Key.Last()).Object());
		R->SetNumberField(TEXT("start_s"),Q.Range.Begin.AsDouble());
		R->SetNumberField(TEXT("hold_s"),Q.Hold.Begin.AsDouble());
		R->SetNumberField(TEXT("release_s"),Q.Hold.End.AsDouble());
		R->SetNumberField(TEXT("end_s"),Q.Range.End.AsDouble());
		FBundle Bundles[2];
		for (int k=0;k<2;++k)
		{
			auto Desc=MakeShared<FJsonObject>();
			const auto& S=Q.Sides[k];
			Desc->SetStringField(TEXT("binding"),S.Binding);
			Desc->SetNumberField(TEXT("members"),S.Members.Members.Num());
			if (Skin && S.Binding==Row.Key.Last() && Bundles[k].Build(*Tree,S.Members,Components,*Skin))
			{
				Desc->SetStringField(TEXT("root"),Tree->Bones[Bundles[k].Root].Frame.Name.ToString());
				Desc->SetNumberField(TEXT("branches"),Bundles[k].Strands.Num());
				Desc->SetBoolField(TEXT("ordered"),Bundles[k].Ordered);
			}
			R->SetObjectField(k?TEXT("to"):TEXT("from"),Desc);
		}
		if (Bundles[0].Root!=INDEX_NONE && Bundles[1].Root!=INDEX_NONE)
			R->SetNumberField(TEXT("reference_root_distance_cm"),FVector::Distance(Components[Bundles[0].Root].GetLocation(),Components[Bundles[1].Root].GetLocation()));
		if (Q.Pattern==EPattern::Interleave && !Bundles[0].Strands.IsEmpty() && !Bundles[1].Strands.IsEmpty())
		{
			FLayout Layout;
			Layout.Build(Q,Bundles);
			R->SetObjectField(TEXT("arrangement"),Layout.Describe(Bundles));
		}
		if (!Why.IsEmpty()) R->SetStringField(TEXT("unresolved"),Why);
		Items.Add(MakeShared<FJsonValueObject>(R));
	}
	if (Want==TEXT("rules"))
	{
		Rule->SetArrayField(TEXT("relations"),MoveTemp(Items));
		Out->SetObjectField(TEXT("rule"),Rule);
	}
	else Out->SetArrayField(TEXT("items"),MoveTemp(Items));
	return true;
}
}
