#include "Domains/Animation/BoneAuthoring/Collision/UeAgentContactSurfaceReadback.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationSource.h"
#include "Components/SkeletalMeshComponent.h"
#include "Dom/JsonObject.h"
#include "GameFramework/Actor.h"
#include <limits>

namespace UE::UAI::BoneAuthoring::Collision
{
FContactSurfaceReadback::FContactSurfaceReadback(const FString& Owner, FName FromBone, const Input::FReference& To)
{
	Binding[0] = Owner;
	Bone[0] = FromBone;
	Binding[1] = To.Kind == Input::EReferenceKind::SameTreeBone ? Owner : To.Binding;
	Bone[1] = To.Bone;
	if (Binding[1].IsEmpty())
		Missing.Add(TEXT("The target is a coordinate frame without an explicit scene surface."));
}
void FContactSurfaceReadback::Observe(const FString& Alias, UObject& Selected)
{
	if (Binding[1].IsEmpty())
		return;
	const bool First = Alias == Binding[0], Second = Alias == Binding[1];
	if (First || (Second && !Bone[1].IsNone()))
	{
		auto* Mesh = Source::BoundMeshComponent(&Selected);
		FString Why;
		const int Lod = Mesh ? Mesh->GetPredictedLODLevel() : INDEX_NONE;
		auto Data = Mesh && Mesh->IsRegistered() ? FMeshLOD::ReadObserved(*Mesh, Lod, Why) : nullptr;
		if (!Data)
			Missing.Add(Alias + TEXT(": ") + (Why.IsEmpty() ? TEXT("No registered mesh render surface.") : Why));
		else
		{
			const int Ids[] = {First ? Data->Names.IndexOfByKey(Bone[0]) : INDEX_NONE,
			                   Second ? Data->Names.IndexOfByKey(Bone[1]) : INDEX_NONE};
			TArray<int> Faces[2];
			for (int I = 0; I < Data->Faces.Num(); ++I)
				for (int Side = 0; Side < 2; ++Side)
					if (Ids[Side] != INDEX_NONE && Data->Faces[I].Bone == Ids[Side])
						Faces[Side].Add(I);
			for (int Side = 0; Side < 2; ++Side)
				if ((Side == 0 ? First : Second) && !Bone[Side].IsNone())
				{
					auto Region = Data->Select({Alias, Data->Asset, TEXT("render"), Bone[Side], NAME_None, Lod, Lod}, Faces[Side]);
					if (!Region)
					{
						Missing.Add(Alias + TEXT(".") + Bone[Side].ToString() + TEXT(": no attributed faces in the observed LOD."));
						continue;
					}
					FRegionPose P;
					const auto& Transforms = Mesh->GetComponentSpaceTransforms();
					// The selected surface can use native skin influences outside the author's joint tree.
					if (!P.Skin(Region, Mesh->GetComponentTransform(), [&](FName Influence, FTransform& T) {
						const int I = Mesh->GetBoneIndex(Influence);
						if (!Transforms.IsValidIndex(I) || !Mesh->RequiredBones.Contains(I)) return false;
						T = Transforms[I];
						return true;
					}, Why))
						Missing.Add(Why);
					else if (Side == 0)
						From = MoveTemp(P);
					else
						Bodies.Add(MoveTemp(P));
				}
		}
	}
	if (!Second || !Bone[1].IsNone())
		return;
	auto ReadBody = [&](UPrimitiveComponent& Component) {
		if (!Component.IsRegistered())
			return;
		auto Native = ReadObstacle(Component, true);
		Missing.Append(Native.Uncovered);
		for (const auto& Shape : Native.Shapes)
		{
			FRegionPose P;
			FString Why;
			if (P.ObserveObstacle(Shape, Component, Why))
				Bodies.Add(MoveTemp(P));
			else
				Missing.Add(Why);
		}
	};
	if (auto* P = Cast<UPrimitiveComponent>(&Selected))
		ReadBody(*P);
	else if (auto* Actor = Cast<AActor>(&Selected))
	{
		TInlineComponentArray<UPrimitiveComponent*> Parts(Actor);
		for (auto* Part : Parts)
			if (Part) ReadBody(*Part);
	}
	if (Bodies.IsEmpty())
		Missing.Add(Alias + TEXT(": no registered native target shape."));
}
namespace
{
using FJson = TSharedRef<FJsonObject>;
void Vector(FJson O, const TCHAR* Key, const FVector& V)
{
	O->SetArrayField(Key, {MakeShared<FJsonValueNumber>(V.X), MakeShared<FJsonValueNumber>(V.Y), MakeShared<FJsonValueNumber>(V.Z)});
}
FJson Identity(const FRegionPose& P)
{
	const auto& Id = P.Region->Id;
	auto O = MakeShared<FJsonObject>();
	O->SetStringField(TEXT("asset"), Id.Asset);
	O->SetStringField(TEXT("shape"), Id.Shape);
	if (!Id.Region.IsNone()) O->SetStringField(TEXT("bone"), Id.Region.ToString());
	if (Id.Lod != INDEX_NONE) O->SetNumberField(TEXT("lod"), Id.Lod);
	if (Id.Shape != TEXT("render")) O->SetStringField(TEXT("component"), Id.Instance);
	if (P.Region->Kind == ESurface::Sphere)
	{
		O->SetNumberField(TEXT("radius_cm"), P.Radius);
		Vector(O, TEXT("center_cm"), P.Ends[0]);
	}
	return O;
}
FJson Point(const FSurfacePoint& P)
{
	auto O = MakeShared<FJsonObject>();
	Vector(O, TEXT("world_cm"), P.World);
	if (P.Triangle != INDEX_NONE)
	{
		O->SetNumberField(TEXT("triangle"), P.Triangle);
		O->SetNumberField(TEXT("section"), P.Section);
		Vector(O, TEXT("barycentric"), P.Barycentric);
	}
	return O;
}
}
TSharedRef<FJsonObject> FContactSurfaceReadback::Measure(Input::FRational At)
{
	auto Out = MakeShared<FJsonObject>();
	Out->SetStringField(TEXT("source"), TEXT("native_sequence_playback"));
	Out->SetStringField(TEXT("from_binding"), Binding[0]);
	Out->SetStringField(TEXT("target_binding"), Binding[1]);

	TArray<TSharedPtr<FJsonValue>> Rows;
	if (From.Region)
	{
		Out->SetObjectField(TEXT("from"), Identity(From));
		for (const auto& B : Bodies)
		{
			auto Row = MakeShared<FJsonObject>();
			Row->SetObjectField(TEXT("target"), Identity(B));
			FPairSample S;
			FString Why;
			const double Scale = FMath::Max(From.Bounds.GetExtent().GetMax(), B.Bounds.GetExtent().GetMax());
			const double Tol = FMath::Max(UE_DOUBLE_KINDA_SMALL_NUMBER, Scale * std::numeric_limits<float>::epsilon());
			FSurfacePair Pair(Binding[0] == Binding[1] && !Bone[1].IsNone());
			if (!Pair.Sample(From, B, At, Tol, true, {}, S, Why))
				Missing.Add(Why);
			else
			{
				Row->SetNumberField(TEXT("precision_cm"), S.ErrorCm);
				if (!S.Complete) Missing.Add(S.Coverage);
				const FWitness* Selected = nullptr;
				double Longest = 0.;
				for (const auto& W : S.Witnesses)
				{
					if (W.Kind == EFeature::Crossing && !W.SignedGap)
						Longest = FMath::Max(Longest, (W.Line[1]-W.Line[0]).Size());
					if (!Selected || (W.SignedGap && (!Selected->SignedGap || *W.SignedGap < *Selected->SignedGap)) ||
					    (!W.SignedGap && !Selected->SignedGap && W.Measure > Selected->Measure))
						Selected = &W;
				}
				if (Selected)
				{
					Row->SetStringField(TEXT("relation"), FeatureName(Selected->Kind));
					Row->SetObjectField(TEXT("from_point"), Point(Selected->Point[0]));
					Row->SetObjectField(TEXT("target_point"), Point(Selected->Point[1]));
					if (S.Complete && Selected->SignedGap && Selected->SeparationNormal)
					{
						Row->SetNumberField(TEXT("signed_gap_cm"), *Selected->SignedGap);
						Vector(Row, TEXT("from_to_normal"), *Selected->SeparationNormal);
					}
					if (Longest > 0.) Row->SetNumberField(TEXT("longest_crossing_segment_cm"), Longest);
				}
				else
					Missing.Add(TEXT("No resolved surface feature for these endpoints."));
			}
			Rows.Add(MakeShared<FJsonValueObject>(Row));
		}
	}
	Out->SetArrayField(TEXT("pairs"), Rows);
	if (!Missing.IsEmpty())
	{
		TArray<TSharedPtr<FJsonValue>> Reasons;
		for (const auto& S : Missing) Reasons.Add(MakeShared<FJsonValueString>(S));
		Out->SetArrayField(TEXT("uncovered"), Reasons);
	}
	return Out;
}
} // namespace UE::UAI::BoneAuthoring::Collision
