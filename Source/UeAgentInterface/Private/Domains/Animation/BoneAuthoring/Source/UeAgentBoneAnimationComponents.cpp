#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationValidation.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneResponse.h"

namespace UE::UAI::BoneAuthoring::Source
{
namespace
{
bool Disjoint(FSourceValidator& V, const FNode& N, TArray<FWindow>& Windows)
{
	Windows.Sort([](const FWindow& A, const FWindow& B) { return A.Begin < B.Begin; });
	for (int32 I = 1; I < Windows.Num(); ++I)
		if (Windows[I].Begin < Windows[I - 1].End)
			return V.Fail(N, TEXT("Time ranges on this component overlap."));
	return true;
}
bool Stiffness(FSourceValidator& V, const FNode& N, const FWindow& Parent)
{
	if (N.Null())
		return true;
	if (!V.Fields(N, {TEXT("value"), TEXT("segments")}))
		return false;
	auto Check = [&](const FNode& X) {
		return (X.Number() && X.Value->AsNumber() >= 0. && X.Value->AsNumber() <= 1.) ||
		       V.Fail(X, TEXT("Stiffness must be between zero and one."));
	};
	auto X = N.At(TEXT("value"));
	if (X.Value && !Check(X))
		return false;
	auto Segs = N.At(TEXT("segments"));
	if (!Segs.Value)
		return true;
	if (Segs.Value->Type != EJson::Array)
		return V.Fail(Segs, TEXT("Supply an array of stiffness segments."));
	TArray<FWindow> Windows;
	for (int32 I = 0; I < Segs.Value->AsArray().Num(); ++I)
	{
		auto S = Segs.At(I);
		FWindow W;
		if (!V.Fields(S, {TEXT("range"), TEXT("value")}) || !V.Range(S.At(TEXT("range")), &Parent, W) ||
		    !Check(S.At(TEXT("value"))))
			return false;
		Windows.Add(W);
	}
	return Disjoint(V, Segs, Windows);
}
bool Response(FSourceValidator &V, const FNode &N)
{
	if (N.Null())
		return true;
	if (!N.Object())
		return V.Fail(N, TEXT("Supply an object with the follow response parameters."));
	FResponse Spec;
	FString Field, Why;
	return FResponse::Read(*N.Object(), Spec, Field, Why) || V.Fail(N.At(Field), Why);
}
} // namespace
bool FSourceValidator::Components(const FNode& N, const FBinding& Binding, const FCompiledSkeletonDefinition& Profile,
                                  const FJsonObject& Def, const FWindow& Scope)
{
	if (!N.Object())
		return true;
	const FObject* DefinedBones = nullptr;
	Def.TryGetObjectField(TEXT("bones"), DefinedBones);
	for (const auto& Pair : N.Object()->Values)
	{
		const FString& PairName = UaiJson::Name(Pair.Key);
		auto B = N.At(PairName);
		const auto Index = Profile.IndexByName.Find(FName(*Pair.Key));
		if (!Index || Profile.Bones[*Index].MeshIndex == INDEX_NONE ||
		    Profile.Bones[*Index].Frame.Name.ToString() != PairName)
			return Fail(B, TEXT("Select an existing native bone of this binding."), TEXT("animation_bone_unresolved"));
		if (!Map(B))
			return false;
		const auto& Frame = Profile.Bones[*Index].Frame;
		const FObject *BoneRow = nullptr, *Derived = nullptr;
		if (DefinedBones && (*DefinedBones)->TryGetObjectField(Pair.Key, BoneRow))
			(*BoneRow)->TryGetObjectField(TEXT("derived"), Derived);
		for (const auto& Entry : B.Object()->Values)
		{
			const FString& EntryName = UaiJson::Name(Entry.Key);
			auto C = B.At(EntryName);
			EJointComponent Field = EJointComponent::Count;
			for (int32 I = 0; I < int(EJointComponent::Count); ++I)
				if (ComponentName(EJointComponent(I)).ToString() == EntryName && Frame.IsOpen(EJointComponent(I)))
				{
					Field = EJointComponent(I);
					break;
				}
			if (Field == EJointComponent::Count || (Derived && (*Derived)->HasField(Entry.Key)))
				return Fail(C, TEXT("Choose an independent open component from the bound definition."));
			if (!Fields(C, {TEXT("follow"), TEXT("keep_native")}))
				return false;
			const auto Follow = C.At(TEXT("follow")), Keep = C.At(TEXT("keep_native"));
			if (!Map(Follow))
				return false;
			TArray<FWindow> Windows;
			if (Follow.Object())
				for (const auto& Span : Follow.Object()->Values)
				{
					auto S = Follow.At(UaiJson::Name(Span.Key));
					FWindow W;
					if (!Fields(S, {TEXT("range"), TEXT("rest"), TEXT("drive"), TEXT("stiffness"), TEXT("response"), TEXT("model")}) ||
					    !Range(S.At(TEXT("range")), &Scope, W) || !Response(*this, S.At(TEXT("response"))) ||
					    !Stiffness(*this, S.At(TEXT("stiffness")), W) ||
				    !ModelFields(S.At(TEXT("model")), {TEXT("follow")}, W))
						return false;
					auto Rest = S.At(TEXT("rest"));
					if (!Rest.Null())
					{
						if (Rest.Text() && Rest.Value->AsString() == TEXT("entry"))
						{
							// The solver captures the accepted local coordinate at entry.
						}
						else if (Field == EJointComponent::Orientation)
						{
							double Q[4];
							if (!Values(Rest, 4, Q))
								return false;
							if (FMath::Abs(FQuat(Q[0], Q[1], Q[2], Q[3]).Size() - 1.) > 1.e-4)
								return Fail(Rest, TEXT("Orientation rest requires a unit quaternion."));
						}
						else if (!Rest.Number() || (Field >= EJointComponent::ScaleX && Rest.Value->AsNumber() <= 0.))
							return Fail(Rest, TEXT("Rest requires a finite component value and positive scale."));
					}
					const auto Drive = S.At(TEXT("drive"));
					if (Drive.Value)
					{
						if (Field == EJointComponent::Orientation)
						{
							double Rate[3];
							if (!Values(Drive, 3, Rate)) return false;
						}
						else if (!Drive.Number())
							return Fail(Drive, TEXT("Supply a finite signed rate for the joint component."));
					}
					Windows.Add(W);
				}
			if (!Disjoint(*this, Follow, Windows))
				return false;
			if (Keep.Value)
			{
				if (Keep.Value->Type != EJson::Array)
					return Fail(Keep, TEXT("Supply an array of native retention ranges."));
				for (int32 I = 0; I < Keep.Value->AsArray().Num(); ++I)
				{
					FWindow W;
					if (!Range(Keep.At(I), &Scope, W))
						return false;
				}
			}
		}
	}
	return true;
}
bool FSourceValidator::Contacts(const FNode& N, const FBinding& Binding, const FWindow& Scope)
{
	if (!Map(N))
		return false;
	if (!N.Object())
		return true;
	for (const auto& Pair : N.Object()->Values)
	{
		auto C = N.At(UaiJson::Name(Pair.Key));
		FWindow W;
		FName Source;
		FTransform Local;
		if (!Fields(C, {TEXT("range"), TEXT("from"), TEXT("target"), TEXT("lock"), TEXT("offset"), TEXT("arrival"),
		                TEXT("mode"), TEXT("gap"), TEXT("direction"), TEXT("velocity"), TEXT("radius_cm"),
		                TEXT("angular_velocity"), TEXT("release_velocity"), TEXT("target_radius_cm"),
		                TEXT("pairs"), TEXT("review_mesh"), TEXT("guard_cm"), TEXT("from_lod"), TEXT("target_lod"), TEXT("strength"), TEXT("grip"), TEXT("clearance_cm"), TEXT("fade_in_s"), TEXT("fade_out_s")}) ||
		    !Range(C.At(TEXT("range")), &Scope, W))
			return false;
		auto From = C.At(TEXT("from")), Lock = C.At(TEXT("lock")), Offset = C.At(TEXT("offset")),
		     Arrival = C.At(TEXT("arrival"));
		auto Mode = C.At(TEXT("mode"));
		if (Mode.Value && !Mode.Named({TEXT("patch"), TEXT("fixed"), TEXT("touch"), TEXT("slide"), TEXT("roll"), TEXT("avoid"), TEXT("release")}))
			return Fail(Mode, TEXT("Choose patch, fixed, touch, slide, roll, avoid or release."));
		if (Mode.Named({TEXT("patch")}))
		{
			// A patch is a soft material correspondence. Other response
			// laws and explicit equalities are independent named contacts.
			if (!Fields(C, {TEXT("range"), TEXT("from"), TEXT("target"), TEXT("mode"), TEXT("pairs"),
				TEXT("review_mesh"), TEXT("guard_cm"), TEXT("from_lod"), TEXT("target_lod"), TEXT("strength"), TEXT("grip"), TEXT("clearance_cm"),
			                TEXT("arrival"), TEXT("fade_in_s"), TEXT("fade_out_s")}))
				return false;
			const auto Review=C.At(TEXT("review_mesh"));
			if (Review.Value && Review.Value->Type!=EJson::Boolean)
				return Fail(Review,TEXT("Use true to review both render meshes on native playback, or false to omit this diagnostic."));
			const auto Clearance = C.At(TEXT("clearance_cm"));
			if (Clearance.Value && (!Clearance.Number() || !FMath::IsFinite(Clearance.Value->AsNumber()) || Clearance.Value->AsNumber()<0.))
				return Fail(Clearance, TEXT("Use a finite nonnegative approach clearance in centimetres."));
			for (const TCHAR* Key : {TEXT("from_lod"), TEXT("target_lod")})
			{
				const auto Lod = C.At(Key);
				if (!Lod.Value) continue;
				int32 Index;
				if (!Lod.Number() || !Lod.Value->TryGetNumber(Index) || Index < 0 || Lod.Value->AsNumber() != Index)
					return Fail(Lod, TEXT("Use the nonnegative integer LOD index of the selected surface."));
			}
			const auto Guard = C.At(TEXT("guard_cm"));
			if (Guard.Value && (!Guard.Number() || !FMath::IsFinite(Guard.Value->AsNumber()) ||
			    Guard.Value->AsNumber()<0. || !C.At(TEXT("from_lod")).Value || !C.At(TEXT("target_lod")).Value))
				return Fail(Guard, TEXT("Use a nonnegative branch clearance in cm with both mesh LODs and a rigid target."));
			const auto Pairs = C.At(TEXT("pairs"));
			if (!Map(Pairs, true)) return false;
			for (const auto& Item : Pairs.Object()->Values)
			{
				const auto P = Pairs.At(UaiJson::Name(Item.Key));
				double Vector[3];
				if (!Fields(P, {TEXT("from_cm"), TEXT("target_cm"), TEXT("from_surface_bone"), TEXT("target_surface_bone"), TEXT("weight"), TEXT("response"), TEXT("direction"), TEXT("gap"), TEXT("support_cm")}))
					return false;
				const auto Weight = P.At(TEXT("weight")), Response = P.At(TEXT("response"));
				const bool Closest = Response.Named({TEXT("fit"), TEXT("outside"), TEXT("grasp")});
				const auto Area = P.At(TEXT("support_cm")), SitePoint = P.At(TEXT("from_cm"));
				if (SitePoint.Value || !Closest)
				{
					if (!Values(SitePoint, 3, Vector)) return false;
				}
				else if (!C.At(TEXT("from_lod")).Value || Area.Value)
					return Fail(P, TEXT("A whole skin region needs from_lod. To restrict its radius, also set from_cm."));
				if (Response.Named({TEXT("grasp")}) && !C.At(TEXT("from_lod")).Value)
					return Fail(P, TEXT("grasp transports real skin on a rigid surface. Select from_lod and target_lod."));
				if (Area.Value && (!Area.Number() || !FMath::IsFinite(Area.Value->AsNumber()) ||
				    Area.Value->AsNumber() <= 0. || (!Closest && !Response.Named({TEXT("avoid"), TEXT("slide")})) ||
				    !C.At(TEXT("from_lod")).Value))
					return Fail(Area, TEXT("Use a positive radius in cm on a slide/fit/grasp or avoid/outside point with from_lod and from_cm."));
				auto Region = [&](const TCHAR* Key, const TCHAR* LodKey) {
					const auto Node = P.At(Key);
					if (!Node.Value) return true;
					if (!C.At(LodKey).Value)
						return Fail(Node, TEXT("Surface selection requires the corresponding skin LOD. Positions remain in the patch frame."));
					FName Name;
					return Bone(Node, Binding, Name);
				};
				if (!Region(TEXT("from_surface_bone"), TEXT("from_lod")) ||
				    !Region(TEXT("target_surface_bone"), TEXT("target_lod"))) return false;
				if (!Closest && !Values(P.At(TEXT("target_cm")), 3, Vector)) return false;
				if (Closest && (!C.At(TEXT("target_lod")).Value || P.At(TEXT("direction")).Value || P.At(TEXT("target_cm")).Value))
					return Fail(P, TEXT("grasp/fit/outside sample a rigid target_lod at every pose. Omit target_cm and direction, or select a fixed pair."));
				if (Weight.Value && (!Weight.Number() || !FMath::IsFinite(Weight.Value->AsNumber()) || Weight.Value->AsNumber() <= 0.))
					return Fail(Weight, TEXT("Provide a finite positive relative point weight."));
				if (Response.Value && !Response.Named({TEXT("grasp"), TEXT("stick"), TEXT("slide"), TEXT("avoid"), TEXT("fit"), TEXT("outside")}))
					return Fail(Response, TEXT("Choose grasp, stick, slide, avoid, fit or outside on this point pair."));
				const auto D = P.At(TEXT("direction")), G = P.At(TEXT("gap"));
				if (G.Value && (!G.Number() || !FMath::IsFinite(G.Value->AsNumber())))
					return Fail(G, TEXT("Use a finite signed surface separation in cm."));
				if (D.Value || (!Closest && (G.Value || (Clearance.Value && Clearance.Value->AsNumber()>0.))) || Response.Named({TEXT("slide"), TEXT("avoid")}))
				{
					if (!Values(D, 3, Vector)) return false;
					if (FVector(Vector[0], Vector[1], Vector[2]).GetSafeNormal().IsZero())
						return Fail(D, TEXT("Supply the outward normal in the target frame."));
				}
			}
		}
		else if (C.At(TEXT("guard_cm")).Value || C.At(TEXT("review_mesh")).Value || C.At(TEXT("pairs")).Value || C.At(TEXT("from_lod")).Value || C.At(TEXT("target_lod")).Value || C.At(TEXT("clearance_cm")).Value)
			return Fail(C, TEXT("Point correspondences, approach clearance, material LODs, guard_cm and review_mesh belong to mode patch."));
		for (const TCHAR* Name : {TEXT("direction"), TEXT("velocity"), TEXT("angular_velocity"), TEXT("release_velocity")})
		{
			auto X = C.At(Name);
			double Vector[3];
			if (!X.Value) continue;
			if (!Values(X, 3, Vector)) return false;
			if (FCString::Strcmp(Name, TEXT("direction")) == 0 && FVector(Vector[0], Vector[1], Vector[2]).GetSafeNormal().IsZero())
				return Fail(X, TEXT("Use a nonzero normal in the target frame."));
		}
		auto Gap = C.At(TEXT("gap")), Radius = C.At(TEXT("radius_cm"));
		if (Gap.Value && (!Gap.Number() || !FMath::IsFinite(Gap.Value->AsNumber())))
			return Fail(Gap, TEXT("Contact gap must be a finite signed centimetre value."));
		if (Radius.Value && (!Radius.Number() || !FMath::IsFinite(Radius.Value->AsNumber()) || Radius.Value->AsNumber() < 0.))
			return Fail(Radius, TEXT("Rolling radius must be finite and nonnegative in centimetres."));
		const bool FixedMode = !Mode.Value || Mode.Named({TEXT("fixed")});
		for (const TCHAR* Name : {TEXT("strength"), TEXT("grip"), TEXT("fade_in_s"), TEXT("fade_out_s"), TEXT("target_radius_cm")})
		{
			const auto X = C.At(Name);
			if (!X.Value) continue;
			if (FixedMode || !X.Number() || !FMath::IsFinite(X.Value->AsNumber()) || X.Value->AsNumber() < 0.)
				return Fail(X, TEXT("Supply a nonnegative finite value for a soft contact."));
		}
		if (C.At(TEXT("grip")).Value && !Mode.Named({TEXT("patch"),TEXT("slide"),TEXT("roll")}))
			return Fail(C.At(TEXT("grip")), TEXT("Use grip on patch, slide or roll for tangential tracking."));
		if (C.At(TEXT("target_radius_cm")).Value && !Mode.Named({TEXT("slide"),TEXT("avoid")}))
			return Fail(C.At(TEXT("target_radius_cm")), TEXT("Use slide or avoid for a spherical target. Set target to the centre."));
		if (!Fields(From, {TEXT("bone"), TEXT("frame")}) || !Bone(From.At(TEXT("bone")), Binding, Source) ||
		    !Frame(From.At(TEXT("frame")), Local) || !Reference(C.At(TEXT("target")), true) ||
		    (Lock.Value && !Fields(Lock, {TEXT("position"), TEXT("orientation")})))
			return false;
		if ((FixedMode && !Lock.Value) || (Lock.Value && Lock.Object()->Values.IsEmpty()))
			return Fail(Lock, TEXT("Specify contact position axes or whole orientation."));
		auto Pos = Lock.At(TEXT("position")), Rot = Lock.At(TEXT("orientation"));
		uint8 Mask;
		if (Pos.Value && !Axes(Pos, Mask))
			return false;
		if (Rot.Value && (Rot.Value->Type != EJson::Boolean || !Rot.Value->AsBool()))
			return Fail(Rot, TEXT("Use true to lock the whole contact orientation."));
		if (Offset.Value && !Offset.Named({TEXT("keep")}) && !Frame(Offset, Local))
			return false;
		if (Arrival.Value && !Arrival.Named({TEXT("impact"), TEXT("match")}))
			return Fail(Arrival, TEXT("Choose match or impact."));
	}
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Source
