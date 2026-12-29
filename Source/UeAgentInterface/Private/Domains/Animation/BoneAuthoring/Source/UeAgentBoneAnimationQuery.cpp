#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationSource.h"
#include "UeAgentAssetSearchText.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneRelations.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneMotionLimits.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationValidation.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneGoalRelation.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneMotionAnalysis.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentCompiledSkeletonDefinition.h"
#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentPhysicalResponse.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentSkeletonDefinition.h"
#include "DomainAdapters/Sequence/UeAgentSequenceAnimation.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Core/ContentDiscovery/UeAgentNativeTypeDiscovery.h"
#include "Animation/Skeleton.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "Modules/ModuleManager.h"

namespace UE::UAI::BoneAuthoring::Source
{
namespace
{
using namespace DomainAdapters::Sequence::Animation;
FValue Str(const FString& V)
{
	return MakeShared<FJsonValueString>(V);
}
FValue ObjectValue(const FObject& O)
{
	return MakeShared<FJsonValueObject>(O);
}
FObject New()
{
	return MakeShared<FJsonObject>();
}
FObject ObjectAt(const FJsonObject* O, const FString& Name)
{
	const FObject* Child = nullptr;
	return O && O->TryGetObjectField(Name, Child) ? *Child : nullptr;
}
FObject Address(const FString& Root, const FPath& P)
{
	auto A = New();
	A->SetStringField(TEXT("root"), Root);
	A->SetStringField(TEXT("file"), TEXT("animation.hjson"));
	TArray<FValue> Key;
	for (const FString& K : P)
		Key.Add(Str(K));
	A->SetArrayField(TEXT("key"), MoveTemp(Key));
	return A;
}
FPath Next(FPath K, const FString& Name)
{
	K.Add(Name);
	return K;
}
FValue Merge(const FValue& Saved, const FValue& Draft)
{
	if (!Draft)
		return Saved;
	if (Draft->Type != EJson::Object)
		return Draft;
	auto D = Draft->AsObject();
	bool Delete = false;
	if (D->Values.Num() == 1 && D->TryGetBoolField(TEXT("$delete"), Delete) && Delete)
		return nullptr;
	if (!Saved || Saved->Type != EJson::Object)
		return Draft;
	auto Result = MakeShared<FJsonObject>(*Saved->AsObject());
	for (const auto& Pair : D->Values)
	{
		auto M = Merge(Result->TryGetField(Pair.Key), Pair.Value);
		if (M)
			Result->SetField(Pair.Key, M);
		else
			Result->RemoveField(Pair.Key);
	}
	return ObjectValue(Result);
}
FString UniqueDefinitionPath(USkeletalMesh& Mesh)
{
	auto& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
	TArray<FAssetData> Assets;
	Registry.GetAssetsByClass(UUeAgentSkeletonDefinition::StaticClass()->GetClassPathName(), Assets);
	const FSoftObjectPath Skeleton(Mesh.GetSkeleton()), MeshPath(&Mesh);
	const FName SkeletonTag = GET_MEMBER_NAME_CHECKED(UUeAgentSkeletonDefinition, Skeleton);
	const FName MeshTag = GET_MEMBER_NAME_CHECKED(UUeAgentSkeletonDefinition, TargetMesh);
	FString Only;
	for (const FAssetData& Asset : Assets)
	{
		auto* Definition = Cast<UUeAgentSkeletonDefinition>(Asset.GetSoftObjectPath().ResolveObject());
		if (!Definition && Asset.TagsAndValues.Contains(SkeletonTag))
		{
			if (UE::UAI::ContentDiscovery::ReadAssetPathTag(Asset, SkeletonTag) != Skeleton.GetAssetPath()) continue;
			const auto Target = UE::UAI::ContentDiscovery::ReadAssetPathTag(Asset, MeshTag);
			if (!Target.IsNull() && Target != MeshPath.GetAssetPath()) continue;
		}
		else
		{
			// Legacy packages predate searchable references. Use package dependencies only
			// to exclude unrelated packages; a dependency alone does not prove a match.
			if (!Definition)
			{
				TArray<FName> Dependencies;
				if (!Skeleton.IsNull() && Registry.GetDependencies(Asset.PackageName, Dependencies,
					UE::AssetRegistry::EDependencyCategory::Package) && !Dependencies.IsEmpty()
					&& !Dependencies.Contains(Skeleton.GetAssetPath().GetPackageName())) continue;
				Definition = Cast<UUeAgentSkeletonDefinition>(Asset.GetAsset());
			}
			if (!Definition || Definition->Skeleton.ToSoftObjectPath() != Skeleton ||
				(!Definition->TargetMesh.IsNull() && Definition->TargetMesh.ToSoftObjectPath() != MeshPath)) continue;
		}
		if (!Only.IsEmpty()) return {};
		Only = Asset.GetObjectPathString();
	}
	return Only;
}
FObject RoleEntry(ULevelSequence& Sequence, FBinding& Binding)
{
	auto Role = New();
	Role->SetStringField(TEXT("skeleton_definition"), UniqueDefinitionPath(*Binding.Mesh));
	const auto Playback = Sequence.GetMovieScene()->GetPlaybackRange();
	if (Playback.HasLowerBound() && Playback.HasUpperBound())
		Role->SetArrayField(TEXT("range"), {DisplayFrame(Sequence, Playback.GetLowerBoundValue()),
		                                    DisplayFrame(Sequence, Playback.GetUpperBoundValue())});
	return Role;
}
TArray<FValue> Numbers(std::initializer_list<double> V)
{
	TArray<FValue> A;
	for (double X : V)
		A.Add(MakeShared<FJsonValueNumber>(X));
	return A;
}
Input::EGoalMode RelationMode(const FString& Text)
{
	Input::EGoalMode Mode = Input::EGoalMode::Exact;
	Input::Relation::ParseMode(Text, Mode);
	return Mode;
}
bool IsRelation(const FString& Mode)
{
	return RelationMode(Mode) != Input::EGoalMode::Exact;
}
bool IsSurface(const FString& Mode)
{
	return Mode == TEXT("patch") || Mode == TEXT("touch") || Mode == TEXT("slide") || Mode == TEXT("roll") ||
	       Mode == TEXT("avoid") || Mode == TEXT("release");
}
const TCHAR* RelationUnit(const FString& Mode)
{
	return Input::Relation::Unit(RelationMode(Mode));
}
FObject MarkerTemplate(const FObject& Binding)
{
	auto Rule = New(), Entry = New(), Group = New(), Targets = New(), Contacts = New();
	if (Binding)
		if (auto Range = Binding->TryGetField(TEXT("range"))) Group->SetField(TEXT("range"),Range);
	const auto Source = ObjectAt(Binding.Get(),TEXT("targets"));
	const auto Surfaces = ObjectAt(Binding.Get(),TEXT("contacts"));
	auto Names = [](const FObject& Map) {
		TArray<FString> Keys;
		if (Map) UaiJson::GetKeys(Map->Values, Keys);
		Keys.Sort();
		return Keys;
	};
	int Count = 0;
	for (const auto& Name : Names(Source))
	{
		auto Target = ObjectAt(Source.Get(),Name);
		auto Fields = New();
		const bool Rigid = ObjectAt(Target.Get(), TEXT("transform")).IsValid();
		if (auto Position = ObjectAt(Target.Get(),TEXT("position")); Position || Rigid)
		{
			FString Mode;
			if (Position) Position->TryGetStringField(TEXT("mode"),Mode);
			Fields->SetNumberField(TEXT("position"),Input::Relation::Unitless(RelationMode(Mode)) ? .01 : .2);
			++Count;
		}
		if (Count<2 && (Rigid || ObjectAt(Target.Get(),TEXT("orientation"))))
		{
			Fields->SetNumberField(TEXT("orientation"),2.);
			++Count;
		}
		if (!Fields->Values.IsEmpty()) Targets->SetObjectField(Name,Fields);
		if (Count>=2) break;
	}
	for (const auto& Name : Names(Surfaces))
	{
		if (Count>=2) break;
		auto Contact = ObjectAt(Surfaces.Get(),Name);
		FString Mode;
		if (!Contact || !Contact->TryGetStringField(TEXT("mode"),Mode) || !IsSurface(Mode) || Mode==TEXT("release")) continue;
		Contacts->SetNumberField(Name,.1);
		++Count;
	}
	Rule->SetNumberField(TEXT("existing_members"),Count);
	for (int I=1; Count<2; ++I)
	{
		const FString Name = FString::Printf(TEXT("select_target_%d"),I);
		if (Targets->HasField(Name)) continue;
		auto Placeholder = New();
		Placeholder->SetNumberField(TEXT("position"),.2);
		Targets->SetObjectField(Name,Placeholder);
		++Count;
	}
	if (!Targets->Values.IsEmpty()) Group->SetObjectField(TEXT("targets"),Targets);
	if (!Contacts->Values.IsEmpty()) Group->SetObjectField(TEXT("contacts"),Contacts);
	const auto Existing = ObjectAt(Binding.Get(),TEXT("marker_groups"));
	FString Label = TEXT("simultaneous");
	for (int I=2; Existing && Existing->HasField(Label); ++I) Label = FString::Printf(TEXT("simultaneous_%d"),I);
	Entry->SetObjectField(Label,Group);
	Rule->SetObjectField(TEXT("entry"),Entry);
	if (Existing) Rule->SetObjectField(TEXT("value"),Existing);
	auto Order = New(), Pair = New();
	Pair->SetStringField(TEXT("near"),TEXT("front_projection"));
	Pair->SetStringField(TEXT("far"),TEXT("back_projection"));
	Pair->SetNumberField(TEXT("gap_cm"),1.);
	Pair->SetNumberField(TEXT("tolerance_cm"),.1);
	Order->SetObjectField(TEXT("front_first"),Pair);
	Rule->SetObjectField(TEXT("depth_order_example"),Order);
	Rule->SetStringField(TEXT("meaning"),TEXT("Choose a shared range and existing names. Use positive soft tolerances. Position and contact gaps use cm, orientation uses degrees, direction uses unit chord and projection uses normalized screen distance. Optional depth_order compares two same-camera projections. Missing readings cannot confirm a span."));
	return Rule;
}
FTransform RefPose(const FBinding& B, int32 Bone)
{
	const auto& Ref = B.Mesh->GetRefSkeleton();
	FTransform T = Ref.GetRawRefBonePose()[Bone];
	for (int32 Parent = Ref.GetRawParentIndex(Bone); Parent != INDEX_NONE; Parent = Ref.GetRawParentIndex(Parent))
		T = T * Ref.GetRawRefBonePose()[Parent];
	return T;
}
FObject PointFrame(FVector V)
{
	auto Frame = New();
	Frame->SetArrayField(TEXT("translation_cm"), Numbers({V.X, V.Y, V.Z}));
	return Frame;
}
FObject ReferencePoint(FVector V)
{
	auto R = New();
	R->SetStringField(TEXT("space"), TEXT("component"));
	R->SetObjectField(TEXT("frame"), PointFrame(V));
	return R;
}
FObject ContactEntry(const FString& Bone, const FString& Mode, const FVector& Point, const FValue& Range,const FString& RigidAlias)
{
	auto Contact = New(), From = New();
	From->SetStringField(TEXT("bone"), Bone);
	From->SetObjectField(TEXT("frame"), PointFrame(FVector::ZeroVector));
	Contact->SetObjectField(TEXT("from"), From);
	Contact->SetObjectField(TEXT("target"), ReferencePoint(Point));
	const bool Grasp = Mode == TEXT("grasp");
	Contact->SetStringField(TEXT("mode"), Grasp ? FString(TEXT("patch")) : Mode);
	Contact->SetField(TEXT("range"), Range);
	if (Grasp || Mode == TEXT("patch"))
	{
		auto Pairs = New(), Pair = New();
		if (Grasp)
		{
			auto Target = New();
			Target->SetStringField(TEXT("binding"), RigidAlias);
			Contact->SetObjectField(TEXT("target"), Target);
			Contact->SetNumberField(TEXT("target_lod"), 0);
			Contact->SetBoolField(TEXT("review_mesh"), true);
			Contact->SetNumberField(TEXT("guard_cm"), 0.);
			Pair->SetStringField(TEXT("response"), TEXT("grasp"));
			Pair->SetStringField(TEXT("from_surface_bone"), Bone);
		}
		else
		{
			Pair->SetStringField(TEXT("response"), TEXT("stick"));
			Pair->SetArrayField(TEXT("from_cm"), Numbers({0., 0., 0.}));
			Pair->SetArrayField(TEXT("target_cm"), Numbers({0., 0., 0.}));
		}
		Pairs->SetObjectField(TEXT("a"), Pair);
		Contact->SetObjectField(TEXT("pairs"), Pairs);
		Contact->SetNumberField(TEXT("from_lod"), 0);
	}
	else if (Mode != TEXT("release"))
	{
		Contact->SetArrayField(TEXT("direction"), Numbers({0., 0., 1.}));
		Contact->SetNumberField(TEXT("gap"), 0.);
	}
	if (Mode == TEXT("slide")) Contact->SetArrayField(TEXT("velocity"), Numbers({0., 0., 0.}));
	if (Mode == TEXT("roll")) Contact->SetNumberField(TEXT("radius_cm"), 0.);
	return Contact;
}
FObject IntentTemplate(const FString& Selector,const FString& Name,const FString& Axis,const FValue& Range)
{
	auto Target=New(), Relation=New(), Active=New(), Span=New(), Actions=New(), Action=New();
	const bool Motor=Selector==TEXT("actuator"), Scalar=Motor || !Axis.IsEmpty();
	if (Motor) Relation->SetStringField(Selector,Name);
	else Target->SetStringField(Selector,Name);
	Relation->SetStringField(TEXT("kind"),Motor?TEXT("motor_fraction"):Scalar?TEXT("local_axis"):TEXT("relative_velocity"));
	if (!Axis.IsEmpty()) Relation->SetStringField(TEXT("axis"),Axis);
	TArray<FValue> Keys;
	if (Range && Range->Type==EJson::Array && Range->AsArray().Num()==2)
	{
		for (const auto& Time:Range->AsArray())
		{
			auto Point=New();
			Point->SetField(TEXT("at"),Time);
			if (Scalar) Point->SetNumberField(TEXT("value"),0.);
			else Point->SetArrayField(TEXT("value"),Numbers({0.,0.,0.}));
			Keys.Add(ObjectValue(Point));
		}
		Action->SetField(TEXT("range"),Range);
		Span->SetField(TEXT("range"),Range);
	}
	Action->SetArrayField(TEXT("keys"),MoveTemp(Keys));
	Actions->SetObjectField(TEXT("move"),Action);
	Span->SetObjectField(TEXT("actions"),Actions);
	Active->SetObjectField(TEXT("one"),Span);
	Relation->SetObjectField(TEXT("active"),Active);
	Target->SetObjectField(TEXT("relation"),Relation);
	return Target;
}
FObject IntentRules()
{
	auto R=New(), Units=New();
	Units->SetStringField(TEXT("local_axis"),TEXT("signed scalar deg or cm, use the resolved axis alias"));
	Units->SetStringField(TEXT("motor_fraction"),TEXT("scalar [-1,1], actuator only"));
	Units->SetStringField(TEXT("surface_gap"),TEXT("cm scalar, select a reference surface"));
	Units->SetStringField(TEXT("region_gap"),TEXT("cm scalar, at least one region and a reference surface"));
	Units->SetStringField(TEXT("inside"),TEXT("cm xyz centre plus radius_cm or min_cm and max_cm"));
	Units->SetStringField(TEXT("aim"),TEXT("cm xyz target point, optional local axis vector"));
	Units->SetStringField(TEXT("relative_velocity"),TEXT("cm/s xyz"));
	Units->SetStringField(TEXT("relative_spin"),TEXT("deg/s xyz"));
	Units->SetStringField(TEXT("force"),TEXT("N xyz"));
	Units->SetStringField(TEXT("torque"),TEXT("N m xyz"));
	R->SetObjectField(TEXT("relation"),Units);
	R->SetStringField(TEXT("source"),TEXT("Choose bone, site, region or set. motor_fraction takes none. Use addable with template=true and the definition name or local_axis."));
	R->SetStringField(TEXT("curve"),TEXT("Edit relation.active.<span>.actions.<action>.keys. Zero is an active request. Omit uncovered times for follow."));
	R->SetStringField(TEXT("reference"),TEXT("Set target.reference.binding and optional site or region. Only force/torque accept basis=reference|site|surface."));
	R->SetStringField(TEXT("overrides"),TEXT("Per member id: axis, active (replace named spans), weight, drive_group, or omit:true alone."));
	return R;
}
FObject TargetEntry(const FString& Bone, const FTransform& T, const FString& Channel, const FString& Mode)
{
	auto Target = New(), C = New(), Active = New(), Span = New(), Actions = New(), Action = New(), Key = New();
	const auto Q = T.GetRotation();
	FVector V = Channel == TEXT("scale") ? T.GetScale3D() : T.GetTranslation();
	if (IsRelation(Mode))
	{
		C->SetStringField(TEXT("mode"), Mode);
		if (Mode == TEXT("direction"))
		{
			V = Q.GetAxisX();
			C->SetArrayField(TEXT("direction_axis"), Numbers({1., 0., 0.}));
		}
		else if (Mode == TEXT("distance"))
			V = FVector(V.Size(), 0., 0.);
		else if (Mode == TEXT("axis_range"))
		{
			C->SetArrayField(TEXT("axis"), Numbers({1., 0., 0.}));
			C->SetNumberField(TEXT("min"), V.X);
			V = FVector(V.X, 0., 0.);
		}
		else
		{
			// A centred reference-pose seed. The user's calibrated view replaces this frame.
			Target->SetObjectField(TEXT("reference"), ReferencePoint(V - FVector(100., 0., 0.)));
			C->SetNumberField(TEXT("camera_hfov_deg"), 90.);
			C->SetNumberField(TEXT("camera_aspect"), 16. / 9.);
			C->SetNumberField(TEXT("confidence"), 1.);
			V = FVector(.5, .5, 0.);
		}
	}
	if (Channel == TEXT("transform"))
	{
		auto Pose = New();
		Pose->SetArrayField(TEXT("translation_cm"), Numbers({V.X, V.Y, V.Z}));
		Pose->SetArrayField(TEXT("rotation_xyzw"), Numbers({Q.X, Q.Y, Q.Z, Q.W}));
		Key->SetObjectField(TEXT("value"), Pose);
	}
	else
		Key->SetArrayField(TEXT("value"),
		                   Channel == TEXT("orientation") ? Numbers({Q.X, Q.Y, Q.Z, Q.W}) : Numbers({V.X, V.Y, V.Z}));
	Action->SetArrayField(TEXT("keys"), {ObjectValue(Key), ObjectValue(Key)});
	Actions->SetObjectField(TEXT("move"), Action);
	Span->SetObjectField(TEXT("actions"), Actions);
	Active->SetObjectField(TEXT("active"), Span);
	C->SetObjectField(TEXT("active"), Active);
	Target->SetObjectField(Channel, C);
	Target->SetStringField(TEXT("bone"), Bone);
	return Target;
}

// Physics lives next to the per-rig requests. A scene binding is the
// identity used by both the physical input and the native output writer.
bool SceneQuery(ULevelSequence& Sequence,const FJsonObject& Request,const FJsonObject* Draft,
                const FString& Root,const FPath& Key,const FString& Want,const FString& Text,
                FObject& Out,AssetEdit::FIssue& Issue)
{
	TSharedPtr<const FJsonObject> Saved;
	if (!ReadShared(Sequence,Saved,Issue)) return false;
	auto Effective=[&](const FString& SceneKey)
	{
		const auto V=Merge(Saved->TryGetField(SceneKey),Draft?Draft->TryGetField(SceneKey):nullptr);
		return V && V->Type==EJson::Object ? V->AsObject() : FObject{};
	};
	const FAssetSearchText SearchText(Text);
	const auto Scene=Effective(Key[0]);
	const FString Group=Key.Num()>1?Key[1]:FString{};
	const FString Alias=Key.Num()>2?Key[2]:FString{};
	const bool Participants=Group==TEXT("participants");
	const bool Initial=Group==TEXT("initial");
	auto Value=[&]()->FValue
	{
		if (!Scene) return nullptr;
		return Key.Num()==1 ? ObjectValue(Scene) : AssetEdit::ReadDraftValue(Scene,FPath(Key.GetData()+1,Key.Num()-1));
	};
	auto Entry=[&](const FString& Name,FObject& R)
	{
		auto Fields=New(),Spec=New();
		Spec->SetStringField(TEXT("base"),TEXT("free"));
		Fields->SetObjectField(Name,Spec);
		R->SetObjectField(TEXT("into"),Address(Root,{Key[0],TEXT("participants")}));
		R->SetObjectField(TEXT("entry"),Fields);
	};
	Out=New();
	if (Want!=TEXT("rules"))
	{
		TArray<FValue> Items;
		if (Participants && Key.Num()<=3)
		{
			FBindings Bindings(Sequence);
			const auto Map=ObjectAt(Scene.Get(),Group);
			auto Emit=[&](const FString& Name,bool Add)
			{
				if ((!Alias.IsEmpty() && Alias!=Name) || (!SearchText.Matches(Name))) return;
				auto R=New();
				R->SetStringField(TEXT("_kind"),TEXT("participant"));
				R->SetStringField(TEXT("name"),Name);
				R->SetStringField(TEXT("binding"),Name);
				const FPath SceneKey{Key[0],Group,Name};
				R->SetObjectField(TEXT("at"),Address(Root,SceneKey));
				if (Add)
				{
					bool Template=false;
					if (Request.TryGetBoolField(TEXT("template"),Template) && Template) Entry(Name,R);
				}
				else if (!Bindings.ByAlias.Contains(Name)) R->SetBoolField(TEXT("unresolved"),true);
				Items.Add(ObjectValue(R));
			};
			if (Want==TEXT("addable"))
			{
				for (const auto& B:Bindings.Entries)
					if (!Map || !Map->HasField(B.Alias)) Emit(B.Alias,true);
			}
			else if (Want==TEXT("existing") && Map)
				for (const auto& Pair:Map->Values) Emit(UaiJson::Name(Pair.Key),false);
		}
		else if (Want==TEXT("existing"))
		{
			const auto V=Value();
			auto Emit=[&](const FString& Name,const FPath& At)
			{
				if (!SearchText.Matches(Name)) return;
				auto R=New();
				R->SetStringField(TEXT("name"),Name);
				R->SetObjectField(TEXT("at"),Address(Root,At));
				Items.Add(ObjectValue(R));
			};
			if (V && V->Type==EJson::Object)
				for (const auto& KV:V->AsObject()->Values) Emit(UaiJson::Name(KV.Key),Next(Key,UaiJson::Name(KV.Key)));
			else if (V) Emit(Key.Last(),Key);
		}
		Out->SetArrayField(TEXT("items"),MoveTemp(Items));
		return true;
	}
	auto R=New();
	R->SetObjectField(TEXT("at"),Address(Root,Key));
	R->SetBoolField(TEXT("editable"),true);
	if (Key.Num()>=3 || (!Group.IsEmpty() && !Participants && !Initial && Group!=TEXT("fields")))
		if (auto V=Value()) R->SetField(TEXT("value"),V);
	if (Group.IsEmpty())
	{
		for (const TCHAR* Name:{TEXT("participants"),TEXT("initial"),TEXT("fields")})
			R->SetObjectField(Name,Address(Root,{Key[0],Name}));
		R->SetStringField(TEXT("method"),TEXT("Joint effort and forward dynamics. Use bone_animation for each rig, add free props here. No contact markers or follow track required."));
		R->SetStringField(TEXT("inspect"),TEXT("rules on bone_animation/<binding>, text=physical_response or physical_replay"));
	}
	if (Group.IsEmpty() || Group==TEXT("environment"))
		R->SetStringField(TEXT("environment"),TEXT("world_static (default) uses available blocking simple shapes in the binding world. none isolates explicit participants. No synthetic floor."));
	if (Group.IsEmpty() || Group==TEXT("gravity_m_s2"))
		R->SetArrayField(TEXT("default_gravity_m_s2"),Numbers({0.,0.,-9.80665}));
	if (Group.IsEmpty() || Group==TEXT("min_step_hz"))
		R->SetStringField(TEXT("min_step_hz"),TEXT("Optional positive Hz. Can raise the physical rate above 240 Hz. Output sampling is separate."));
	if (Group.IsEmpty() || Group==TEXT("verify_replay"))
		R->SetStringField(TEXT("verify_replay"),TEXT("Optional boolean. Reintegrate the accepted efforts and rows without feedback. Check native output separately."));
	if (Group.IsEmpty() || Group==TEXT("refine"))
		R->SetStringField(TEXT("refine"),TEXT("Optional boolean. Improve drive response with physical replay. Also used by periodic requests and optional avoidance. Does not change effort limits."));
	if (Group.IsEmpty() || Group==TEXT("refine_range"))
		R->SetStringField(TEXT("refine_range"),TEXT("Optional [start,end] in Sequence time. Limits changes to the drive response, not the downstream physical simulation."));
	if (Participants)
	{
		if (Alias.IsEmpty()) R->SetStringField(TEXT("select"),TEXT("Use addable + template with a Sequence binding alias. Verify collision, mass and friction before running."));
		else
		{
			FBindings Bindings(Sequence);
			const auto AliasRow=ObjectAt(Scene.Get(),Group);
			const auto* Binding=Bindings.Find(Alias);
			R->SetBoolField(TEXT("known_binding"),Binding!=nullptr);
			R->SetBoolField(TEXT("resolved"),Binding && Binding->Object);
			if (Binding && Binding->Object)
			{
				R->SetStringField(TEXT("object"),Binding->Object->GetPathName());
				if (Binding->Mesh) R->SetStringField(TEXT("mesh"),Binding->Mesh->GetPathName());
			}
			else R->SetStringField(TEXT("object_hint"),Binding?TEXT("Open the binding world and check the actor or template. No physical body confirmed."):TEXT("Select an existing Sequence binding alias."));
			if (Key.Num()==3 && Binding && (!AliasRow || !AliasRow->HasField(Alias))) Entry(Alias,R);
			R->SetObjectField(TEXT("initial"),Address(Root,{Key[0],TEXT("initial"),Alias}));
		}
		const FString SceneKey=Key.Num()>3?Key[3]:FString{};
		if (SceneKey.IsEmpty() || SceneKey==TEXT("base"))
			R->SetStringField(TEXT("base"),TEXT("free (default) responds to loads. fixed holds the base at entry. prescribed follows the sampled boundary. A rig's base.source only selects its initial pose."));
		if (SceneKey.IsEmpty() || SceneKey==TEXT("material"))
		{
			R->SetStringField(TEXT("material"),TEXT("Optional coefficients static_friction >= friction >= 0, restitution in [0,1]. Optional impact_speed_cm_s >= 0 overrides the legacy threshold (larger explicit value wins). Optional compression: {depth_mm>0,pressure_pa>0,exponent>=1,dissipation_s_m>=0}. Omit for rigid contact. Inherit unspecified values. Omitted static_friction rises to friction if needed."));
			R->SetStringField(TEXT("combine"),TEXT("Native pairs use UE material modes. Authored friction on either side uses geometric means. Authored restitution uses max. No normal load means no shear."));
			R->SetStringField(TEXT("verify"),TEXT("Inspect physical_response.contacts.pairs for applied coefficients, load duration, normal_ns, friction_ns, sticking, sliding and slip_m_s."));
		}
		const auto Roles=Effective(TEXT("bone_animation"));
		if (!Alias.IsEmpty() && Roles && Roles->HasField(Alias))
		{
			R->SetStringField(TEXT("body"),TEXT("The skeleton definition supplies all bodies. This material override applies to all its parts."));
			if (SceneKey.IsEmpty() || SceneKey==TEXT("surface_samples"))
				R->SetStringField(TEXT("surface_samples"),TEXT("Only for a boundary layer. Key by layer ID with {render_version,samples:[{at,world_cm:[[x,y,z],...]}]}. ")
					TEXT("Use the layer's resolved node order. Supply at least two increasing display times covering the solve. ")
					TEXT("A prescribed boundary applies impulses without receiving them. Check sources.<binding>.layers for uncovered data and native output."));
		}
		else
		{
			if (SceneKey.IsEmpty() || SceneKey==TEXT("output"))
				R->SetStringField(TEXT("output"),TEXT("Free object transform defaults to its own binding. Use output.binding for a separate unowned destination."));
			if (SceneKey.IsEmpty() || SceneKey==TEXT("shapes"))
				R->SetStringField(TEXT("shapes"),TEXT("Named shapes in part space. kind sphere radius_cm, capsule radius_cm + half_length_cm, box half_cm[3], convex points_cm[][3] + optional indices, or stationary plane. Optional center_cm, rotation [x,y,z,w], mass boolean."));
			if (SceneKey!=TEXT("material") && SceneKey!=TEXT("base") && SceneKey!=TEXT("output"))
				R->SetStringField(TEXT("body"),TEXT("Use native simple collision and mass data when available. Or supply shapes, source, mass_kg or density_kg_m3, optional com_cm and inertia_kg_m2 [xx,yy,zz,xy,xz,yz] about the COM."));
		}
	}
	if (Initial)
	{
		R->SetStringField(TEXT("binding"),TEXT("Map by participating alias. Optional world position_cm[3], rotation [x,y,z,w], linear_cm_s[3], angular_rad_s[3]. Only initializes the entry."));
		R->SetStringField(TEXT("joints"),TEXT("Rig only. joints and rates map definition coordinates to degrees or cm and corresponding units per second."));
	}
	if (Group==TEXT("fields"))
	{
		R->SetStringField(TEXT("kind"),TEXT("force_n, torque_nm, gravity_replace_m_s2, acceleration_add_m_s2 use range [begin,end). impulse_ns uses one at time."));
		R->SetStringField(TEXT("on"),TEXT("Binding alias or {binding,part? or bone?,point_cm?}. Optional field-level region is a list of local {part?,point_cm?,weight?,coverage?} samples."));
		R->SetStringField(TEXT("input"),TEXT("space world|binding|bone. value is [x,y,z] or {keys:[{at,value},...]}. Optional distribution uniform|mass|weighted. Coverage is a mass fraction."));
		R->SetStringField(TEXT("priority"),TEXT("gravity_replace_m_s2 only. Integer, default 0. Highest priority per mass share wins. Equal priorities average that share. Other acceleration is additive."));
	}
	Out->SetObjectField(TEXT("rule"),R);
	return true;
}
} // namespace
bool Seed(ULevelSequence& Sequence, const FPath& Key, const FObject& Doc)
{
	if (Key.IsEmpty() || Key[0] != TEXT("bone_animation"))
		return false;
	if (Key.Num() == 1)
	{
		if (!Doc->HasField(Key[0]))
			Doc->SetObjectField(Key[0], New());
		return true;
	}
	FBindings Bindings(Sequence);
	auto* B = Bindings.Find(Key[1]);
	if (!B || !B->Mesh)
		return false;
	const FPath Role{Key[0], Key[1]};
	if (!AssetEdit::ReadDraftValue(Doc, Role))
		AssetEdit::WriteDraftValue(Doc, Role, ObjectValue(RoleEntry(Sequence, *B)));
	if (Key.Num() == 2)
		return true;
	if (Key.Num() == 3 && (Key[2] == TEXT("targets") || Key[2] == TEXT("bones")))
	{
		AssetEdit::WriteDraftValue(Doc, Key, ObjectValue(New()));
		return true;
	}
	if (Key.Num() < 4 || Key[2] != TEXT("bones"))
		return false;
	const auto& Ref = B->Mesh->GetRefSkeleton();
	if (Ref.FindRawBoneIndex(FName(*Key[3])) == INDEX_NONE || Key.Num() > 5)
		return false;
	if (Key.Num() == 5)
	{
		auto Roles = ObjectAt(Doc.Get(), TEXT("bone_animation")), R = ObjectAt(Roles.Get(), Key[1]);
		FString Path;
		if (!R || !R->TryGetStringField(TEXT("skeleton_definition"), Path))
			return false;
		auto* D = LoadObject<UUeAgentSkeletonDefinition>(nullptr, *Path);
		const FName Name(*Key[3]);
		FCompiledSkeletonDefinition C;
		AssetEdit::FIssue Issue;
		if (!D || !FCompiledSkeletonDefinition::Compile(*D, B->Mesh, MakeArrayView(&Name, 1), C, Issue))
			return false;
		bool Open = false;
		for (int32 I = 0; I < int(EJointComponent::Count); ++I)
			if (ComponentName(EJointComponent(I)).ToString() == Key[4])
				Open = C.Bones.Last().Frame.IsOpen(EJointComponent(I));
		auto Row = ObjectAt(ObjectAt(D->ReadOverrides().Get(), TEXT("bones")).Get(), Key[3]),
		     Derived = ObjectAt(Row.Get(), TEXT("derived"));
		if (!Open || (Derived && Derived->HasField(Key[4])))
			return false;
	}
	AssetEdit::WriteDraftValue(Doc, Key, ObjectValue(New()));
	return true;
}
bool Query(ULevelSequence& Sequence, const FJsonObject& Request, const FPath& Key, const FJsonObject* Draft, FObject& Out,
           AssetEdit::FIssue& Issue)
{
	using namespace DomainAdapters::Sequence::Animation;
	FString Root = Sequence.GetPackage()->GetName(), Text, Want = TEXT("existing"), Filter;
	if (auto At = ObjectAt(&Request, TEXT("at")))
		At->TryGetStringField(TEXT("root"), Root);
	else
		Request.TryGetStringField(TEXT("at"), Root);
	Request.TryGetStringField(TEXT("text"), Text);
	const FAssetSearchText SearchText(Text);
	Request.TryGetStringField(TEXT("want"), Want);
	Request.TryGetStringField(TEXT("_bone_binding"), Filter);
	if (!Key.IsEmpty() && Key[0] == TEXT("physics_scene"))
		return SceneQuery(Sequence,Request,Draft,Root,Key,Want,Text,Out,Issue);
	if (!Key.IsEmpty() && Key[0] == TEXT("events"))
	{
		TSharedPtr<const FJsonObject> Stored;
		if (!ReadShared(Sequence, Stored, Issue))
			return false;
		const auto Saved = ObjectAt(Stored.Get(), TEXT("events")), Edited = ObjectAt(Draft, TEXT("events"));
		const FValue Event =
		    Key.Num() == 1
		        ? Merge(Stored->TryGetField(Key[0]), Draft ? Draft->TryGetField(Key[0]) : nullptr)
		        : Merge(Saved ? Saved->TryGetField(Key[1]) : nullptr, Edited ? Edited->TryGetField(Key[1]) : nullptr);
		if (!Event || Key.Num() > 2)
		{
			Issue = {TEXT("animation_event_unresolved"), TEXT("Select an existing shared event."), Key};
			Issue.File = File;
			return false;
		}
		Out = New();
		auto Row = New();
		Row->SetObjectField(TEXT("at"), Address(Root, Key));
		if (Want == TEXT("rules"))
		{
			Row->SetField(TEXT("value"), Event);
			Row->SetBoolField(TEXT("editable"), true);
			Out->SetObjectField(TEXT("rule"), Row);
		}
		else
			Out->SetArrayField(TEXT("items"),
			                   Want == TEXT("existing") ? TArray<FValue>{ObjectValue(Row)} : TArray<FValue>{});
		return true;
	}
	if (Key.Num() > 1 && !Filter.IsEmpty() && Filter != Key[1])
	{
		Issue = {TEXT("animation_binding_unresolved"), TEXT("The selected binding differs from the filter."), Key};
		Issue.File = File;
		return false;
	}
	if (Key.Num() > 1)
		Filter = Key[1];
	FBindings Bindings(Sequence);
	if (!Filter.IsEmpty() && !Bindings.ByAlias.Contains(Filter))
	{
		Issue = {TEXT("animation_binding_unresolved"), TEXT("No such Sequence binding."), Key};
		Issue.File = File;
		return false;
	}
	Out = New();
	TArray<FValue> Items;
	TSharedPtr<const FJsonObject> Stored;
	TMap<USkeletalMesh*, FObject> Templates;
	auto TemplateFor = [&](FBinding& Binding) {
		auto& Entry = Templates.FindOrAdd(Binding.Mesh);
		if (!Entry)
			Entry = RoleEntry(Sequence, Binding);
		return Entry;
	};
	auto Role = [&](const FString& Alias) -> FObject {
		if (!Stored && !ReadShared(Sequence, Stored, Issue))
			return nullptr;
		auto Saved = ObjectAt(Stored.Get(), TEXT("bone_animation")), Edited = ObjectAt(Draft, TEXT("bone_animation"));
		auto M = Merge(Saved ? Saved->TryGetField(Alias) : nullptr, Edited ? Edited->TryGetField(Alias) : nullptr);
		return M && M->Type == EJson::Object ? M->AsObject() : nullptr;
	};
	auto Emit = [&](const FPath& Path, const FBinding& B, const FString& Via = FString()) {
		auto R = New();
		R->SetObjectField(TEXT("at"), Address(Root, Path));
		R->SetStringField(TEXT("_kind"), TEXT("bone"));
		R->SetStringField(TEXT("binding"), B.Alias);
		if (!Via.IsEmpty())
			R->SetStringField(TEXT("via"), Via);
		Items.Add(ObjectValue(R));
		return R;
	};
	auto Fail = [&](const FPath& P, const TCHAR* Why) {
		Issue = {TEXT("animation_bone_location_unresolved"), Why, P};
		Issue.File = File;
		return false;
	};
	if (Key.Num()>=3 && Key[0]==TEXT("bone_animation") && Key[2]==TEXT("relations"))
	{
		auto Selected=Role(Key[1]);
		if (!Selected) return Fail(Key,TEXT("Select an authored skeletal binding."));
		FSourceValidator Validator(Sequence,Issue,Bindings);
		Validator.Authoring={Merge(Stored->TryGetField(TEXT("bone_animation")),Draft?Draft->TryGetField(TEXT("bone_animation")):nullptr),{TEXT("bone_animation")}};
		auto Events=Merge(Stored->TryGetField(TEXT("events")),Draft?Draft->TryGetField(TEXT("events")):nullptr);
		if (Events && Events->Type==EJson::Object) Validator.Events=Events->AsObject();
		bool Template=false;
		Request.TryGetBoolField(TEXT("template"),Template);
		return Relations::Describe(Validator,{ObjectValue(Selected),{Key[0],Key[1]}},Key,Want,Text,Template,Address(Root,Key),Out);
	}
	if (Want==TEXT("rules") && Key.Num()>=2 && Key[0]==TEXT("bone_animation") &&
		(Text==TEXT("physical_response") || Text==TEXT("physical_replay")))
	{
		auto Selection=Role(Key[1]);
		if (!Issue.Code.IsEmpty()) return false;
		auto Rule=New();
		Rule->SetObjectField(TEXT("at"),Address(Root,Key));
		Rule->SetObjectField(TEXT("physical_response"),Diagnostics::LastPhysicalResponse(
			Sequence.GetOutermost()->GetName(),Key,Request,Selection,Text==TEXT("physical_replay")));
		Out->SetObjectField(TEXT("rule"),Rule);
		return true;
	}
	const bool Analyze = Want == TEXT("rules") && Key.Num() >= 2 && Key[0] == TEXT("bone_animation") &&
	                     Text == TEXT("motion_analysis");
	if (Analyze || (Want==TEXT("rules") && Key.Num()>=4 && Key[0]==TEXT("bone_animation") &&
	                Key[Key.Num()-2]==TEXT("model") && !Request.HasField(TEXT("_sample_frame"))))
	{
		auto Selected=Role(Key[1]);
		if (!Issue.Code.IsEmpty()) return false;
		if (!Selected) return Fail(Key,TEXT("Choose an authored bone binding."));
		auto Events=Merge(Stored->TryGetField(TEXT("events")),Draft?Draft->TryGetField(TEXT("events")):nullptr);
		FSourceValidator Validator(Sequence,Issue,Bindings);
		if (Analyze)
			Validator.Authoring={Merge(Stored->TryGetField(TEXT("bone_animation")),Draft?Draft->TryGetField(TEXT("bone_animation")):nullptr),{TEXT("bone_animation")}};
		if (Events && Events->Type==EJson::Object) Validator.Events=Events->AsObject();
		auto Rule=New(); Rule->SetObjectField(TEXT("at"),Address(Root,Key));
		const FNode BindingRow{ObjectValue(Selected), {Key[0], Key[1]}};
		if (Analyze)
		{
			auto Report = New();
			if (Request.HasField(TEXT("_reference_view")))
			{
				Input::FRational At;
				FWindow Scope;
				if (!Validator.Range(BindingRow.At(TEXT("range")),nullptr,Scope)) return false;
				if (const auto Frame=Request.TryGetField(TEXT("_sample_frame")))
				{
					if (!Validator.Time({Frame,Key},At)) return false;
				}
				else At=Scope.Begin;
				if (Request.HasField(TEXT("_intent_range")) || At<Scope.Begin || At>Scope.End)
					return Fail(Key,TEXT("Select a single frame inside the binding for the weak-environment reference."));
				FJsonObject Full;
				for (const TCHAR* Name:{TEXT("bone_animation"),TEXT("physics_scene"),TEXT("events")})
					if (const auto Section=Merge(Stored->TryGetField(Name),Draft?Draft->TryGetField(Name):nullptr))
						Full.SetField(Name,Section);
				Preview::FReferenceView View{Key[1],Key.Num()>=4 && Key[2]==TEXT("bones") ? FName(*Key[3]) : NAME_None,At,*Report};
				if (!Preview::InspectReference(Sequence,Full,View,Issue)) return false;
			}
			else if (!Diagnostics::Draft(Validator, BindingRow, Key, Request, *Report)) return false;
			Rule->SetObjectField(TEXT("motion_analysis"), Report);
		}
		else if (!Validator.ModelRules(BindingRow,Key,Rule)) return false;
		Out->SetObjectField(TEXT("rule"),Rule); return true;
	}
	if (Request.HasField(TEXT("_sample_frame")))
	{
		if (Key.Num()<4 || Key[0]!=TEXT("bone_animation"))
			return Fail(Key,TEXT("Select a bone target channel, joint component, or named contact to sample."));
		auto Selected=Role(Key[1]);
		if (!Issue.Code.IsEmpty()) return false;
		if (!Selected) return Fail(Key,TEXT("Choose an authored binding with a skeletal definition and range."));
		auto Events=Merge(Stored->TryGetField(TEXT("events")),Draft?Draft->TryGetField(TEXT("events")):nullptr);
		auto Rule=New(); Rule->SetObjectField(TEXT("at"),Address(Root,Key));
		if (!SampleAt(Sequence,Bindings,Request,Key,Selected,Events && Events->Type==EJson::Object?Events->AsObject():nullptr,Draft!=nullptr,Rule,Issue)) return false;
		Out->SetObjectField(TEXT("rule"),Rule);return true;
	}
	for (auto& B : Bindings.Entries)
	{
		if (!Filter.IsEmpty() && B.Alias != Filter)
			continue;
		Bindings.Resolve(B);
		if (!B.Mesh)
		{
			if (!Filter.IsEmpty())
				return Fail(Key, TEXT("Select a binding with one actual skeletal mesh component."));
			continue;
		}
		const FPath Prefix{TEXT("bone_animation"), B.Alias};
		const auto& Ref = B.Mesh->GetRefSkeleton();
		if (Want==TEXT("rules") && Key.Num()>=2 && Key[0]==Prefix[0] &&
		    ((Key.Num()==2 && Text==TEXT("marker_groups")) || (Key.Num()==3 && Key[2]==TEXT("marker_groups"))))
		{
			auto Binding = Role(B.Alias);
			if (!Issue.Code.IsEmpty()) return false;
			auto Rule = MarkerTemplate(Binding);
			Rule->SetObjectField(TEXT("at"),Address(Root,Key));
			Rule->SetObjectField(TEXT("into"),Address(Root,{Prefix[0],B.Alias,TEXT("marker_groups")}));
			Out->SetObjectField(TEXT("rule"),Rule);
			return true;
		}
		if (Want == TEXT("rules") && Key.Num() >= 3 && Key[0]==TEXT("bone_animation") && Key[1]==B.Alias &&
			Key[2]==TEXT("output") && (Key.Num()==3 || Key[3]==TEXT("loop_delta") ||
			                           (Key.Num()==4 && Key[3]==TEXT("loop_continuity"))))
		{
			auto Rule=New(); Rule->SetObjectField(TEXT("at"),Address(Root,Key));
			Rule->SetStringField(TEXT("loop_delta"),TEXT("Optional forward transform in Sequence world space with translation_cm[3], unit rotation_xyzw[4] and positive scale[3]. Alone this measures the seam."));
			Rule->SetStringField(TEXT("loop_continuity"),TEXT("Share the seam tangent and speed of closed full-window default actions, including translating cycles. Preserve authored dwells. Other motion uses a constrained end fit. Default off. Cycle transform defaults to identity. Check the saved seam."));
			const auto D=Role(B.Alias);
			if (!Issue.Code.IsEmpty()) return false;
			if (Key.Num()==4 && Key[3]==TEXT("loop_continuity"))
			{
				auto Value=D ? AssetEdit::ReadDraftValue(D,{Key[2],Key[3]}) : nullptr;
				if (Value && Value->Type!=EJson::Boolean) return Fail(Key,TEXT("loop_continuity must be a boolean."));
				Rule->SetBoolField(TEXT("editable"),true);
				Rule->SetStringField(TEXT("type"),TEXT("boolean"));
				Rule->SetBoolField(TEXT("optional"),true);
				Rule->SetBoolField(TEXT("default"),false);
				Rule->SetBoolField(TEXT("effective"),Value && Value->AsBool());
			}
			if(D)
				if(auto X=AssetEdit::ReadDraftValue(D,FPath(Key.GetData()+2,Key.Num()-2)))Rule->SetField(TEXT("value"),X);
			Out->SetObjectField(TEXT("rule"),Rule);return true;
		}
		if (Key.Num() == 3 && Key[2] == TEXT("assistance") && Want == TEXT("rules"))
		{
			const auto Existing = Role(B.Alias);
			if (!Issue.Code.IsEmpty()) return false;
			auto Rule = New(), Example = New();
			Example->SetStringField(TEXT("mode"), TEXT("auto"));
			Rule->SetObjectField(TEXT("at"), Address(Root, Key));
			Rule->SetBoolField(TEXT("optional"), true);
			Rule->SetBoolField(TEXT("editable"), true);
			Rule->SetStringField(TEXT("default"), TEXT("off"));
			Rule->SetObjectField(TEXT("template"), Example);
			Rule->SetStringField(TEXT("meaning"), TEXT("auto permits bounded help on this participant during physical playback. off withdraws it without resetting motion. This field never selects physics or changes avoidance."));
			Rule->SetStringField(TEXT("spans"), TEXT("Optional named {range:[begin,end],mode:auto|off} overrides. Half-open display frames; final sample uses the left limit."));
			if (Existing)
			{
				FSourceValidator V(Sequence,Issue,Bindings);
				auto Events=Merge(Stored->TryGetField(TEXT("events")),Draft?Draft->TryGetField(TEXT("events")):nullptr);
				if (Events && Events->Type==EJson::Object) V.Events=Events->AsObject();
				const FNode Binding{ObjectValue(Existing),{Key[0],Key[1]}};
				FWindow Window;
				Input::FAssistance Policy;
				if (!V.Range(Binding.At(TEXT("range")), nullptr, Window) ||
				    !V.Assistance(Binding.At(Key[2]), Window, Policy)) return false;
				Rule->SetBoolField(TEXT("requested"), Policy.Requested());
				Rule->SetNumberField(TEXT("merged_spans"), Policy.Spans.Num());
				if (const auto PolicyField = Existing->TryGetField(Key[2])) Rule->SetField(TEXT("value"), PolicyField);
			}
			Out->SetObjectField(TEXT("rule"), Rule);
			return true;
		}
		if (Key.Num() == 3 && Key[2] == TEXT("auto_avoidance") && Want == TEXT("rules"))
		{
			const auto Existing = Role(B.Alias);
			if (!Issue.Code.IsEmpty()) return false;
			const auto Value = Existing ? Existing->TryGetField(Key[2]) : nullptr;
			bool Enabled;
			if (!ReadAutoAvoidance(Value, Enabled)) return Fail(Key, TEXT("auto_avoidance must be a boolean."));
			auto Rule = New();
			Rule->SetObjectField(TEXT("at"), Address(Root, Key));
			Rule->SetBoolField(TEXT("editable"), true);
			Rule->SetStringField(TEXT("type"), TEXT("boolean"));
			Rule->SetBoolField(TEXT("optional"), true);
			Rule->SetBoolField(TEXT("default"), DefaultAutoAvoidance);
			Rule->SetStringField(TEXT("meaning"), TEXT("Defaults to false. Use surface_intersections on saved animation for detection only. True opts into legacy physical avoidance."));
			Rule->SetBoolField(TEXT("effective"), Enabled);
			if (Value) Rule->SetField(TEXT("value"), Value);
			Out->SetObjectField(TEXT("rule"), Rule);
			return true;
		}
		if (Key.Num() == 3 && Key[2] == TEXT("auto_contact_gap_cm") && Want == TEXT("rules"))
		{
			const auto Existing = Role(B.Alias);
			if (!Issue.Code.IsEmpty()) return false;
			const auto Value = Existing ? Existing->TryGetField(Key[2]) : nullptr;
			TOptional<double> GapCm;
			if (!ReadAutoContactGap(Value, GapCm))
				return Fail(Key, TEXT("Supply a finite nonnegative contact gap in centimeters."));
			bool Enabled;
			if (!ReadAutoAvoidance(Existing ? Existing->TryGetField(TEXT("auto_avoidance")) : nullptr, Enabled))
				return Fail(Key, TEXT("auto_avoidance must be a boolean."));
			auto Rule = New();
			Rule->SetObjectField(TEXT("at"), Address(Root, Key));
			Rule->SetBoolField(TEXT("editable"), true);
			Rule->SetStringField(TEXT("type"), TEXT("number"));
			Rule->SetNumberField(TEXT("min"), 0.);
			Rule->SetStringField(TEXT("unit"), TEXT("cm"));
			Rule->SetBoolField(TEXT("optional"), true);
			Rule->SetBoolField(TEXT("active"), Enabled && GapCm.IsSet());
			Rule->SetStringField(TEXT("meaning"), TEXT("Desired surface gap while inward drive persists. Zero requests touch. Omission retains observed-gap behavior."));
			if (Value) Rule->SetField(TEXT("value"), Value);
			Out->SetObjectField(TEXT("rule"), Rule);
			return true;
		}
		if (Key.Num() == 2 && Want == TEXT("rules"))
		{
			auto R = New();
			R->SetObjectField(TEXT("at"), Address(Root, Prefix));
			R->SetStringField(TEXT("binding"), B.Alias);
			R->SetStringField(TEXT("mesh"), B.Mesh->GetPathName());
			R->SetObjectField(TEXT("assistance"), Address(Root, {Prefix[0], B.Alias, TEXT("assistance")}));
			R->SetObjectField(TEXT("auto_avoidance"), Address(Root, {Prefix[0], B.Alias, TEXT("auto_avoidance")}));
			R->SetObjectField(TEXT("auto_contact_gap_cm"), Address(Root, {Prefix[0], B.Alias, TEXT("auto_contact_gap_cm")}));
			R->SetObjectField(TEXT("marker_groups"), Address(Root, {Prefix[0], B.Alias, TEXT("marker_groups")}));
			R->SetObjectField(TEXT("physics_scene"), Address(Root, {TEXT("physics_scene")}));
			R->SetStringField(TEXT("drive"), TEXT("Use per-bone action curves, follow spans, joint limits and explicit locks. Ordinary targets use formula playback. Use surface_intersections on the saved sequence for independent collision diagnostics."));
			R->SetStringField(TEXT("inspect"), TEXT("Read motion_solver on the result. Explicit physics_scene, effort, drive groups, physical-only intent or auto_avoidance=true opt into archived physics for the batch. Surface relations have a separate path."));
			R->SetStringField(TEXT("analyze"), TEXT("rules + text=motion_analysis on this binding or a selected bone"));
			R->SetStringField(TEXT("bone_templates"), TEXT("rules on bones/<name> with text=target (select.channel=transform for a rigid path), direction|distance|axis_range|camera_projection|patch|grasp|touch|slide|roll|avoid|release"));
			if (auto Existing = Role(B.Alias))
				R->SetObjectField(TEXT("value"), Existing);
			else if (!Issue.Code.IsEmpty())
				return false;
			else
			{
				auto Entry = New();
				Entry->SetObjectField(B.Alias, TemplateFor(B));
				R->SetObjectField(TEXT("entry"), Entry);
				R->SetObjectField(TEXT("into"), Address(Root, {Prefix[0]}));
			}
			Out->SetObjectField(TEXT("rule"), R);
			return true;
		}
		if (Want == TEXT("addable") && Key.Num() < 3)
		{
			if (!SearchText.Matches(B.Alias))
				continue;
			if (!Stored && !ReadShared(Sequence, Stored, Issue))
				return false;
			auto Saved = ObjectAt(Stored.Get(), TEXT("bone_animation"));
			auto Edited = ObjectAt(Draft, TEXT("bone_animation"));
			auto Existing = ObjectAt(Edited.Get(), B.Alias);
			bool IsDeleted = false;
			if (Existing ? !(Existing->Values.Num() == 1 && Existing->TryGetBoolField(TEXT("$delete"), IsDeleted) && IsDeleted)
			             : Saved && Saved->HasField(B.Alias))
				continue;
			auto R = New(), Entry = New();
			R->SetStringField(TEXT("_kind"), TEXT("bone"));
			R->SetStringField(TEXT("name"), B.Alias);
			bool Template = false;
			Request.TryGetBoolField(TEXT("template"), Template);
			if (Template)
			{
				Entry->SetObjectField(B.Alias, TemplateFor(B));
				R->SetObjectField(TEXT("into"), Address(Root, {TEXT("bone_animation")}));
				R->SetObjectField(TEXT("entry"), Entry);
			}
			Items.Add(ObjectValue(R));
			continue;
		}
		if (Key.Num() >= 3 && Key[2] != TEXT("bones"))
		{
			auto Doc = Role(B.Alias);
			if (!Issue.Code.IsEmpty())
				return false;
			if (!Doc)
				return Fail(Key, TEXT("This authoring binding has no stored entry."));
			if (Key.Num()==3 && Key[2]==TEXT("targets"))
			{
				if (Want==TEXT("rules") && Text==TEXT("intent"))
				{
					auto R=IntentRules();
					R->SetObjectField(TEXT("at"),Address(Root,Key));
					Out->SetObjectField(TEXT("rule"),R);
					return true;
				}
				if (Want==TEXT("addable"))
				{
					FSourceValidator Validator(Sequence,Issue,Bindings);
					const FNode Row{ObjectValue(Doc),Prefix};
					const auto Targets=ObjectAt(Doc.Get(),TEXT("targets"));
					const auto Range=Doc->TryGetField(TEXT("range"));
					bool Template=false;
					Request.TryGetBoolField(TEXT("template"),Template);
					const auto Into=Address(Root,Key);
					auto Add=[&](const FString& Selector,const FString& Name,const FString& Axis,const TCHAR* Unit,const FObject& Members)
					{
						const auto Base=Selector+TEXT("_")+Name+(Axis.IsEmpty()?FString():TEXT("_")+Axis);
						auto Target=Base;
						for (int N=2;Targets && Targets->HasField(Target);++N) Target=Base+TEXT("_")+FString::FromInt(N);
						auto Item=New();
						Item->SetStringField(TEXT("_kind"),TEXT("bone"));
						Item->SetStringField(TEXT("name"),Target);
						Item->SetStringField(TEXT("unit"),Unit);
						if (Members) Item->SetObjectField(TEXT("resolved"),Members);
						if (Template && Range && Range->Type==EJson::Array && Range->AsArray().Num()==2)
						{
							auto Entry=New();
							Entry->SetObjectField(Target,IntentTemplate(Selector,Name,Axis,Range));
							Item->SetObjectField(TEXT("into"),Into);
							Item->SetObjectField(TEXT("entry"),Entry);
						}
						else if (Template) Item->SetStringField(TEXT("hint"),TEXT("Set the binding range to generate timed keys."));
						Items.Add(ObjectValue(Item));
					};
					if (!Validator.IntentOptions(Row,Text,Add)) return false;
					break;
				}
			}
			FPath Relative(Key.GetData() + 2, Key.Num() - 2);
			auto V = AssetEdit::ReadDraftValue(Doc, Relative);
			const bool TimingKey = Key.Num() >= 10 && Key[2] == TEXT("targets") && Key[5] == TEXT("active") &&
			                       Key[7] == TEXT("actions") && Key[9] == TEXT("timing");
			if (TimingKey && Want == TEXT("rules") &&
			    (Key.Num() == 10 || (Key[10] == TEXT("limits") && Key.Num() <= 12)))
			{
				FPath ActionPath(Relative.GetData(), 7);
				if (AssetEdit::ReadDraftValue(Doc, ActionPath))
				{
					auto Rule = New();
					Rule->SetObjectField(TEXT("at"), Address(Root, Key));
					Rule->SetBoolField(TEXT("editable"), true);
					if (V)
						Rule->SetField(TEXT("value"), V);
					auto Fields = New();
					for (int K = 0; K < int(Motion::ELimit::Count); ++K)
					{
						const auto LimitField = Motion::ELimit(K);
						const FString Name = Motion::LimitName(LimitField);
						const bool Rigid = Key[4] == TEXT("transform");
						if (Rigid && Name == TEXT("normal_accel_max")) continue;
						if (Key.Num() == 12 && Name != Key.Last())
							continue;
						auto S = New();
						S->SetStringField(TEXT("type"), TEXT("positive finite number"));
						S->SetStringField(TEXT("unit"), Motion::LimitUnit(Rigid ? TEXT("position") : Key[4], LimitField));
						S->SetBoolField(TEXT("optional"), true);
						Fields->SetObjectField(Name, S);
					}
					if (!Fields->Values.IsEmpty())
					{
						Rule->SetObjectField(TEXT("limits"), Fields);
						Out->SetObjectField(TEXT("rule"), Rule);
						return true;
					}
				}
			}
			if (!V)
				return Fail(Key, TEXT("The selected authoring field is absent."));
			auto Rule = New();
			Rule->SetObjectField(TEXT("at"), Address(Root, Key));
			Rule->SetField(TEXT("value"), V);
			Rule->SetBoolField(TEXT("editable"), true);
			if (Key.Num() >= 4 && Key[2] == TEXT("targets"))
			{
				auto T = ObjectAt(ObjectAt(Doc.Get(), TEXT("targets")).Get(), Key[3]);
				FString Bone;
				if (T && T->TryGetStringField(TEXT("bone"), Bone))
				{
					const FPath BoneAt{Prefix[0], Prefix[1], TEXT("bones"), Bone};
					if (Want == TEXT("relations"))
					{
						Emit(BoneAt, B, TEXT("uses"));
						break;
					}
					Rule->SetObjectField(TEXT("bone_at"), Address(Root, BoneAt));
				}
				if (Key.Num() >= 5)
				{
					const FString& Channel = Key[4];
					FString Mode;
					if (auto C = ObjectAt(T.Get(), Channel)) C->TryGetStringField(TEXT("mode"), Mode);
					if (Channel == TEXT("transform"))
					{
						Rule->SetStringField(TEXT("unit"), TEXT("translation_cm + unit rotation_xyzw in the reference frame"));
						Rule->SetStringField(TEXT("hint"), TEXT("Set target.frame once in bone space. Supply a pose at each key. Omit at for free passage. Both components share one speed law; radius_cm converts radians to cm. Use carry or stop."));
					}
					else if (Channel == TEXT("position") || Channel == TEXT("orientation") || Channel == TEXT("scale"))
						Rule->SetStringField(TEXT("unit"), Channel == TEXT("position") ? RelationUnit(Mode)
						                                   : Channel == TEXT("scale")  ? TEXT("ratio")
						                                                               : TEXT("unit quaternion xyzw"));
				}
			}
			if (Want == TEXT("rules"))
			{
				Out->SetObjectField(TEXT("rule"), Rule);
				return true;
			}
			if (Want == TEXT("existing"))
				Emit(Key, B);
			continue;
		}
		const bool Exact = Key.Num() >= 4;
		const int32 Start = Exact ? Ref.FindRawBoneIndex(FName(*Key[3])) : 0;
		if (Start == INDEX_NONE)
			return Fail(Key, TEXT("The selected bone is absent from the actual bound mesh."));
		const int32 Stop = Exact ? Start + 1 : Ref.GetRawBoneNum();
		for (int32 I = Start; I < Stop; ++I)
		{
			const FString Name = Ref.GetRawRefBoneInfo()[I].Name.ToString();
			if (!Exact && !SearchText.Matches(Name))
				continue;
			const FPath BoneAt{Prefix[0], Prefix[1], TEXT("bones"), Name};
			const int32 Parent = Ref.GetRawParentIndex(I);
			if (!Exact || (Want == TEXT("existing") && Key.Num() == 4))
			{
				auto R = Emit(BoneAt, B);
				if (Parent != INDEX_NONE)
					R->SetStringField(TEXT("parent"), Ref.GetRawRefBoneInfo()[Parent].Name.ToString());
				continue;
			}
			auto D = Role(B.Alias);
			if (!Issue.Code.IsEmpty())
				return false;
			if (Want == TEXT("relations"))
			{
				if (Parent != INDEX_NONE)
					Emit({Prefix[0], Prefix[1], TEXT("bones"), Ref.GetRawRefBoneInfo()[Parent].Name.ToString()}, B,
					     TEXT("parent"));
				for (int32 J = I + 1; J < Ref.GetRawBoneNum(); ++J)
					if (Ref.GetRawParentIndex(J) == I)
						Emit({Prefix[0], Prefix[1], TEXT("bones"), Ref.GetRawRefBoneInfo()[J].Name.ToString()}, B,
						     TEXT("child"));
				if (auto Ts = ObjectAt(D.Get(), TEXT("targets")))
					for (const auto& Pair : Ts->Values)
					{
						FString Native;
						if (Pair.Value->Type == EJson::Object &&
						    Pair.Value->AsObject()->TryGetStringField(TEXT("bone"), Native) && Native == Name)
							Emit({Prefix[0], Prefix[1], TEXT("targets"), UaiJson::Name(Pair.Key)}, B, TEXT("used_by"));
					}
			}
			auto Rule = New();
			Rule->SetObjectField(TEXT("at"), Address(Root, Key));
			Rule->SetStringField(TEXT("bone"), Name);
			Rule->SetStringField(TEXT("binding"), B.Alias);
			if (B.Component)
				Rule->SetStringField(TEXT("component"), B.Component->GetPathName());
			FString DefPath;
			if (D && D->TryGetStringField(TEXT("skeleton_definition"), DefPath))
			{
				auto* Def = LoadObject<UUeAgentSkeletonDefinition>(nullptr, *DefPath);
				if (!Def)
					return Fail({Prefix[0], Prefix[1], TEXT("skeleton_definition")},
					            TEXT("The definition cannot be loaded."));
				const FName BoneName(*Name);
				FCompiledSkeletonDefinition C;
				if (!FCompiledSkeletonDefinition::Compile(*Def, B.Mesh, MakeArrayView(&BoneName, 1), C, Issue))
					return false;
				auto Fields = New();
				const auto& Frame = C.Bones.Last().Frame;
				auto Rows = ObjectAt(Def->ReadOverrides().Get(), TEXT("bones")), Row = ObjectAt(Rows.Get(), Name),
				     Derived = ObjectAt(Row.Get(), TEXT("derived"));
				for (int32 V = 0; V < int(EJointComponent::Count); ++V)
				{
					const auto Comp = EJointComponent(V);
					const FString ComponentKey = ComponentName(Comp).ToString();
					if (!Frame.IsOpen(Comp) || (Derived && Derived->HasField(ComponentKey)))
						continue;
					Fields->SetStringField(ComponentKey, ComponentUnit(Comp));
					if (Want == TEXT("relations") && Key.Num() == 4)
						Emit(Next(BoneAt, ComponentKey), B, TEXT("component"));
				}
				Rule->SetObjectField(TEXT("components"), Fields);
				if (Key.Num() >= 5)
				{
					FString Unit;
					if (!Fields->TryGetStringField(Key[4], Unit))
						return Fail(Key, TEXT("This bone component is unavailable."));
					Rule->SetStringField(TEXT("unit"), Unit);
				}
				auto DefAt = Address(Def->GetPackage()->GetName(), {TEXT("bones"), Name});
				DefAt->SetStringField(TEXT("file"), TEXT("skeleton-definition.hjson"));
				Rule->SetObjectField(TEXT("definition_at"), DefAt);
				if (Want == TEXT("relations"))
				{
					auto R = Emit(BoneAt, B, TEXT("uses"));
					R->SetObjectField(TEXT("at"), DefAt);
				}
			}
			else if (Key.Num() >= 5)
				return Fail(Key, TEXT("Select a skeleton definition to locate a component."));
			if (Want == TEXT("relations"))
				continue;
			if (D && Key.Num() > 4)
			{
				FPath Relative(Key.GetData() + 2, Key.Num() - 2);
				const auto Value = AssetEdit::ReadDraftValue(D, Relative);
				const bool ResponseField = Want == TEXT("rules") && (Key.Num() == 8 || Key.Num() == 9) &&
				                           Key[5] == TEXT("follow") && Key[7] == TEXT("response") &&
				                           AssetEdit::ReadDraftValue(D, FPath(Relative.GetData(), 5));
				if (ResponseField)
				{
					auto Options = New();
					for (const TCHAR *Member : {TEXT("settle_seconds"), TEXT("period_seconds"), TEXT("peak_ratio")})
					{
						if (Key.Num() == 9 && Key.Last() != Member)
							continue;
						auto Schema = New();
						const bool Ratio = FCString::Strcmp(Member, TEXT("peak_ratio")) == 0;
						Schema->SetStringField(TEXT("unit"), Ratio ? TEXT("ratio") : TEXT("s"));
						Schema->SetStringField(TEXT("type"), Ratio ? TEXT("number strictly between zero and one")
						                                           : TEXT("positive finite number"));
						Options->SetObjectField(Member, Schema);
					}
					if (Options->Values.IsEmpty())
						return Fail(Key, TEXT("Unknown follow response field."));
					Rule->SetObjectField(TEXT("response_fields"), Options);
					Rule->SetStringField(TEXT("choice"),
					                     TEXT("settle_seconds alone or period_seconds and peak_ratio together"));
					Rule->SetBoolField(TEXT("optional"), true);
				}
				if (Value)
					Rule->SetField(TEXT("value"), Value);
				else if (Key.Num() > 5 && !ResponseField)
					return Fail(Key, TEXT("The selected component field is absent."));
			}
			if (Want == TEXT("existing"))
			{
				Emit(Key, B);
				continue;
			}
			const bool Relation = Key.Num() == 4 && IsRelation(Text);
			const bool Surface = Key.Num() == 4 && (IsSurface(Text) || Text == TEXT("grasp"));
			if ((Want == TEXT("rules") && (Text == TEXT("target") || Relation || Surface)) || Want == TEXT("addable"))
			{
				FString Channel = TEXT("orientation");
				if (auto Select = ObjectAt(&Request, TEXT("select")))
					Select->TryGetStringField(TEXT("channel"), Channel);
				if (Relation) Channel = TEXT("position");
				if (Channel != TEXT("orientation") && Channel != TEXT("position") && Channel != TEXT("transform") && Channel != TEXT("scale"))
					return Fail(Key, TEXT("Choose transform, position, orientation or scale."));
				const FString Group = Surface ? TEXT("contacts") : TEXT("targets");
				const FString Base = Relation || Surface ? Name + TEXT("_") + Text : Name;
				FString Target = Base;
				auto Targets = ObjectAt(D.Get(), Group);
				for (int32 J = 2; Targets && Targets->HasField(Target); ++J)
					Target = FString::Printf(TEXT("%s_%d"), *Base, J);
				const FTransform Pose = RefPose(B, I);
				auto Entry = New();
				if (Surface)
				{
					auto Range = D ? D->TryGetField(TEXT("range")) : nullptr;
					if (!Range) Range = TemplateFor(B)->TryGetField(TEXT("range"));
					if (!Range) return Fail(Key, TEXT("Select the binding range for the contact."));
					TArray<FValue> Others;
					FString RigidAlias;
					if (Text == TEXT("grasp"))
					{
						for (const auto& Other : Bindings.Entries)
							if (Other.Alias != B.Alias) Others.Add(Str(Other.Alias));
						if (Others.Num() == 1) RigidAlias = Others[0]->AsString();
						Rule->SetArrayField(TEXT("other_bindings"), Others);
					}
					Entry->SetObjectField(Target, ContactEntry(Name, Text, Pose.GetTranslation(), Range, RigidAlias));
					if (Text == TEXT("grasp"))
					{
						Rule->SetStringField(TEXT("key_source"), TEXT("Select a moving or fixed reference, then author the approach and closure. A formula target follows the reference without moving the prop. Inspect actual surface coverage."));
						Rule->SetStringField(TEXT("hint"), TEXT("Add a pair per contacting region using from_surface_bone. Omit from_cm for the whole owned skin region. grasp requests reduced slip, fit permits sliding, outside pushes out only. Check relative slip on the saved tracks. guard_cm protects the rest of this branch. Tune gap in cm, strength, grip, fade_in_s and fade_out_s. review_mesh reads native playback. Soft contacts."));
					}
					else Rule->SetStringField(TEXT("key_source"), TEXT("Reference point only. Set the two surface frames, normal and time range from the actual geometry."));
					if (Text == TEXT("patch"))
						Rule->SetStringField(TEXT("hint"), TEXT("stick: paired from_cm/target_cm in local frames; slide/avoid: add target direction. Use from_lod/target_lod to project to skin or a rigid mesh, *_surface_bone to select regions. On a rigid target use grasp/fit/outside without target_cm or direction. Omit from_cm for the whole owned skin region. See rules text=grasp. support_cm around from_cm on non-stick supports. gap, clearance_cm, guard_cm in cm. Weight per pair, strength/grip/fade_in_s/fade_out_s per group. review_mesh with both LODs checks the full pair. No lock."));
			else if (Text == TEXT("release"))
						Rule->SetStringField(TEXT("hint"), TEXT("End the closing request or explicit lock. Give the released parts and prop their outgoing motion in the same time base. Optional release_velocity (cm/s) requests relative speed at the start of release."));
					else if (Text == TEXT("roll"))
						Rule->SetStringField(TEXT("hint"), TEXT("Use the centre for radius_cm > 0. Optional angular_velocity in deg/s. Tangential slip defaults to zero."));
					else if (Text == TEXT("slide"))
						Rule->SetStringField(TEXT("hint"), TEXT("Target-local velocity (cm/s), zero for no slip. Use direction for a plane or target_radius_cm with target at the sphere centre. strength and grip scale soft tracking and tangential tracking respectively. fade_in_s and fade_out_s ramp both."));
					else if (Text == TEXT("avoid"))
						Rule->SetStringField(TEXT("hint"), TEXT("Only points below gap along the target normal are driven. Optional target_radius_cm measures clearance from a sphere around target."));
				}
				else
				{
					Entry->SetObjectField(Target, TargetEntry(Name, Pose, Channel, Relation ? Text : FString()));
					Rule->SetStringField(TEXT("key_source"), Text == TEXT("camera_projection")
					    ? TEXT("Illustrative centred camera. Replace extrinsics, lens and aspect with the reference shot.")
					    : TEXT("mesh reference pose in component space"));
					if (Relation) Rule->SetStringField(TEXT("unit"), RelationUnit(Text));
					if (Channel == TEXT("transform") && !Surface)
						Rule->SetStringField(TEXT("hint"), TEXT("Values describe the control frame in reference space. If you set a bone-local frame, compose it with the bone pose before authoring keys."));
					if (Text == TEXT("axis_range"))
						Rule->SetStringField(TEXT("hint"), TEXT("Set min and/or max for a free interval. Omit both to drive the scalar in value[0]."));
					else if (Text == TEXT("distance"))
						Rule->SetStringField(TEXT("hint"), TEXT("Set reference to the other marker. value[0] is the distance in cm."));
					else if (Text == TEXT("direction"))
						Rule->SetStringField(TEXT("hint"), TEXT("direction_axis is local to the anchor. Keys carry directions in the reference frame. Roll stays free."));
					else if (Text == TEXT("camera_projection"))
						Rule->SetStringField(TEXT("hint"), TEXT("Use [x,y,0] from the top left. Split by shot and visibility. Set occluded or missing for unavailable observations."));
				}
				Rule->SetObjectField(TEXT("into"), Address(Root, {Prefix[0], Prefix[1], Group}));
				Rule->SetObjectField(TEXT("entry"), Entry);
			}
			if (Want == TEXT("addable"))
			{
				Rule->SetStringField(TEXT("_kind"), TEXT("bone"));
				Items.Add(ObjectValue(Rule));
			}
			else
			{
				Out->SetObjectField(TEXT("rule"), Rule);
				return true;
			}
		}
	}
	Out->SetArrayField(TEXT("items"), MoveTemp(Items));
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Source
