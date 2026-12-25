#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalDefinition.h"
#include "UeAgentJsonFields.h"
#include "Dom/JsonObject.h"
#include "UeAgentAssetEdit.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
bool ReadLayers(const FJsonObject& Block,FDefinition& Def,AssetEdit::FIssue& Issue)
{
	if (!Block.HasField(TEXT("layers"))) return true;
	TArray<FString> Path{TEXT("physics"),TEXT("layers")};
	auto Bad=[&](const TCHAR* Key,const TCHAR* Message)
	{
		auto Keys=Path;
		if (Key && *Key) Keys.Add(Key);
		Issue={TEXT("invalid_physical_definition"),Message,MoveTemp(Keys)};
		Issue.File=TEXT("skeleton-definition.hjson");
		return false;
	};
	const TSharedPtr<FJsonObject>* Entries=nullptr;
	if (!Block.TryGetObjectField(TEXT("layers"),Entries))
		return Bad(nullptr,TEXT("Expected a map keyed by layer id."));
	TArray<FString> Ids;
	UaiJson::GetKeys((*Entries)->Values, Ids);Ids.Sort();
	using EMode=FSurfaceLayer::EMode;
	TMap<FString,TArray<FString>> Graph;
	TMap<FString,FString> Declared;
	for (const auto& Id:Ids)
	{
		Path.Add(Id);
		const TSharedPtr<FJsonObject>* Ptr=nullptr;
		if (Id.IsEmpty() || !(*Entries)->TryGetObjectField(Id,Ptr))
			return Bad(nullptr,TEXT("Expected a named physical surface."));
		const auto& O=**Ptr;
		FSurfaceLayer L;
		L.Id=Id;
		for (const auto& KV:O.Values)
		{
			const auto& K=UaiJson::Name(KV.Key);
			if (K!=TEXT("surface") && K!=TEXT("mode") && K!=TEXT("mass_source") && K!=TEXT("material") &&
				K!=TEXT("support") && K!=TEXT("covers") && K!=TEXT("elements"))
				return Bad(*K,TEXT("Unknown physical layer field."));
		}
		const auto* Surface=O.TryGetStringField(TEXT("surface"),L.Surface)?Def.Regions.Find(L.Surface):nullptr;
		if (!Surface) return Bad(TEXT("surface"),TEXT("Reference a region of this physical definition."));
		FString Mode;
		O.TryGetStringField(TEXT("mode"),Mode);
		if (Mode==TEXT("cover")) L.Mode=EMode::Cover;
		else if (Mode==TEXT("attached")) L.Mode=EMode::Attached;
		else if (Mode==TEXT("boundary")) L.Mode=EMode::Boundary;
		else if (Mode==TEXT("deformable")) L.Mode=EMode::Deformable;
		else return Bad(TEXT("mode"),TEXT("Select cover, attached, boundary or deformable."));
		const auto* Body=Def.Bodies.FindByPredicate([&](const auto& B){return B.Id==Surface->Body;});
		if (!Body || Body->MeshSurface!=Surface->Mesh)
			return Bad(TEXT("surface"),TEXT("Select the active mesh or shape surface used by this body."));
		if ((L.Mode==EMode::Boundary || L.Mode==EMode::Deformable) && !Surface->Mesh)
			return Bad(TEXT("surface"),TEXT("A changing sheet needs the real material triangle domain."));
		L.MassSource=Surface->Body;
		L.Material=Surface->Body;
		if (L.Mode==EMode::Deformable)
		{
			L.MassSource=TEXT("independent");
			const TSharedPtr<FJsonObject>* Section=nullptr;
			if (!O.TryGetObjectField(TEXT("elements"),Section))
				return Bad(TEXT("elements"),TEXT("Use kg_m2, stretch_n_m, bend_nm, relax_s and, for supported nodes, anchor_n_m."));
			Path.Add(TEXT("elements"));
			auto Number=[&](const TCHAR* Name,double& Out)
			{
				return (*Section)->HasTypedField<EJson::Number>(Name) && (*Section)->TryGetNumberField(Name,Out) &&
					FMath::IsFinite(Out) && Out>=0.;
			};
			for (auto& KV:(*Section)->Values)
			{
				if (KV.Key!=TEXT("kg_m2") && KV.Key!=TEXT("stretch_n_m") && KV.Key!=TEXT("bend_nm") &&
					KV.Key!=TEXT("relax_s") && KV.Key!=TEXT("anchor_n_m"))
					return Bad(*KV.Key,TEXT("Unexpected thin surface material term."));
			}
			auto& M=L.Sheet;
			if (!Number(TEXT("kg_m2"),M.KgM2) || !M.KgM2) return Bad(TEXT("kg_m2"),TEXT("Use positive mass per square metre."));
			if (!Number(TEXT("stretch_n_m"),M.Stretch)) return Bad(TEXT("stretch_n_m"),TEXT("Use a nonnegative membrane stiffness in N/m."));
			if (!Number(TEXT("bend_nm"),M.Bend)) return Bad(TEXT("bend_nm"),TEXT("Use nonnegative flexural rigidity in N m."));
			if (!Number(TEXT("relax_s"),M.RelaxSeconds)) return Bad(TEXT("relax_s"),TEXT("Use nonnegative viscosity to stiffness ratio in seconds."));
			if ((*Section)->HasField(TEXT("anchor_n_m")) && !Number(TEXT("anchor_n_m"),M.Anchor))
				return Bad(TEXT("anchor_n_m"),TEXT("Use nonnegative elastic support stiffness in N/m."));
			Path.Pop();
		}
		else if (O.HasField(TEXT("elements")))
			return Bad(TEXT("elements"),TEXT("Specify independent mass and elasticity only for a deformable layer."));
		for (auto K:{TEXT("mass_source"),TEXT("material")}) if (O.HasField(K))
		{
			FString Owner;
			if (!O.TryGetStringField(K,Owner) || Owner!=(FString(K)==TEXT("mass_source")?L.MassSource:L.Material))
				return Bad(K,TEXT("Use the surface body for material and use independent mass only for a deformable layer."));
		}
		if (Declared.Contains(L.Surface))
			return Bad(TEXT("surface"),TEXT("A region has one motion owner. Use covers for shared material."));
		Declared.Add(L.Surface,Id);
		const TArray<TSharedPtr<FJsonValue>>* Array=nullptr;
		if (O.HasField(TEXT("support")))
		{
			if (!O.TryGetArrayField(TEXT("support"),Array)) return Bad(TEXT("support"),TEXT("Expected region names."));
			for (const auto& V:*Array)
			{
				FString Target;
				if (!V->TryGetString(Target) || !Def.Regions.Contains(Target) || L.Support.Contains(Target))
					return Bad(TEXT("support"),TEXT("Expected unique support regions from this definition."));
				L.Support.Add(Target);
			}
		}
		if (L.Mode==EMode::Deformable && L.Support.Num() && !L.Sheet.Anchor)
			return Bad(TEXT("elements"),TEXT("Use positive anchor_n_m with an attached material patch."));
		if (O.HasField(TEXT("covers")))
		{
			if (L.Mode!=EMode::Cover || !O.TryGetArrayField(TEXT("covers"),Array))
				return Bad(TEXT("covers"),TEXT("Only a permanent cover can merge material domains."));
			Path.Add(TEXT("covers"));
			for (int I=0;I<Array->Num();++I)
			{
				Path.Add(FString::FromInt(I));
				const TSharedPtr<FJsonObject>* Pair=nullptr;
				FSurfaceLayer::FCover C;
				if (!(*Array)[I]->TryGetObject(Pair) || !(*Pair)->TryGetStringField(TEXT("region"),C.Region) ||
					!Def.Regions.Contains(C.Region) || L.Surface==C.Region)
					return Bad(TEXT("region"),TEXT("Select a different region on the frozen material domain."));
				for (const auto& Key:(*Pair)->Values)
					if (Key.Key!=TEXT("region") && Key.Key!=TEXT("side")) return Bad(*Key.Key,TEXT("Unknown cover field."));
				FString Side;
				if ((*Pair)->TryGetStringField(TEXT("side"),Side) && Side==TEXT("outward")) C.Side=1;
				else if (Side==TEXT("inward")) C.Side=-1;
				else if (Side==TEXT("both")) C.Side=0;
				else return Bad(TEXT("side"),TEXT("Select outward, inward or both."));
				Graph.FindOrAdd(L.Surface).AddUnique(C.Region);
				L.Covers.Add(C);
				Path.Pop();
			}
			Path.Pop();
		}
		Def.Layers.Add(MoveTemp(L));
		Path.Pop();
	}
	// Reject a cyclic declaration at the fields that produced it. Do not
	// accidentally remove both coincident elements through transitive edges.
	for (const auto& Layer:Def.Layers)
	{
		TArray<FString> Next{Layer.Surface};
		TSet<FString> Seen;
		while (!Next.IsEmpty())
		{
			const FString Source=Next.Pop(EAllowShrinking::No);
			if (Seen.Contains(Source)) continue;
			Seen.Add(Source);
			if (const auto* More=Graph.Find(Source)) for (const auto& Target:*More)
			{
				if (Target==Layer.Surface)
				{
					Path.Add(Layer.Id);
					return Bad(TEXT("covers"),TEXT("A material domain cannot cover itself through another layer."));
				}
				Next.Add(Target);
			}
		}
	}
	return true;
}
}
