#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentRuleCompiler.h"
#include "UeAgentJsonFields.h"

namespace UE::UAI::BoneAuthoring::RuleCompiler
{
bool FCompiler::Geometry(const FString& Name,const FString& Type,const FJsonObject& O,const FPath& K)
{
	FGeometryConstraint R; R.Source=K;
	auto AddBone=[&](const FValue& V,const FPath& Path)
	{
		int32 B=Bone(V,Path); if(B==INDEX_NONE) return false;
		if(R.Bones.Contains(B)) return Bad(Path,TEXT("Duplicate bone in geometry declaration."));
		if(!P.Skeleton.Bones[B].Frame.bHasReference) return Bad(Path,TEXT("This geometry bone has no selected reference."));
		R.Bones.Add(B); return true;
	};
	if(Type==TEXT("support_chain"))
	{
		const TArray<FValue>* Bones=nullptr; FString Bend;
		if(O.Values.Num()!=3 || !O.TryGetArrayField(TEXT("chain"),Bones) || Bones->Num()!=3 || !O.TryGetStringField(TEXT("bend_component"),Bend))
			return Bad(K,TEXT("Support chain requires three bones and a knee bend coordinate."));
		for(int32 I=0;I<3;++I)
		{
			auto BK=At(At(K,TEXT("chain")),FString::FromInt(I));
			if(!AddBone((*Bones)[I],BK)) return false;
			if(I && P.Skeleton.Bones[R.Bones[I]].Parent!=R.Bones[I-1]) return Bad(BK,TEXT("Support chain must follow direct native parentage."));
		}
		if(!Scalar(R.Bones[1],Bend,At(K,TEXT("bend_component")),R.Bend)) return false;
		if(UnitOf(R.Bend.Component)!=ERuleUnit::Degrees) return Bad(At(K,TEXT("bend_component")),TEXT("Support bend must be an angular coordinate."));
		SupportByName.Add(Name,P.Geometry.Num());
	}
	else
	{
		R.Kind=EGeometryRule::HandIntersection;
		if(!bHasMesh) return Bad(K,TEXT("A hand intersection declaration requires an explicit target mesh."));
		const TArray<FValue>* Digits=nullptr;
		double Lod;
		if(!Finite(O.TryGetField(TEXT("lod")),Lod) || Lod<0 || Lod>MAX_int32 || FMath::FloorToDouble(Lod)!=Lod) return Bad(At(K,TEXT("lod")),TEXT("LOD must be a nonnegative integer."));
		R.Lod=int32(Lod);
		if (R.Lod >= P.Skeleton.DeclaredMeshLODCount) return Bad(At(K,TEXT("lod")),TEXT("The declared mesh does not have this LOD."));
		if(!O.TryGetArrayField(TEXT("digits"),Digits) || Digits->IsEmpty()) return Bad(At(K,TEXT("digits")),TEXT("Provide the participating finger roots."));
		if(!AddBone(O.TryGetField(TEXT("hand")),At(K,TEXT("hand")))) return false;
		for(int32 I=0;I<Digits->Num();++I) if(!AddBone((*Digits)[I],At(At(K,TEXT("digits")),FString::FromInt(I)))) return false;
		if(!AddBone(O.TryGetField(TEXT("thumb")),At(K,TEXT("thumb")))) return false;
		for(int32 B:R.Bones)
		{
			if(P.Skeleton.Bones[B].MeshIndex==INDEX_NONE) return Bad(K,FString::Printf(TEXT("Declared hand bone %s is absent from the target mesh."),*P.Skeleton.Bones[B].Frame.Name.ToString()));
			int32 A=B; while(A!=INDEX_NONE && A!=R.Bones[0]) A=P.Skeleton.Bones[A].Parent;
			if(A==INDEX_NONE) return Bad(K,TEXT("Digit and thumb roots must belong to the declared hand."));
		}
		const auto Crossing=Child(O,TEXT("crossing_cm")); double Count=0.;
		if(!Crossing || Crossing->Values.Num()!=3 || !Finite(Crossing->TryGetField(TEXT("single")),R.SingleCm) || !Finite(Crossing->TryGetField(TEXT("each")),R.EachCm)
			|| !Finite(Crossing->TryGetField(TEXT("count")),Count) || R.SingleCm<=0 || R.EachCm<=0 || Count<1 || Count>MAX_int32 || Count!=FMath::FloorToDouble(Count))
			return Bad(At(K,TEXT("crossing_cm")),TEXT("Use positive single and each distances and a positive integer count."));
		R.Count=int32(Count);
		if(O.HasField(TEXT("partition")))
		{
			const auto Part=Child(O,TEXT("partition")); const auto PK=At(K,TEXT("partition"));
			if(!Part || Part->Values.Num()!=6) return Bad(PK,TEXT("Supply the six measured partition parameters."));
			const TPair<const TCHAR*,double*> Fields[]={{TEXT("hand_vertex_min_weight"),&R.HandMin},{TEXT("digit_mean_min_weight"),&R.DigitMin},
				{TEXT("finger_root_exclusion"),&R.FingerExclusion},{TEXT("thumb_root_exclusion"),&R.ThumbExclusion},{TEXT("palm_digit_max_weight"),&R.PalmMax},{TEXT("adjacency_tolerance_cm"),&R.AdjacencyCm}};
			for(const auto& Pair:Fields)
				if(!Finite(Part->TryGetField(Pair.Key),*Pair.Value) || *Pair.Value<0. || (Pair.Value!=&R.AdjacencyCm && *Pair.Value>1.))
					return Bad(At(PK,Pair.Key),TEXT("Invalid partition coefficient or adjacency distance."));
		}
	}
	P.Geometry.Add(MoveTemp(R)); return true;
}
bool FCompiler::Anchors(const FJsonObject& O,const FPath& K)
{
	TArray<FString> Names; UaiJson::GetKeys(O.Values, Names); Names.Sort();
	for(const auto& Name:Names)
	{
		const auto Path=At(K,Name); const int32* Id=SupportByName.Find(Name);
		if(!Id) return Bad(Path,TEXT("No such support chain in the definition."));
		const auto Row=Child(O,Name);
		if(!Row || Row->Values.Num()!=1 || !Row->HasField(TEXT("anchor"))) return Bad(Path,TEXT("Supply the support anchor."));
		auto A=Row->TryGetField(TEXT("anchor"));
		FGeometryConstraint R; R.Kind=EGeometryRule::SupportAnchor; R.Support=*Id; R.Group=Group; R.Source=Path;
		if(A->Type==EJson::String && A->AsString()==TEXT("reference")) {}
		else
		{
			auto Frame=Obj(A); FString Space;
			if(!Frame || Frame->Values.Num()!=3 || !Frame->TryGetStringField(TEXT("space"),Space) || (Space!=TEXT("component") && Space!=TEXT("sequence_world")))
				return Bad(At(Path,TEXT("anchor")),TEXT("Choose reference or an explicit component/sequence_world anchor."));
			double V[7]; int32 N=0;
			for(const auto* Field:{TEXT("translation_cm"),TEXT("rotation_xyzw")})
			{
				const TArray<FValue>* Digits=nullptr; const int32 Expected=N==0?3:4;
				if(!Frame->TryGetArrayField(Field,Digits) || Digits->Num()!=Expected) return Bad(At(At(Path,TEXT("anchor")),Field),TEXT("Incorrect anchor vector size."));
				for(const auto& D:*Digits) if(!Finite(D,V[N++])) return Bad(At(At(Path,TEXT("anchor")),Field),TEXT("Expected a finite anchor component."));
			}
			FQuat Q(V[3],V[4],V[5],V[6]); if(FMath::Abs(Q.Size()-1.)>1e-4) return Bad(At(At(Path,TEXT("anchor")),TEXT("rotation_xyzw")),TEXT("Anchor rotation must be a unit quaternion."));
			R.bReferenceAnchor=false; R.bWorldAnchor=Space==TEXT("sequence_world"); R.Anchor=FTransform(Q.GetNormalized(),FVector(V[0],V[1],V[2]));
		}
		P.Geometry.Add(MoveTemp(R));
	}
	return true;
}
}
