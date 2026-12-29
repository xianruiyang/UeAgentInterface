#include "Domains/Animation/BoneAuthoring/Definition/UeAgentJointFieldQuery.h"
#include "UeAgentAssetSearchText.h"
#include "UeAgentJsonFields.h"

#include "Animation/Skeleton.h"
#include "Components/SkeletalMeshComponent.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentCompiledSkeletonDefinition.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalDefinition.h"
#include "UeAgentPhysicalBody.h"
#include "UeAgentPhysicalProjection.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentRelationBundle.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationSource.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "ReferenceSkeleton.h"
#include "UeAgentAssetEdit.h"

namespace UE::UAI::BoneAuthoring
{
namespace
{
using FObject = TSharedPtr<FJsonObject>;
using FValue = TSharedPtr<FJsonValue>;

FObject Child(const FJsonObject& Object, const FString& Key)
{
	const FObject* Value = nullptr;
	return Object.TryGetObjectField(Key, Value) ? *Value : nullptr;
}

// Static eligibility is a read-only estimate, separate from the actor's
// current support and any load it may encounter at run time.
void DescribeLoadCase(const FCompiledSkeletonDefinition& Tree,const Dynamics::FDefinition& Def,
	const Dynamics::FStaticSample& Sample,FJsonObject& Out)
{
	TArray<Dynamics::FStaticAxis> Load;
	Dynamics::SampleStaticLoad(Tree,Def,Sample,Load);
	TArray<double> Error,Measure,Effort;
	for (int I=0;I<Load.Num();++I)
	{
		const auto& L=Load[I];
		double Scale=L.Bound;
		for (int K:Def.DrivesByCoordinate[I])
		{
			const auto& M=Def.Actuators[K];
			for (auto G:M.Gears) if (G.Coordinate==I)
				Scale=FMath::Max(Scale,FMath::Abs(G.Ratio)*M.Profile.Usage*FMath::Max(M.Profile.Positive,M.Profile.Negative));
		}
		Measure.Add(Scale>0.?1./Scale:0.);
		Error.Add(L.Required);
	}
	Effort.Init(0.,Def.Actuators.Num());
	double LargestUpdate=0.;
	// Sparse bounded least squares. Normalise every row in its own units.
	// The projected residual is published even for a rank-deficient drive.
	for (int Pass=0;Pass<256;++Pass)
	{
		LargestUpdate=0.;
		for (int K=0;K<Effort.Num();++K)
		{
			const auto& M=Def.Actuators[K];
			double D=0.,R=0.;
			for (const auto& G:M.Gears)
			{
				const double A=G.Ratio*Measure[G.Coordinate];
				D+=A*A;
				R+=A*Error[G.Coordinate]*Measure[G.Coordinate];
			}
			if (!(D>0.)) continue;
			const double New=FMath::Clamp(Effort[K]+R/D,-M.Profile.Negative*M.Profile.Usage,M.Profile.Positive*M.Profile.Usage);
			const double Delta=New-Effort[K];
			LargestUpdate=FMath::Max(LargestUpdate,FMath::Abs(Delta)*FMath::Sqrt(D));
			for (const auto& G:M.Gears) Error[G.Coordinate]-=G.Ratio*Delta;
			Effort[K]=New;
		}
		if (LargestUpdate<=1.e-11) break;
	}
	auto Motors=MakeShared<FJsonObject>(),Axes=MakeShared<FJsonObject>();
	for (int K=0;K<Effort.Num();++K)
		Motors->SetNumberField(Def.Actuators[K].Id,Effort[K]);
	for (int I=0;I<Load.Num();++I)
	{
		auto Row=MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("units"),Def.Coordinates[I].IsLinear()?TEXT("N"):TEXT("N m"));
		Row->SetNumberField(TEXT("static"),Load[I].Required);
		Row->SetNumberField(TEXT("bound"),Load[I].Bound);
		Row->SetNumberField(TEXT("inertia_si"),Load[I].Inertia);
		Row->SetNumberField(TEXT("unallocated"),Error[I]);
		Axes->SetObjectField(Def.Coordinates[I].Id,Row);
	}
	Out.SetStringField(TEXT("scope"),TEXT("explicit bodies and drives, 1g, excludes contacts and passive effort"));
	Out.SetNumberField(TEXT("max_normalized_update"),LargestUpdate);
	Out.SetObjectField(TEXT("static_efforts"),Motors);
	Out.SetObjectField(TEXT("axes"),Axes);
}

FValue Merge(const FValue& Base, const FValue& Draft)
{
	if (!Draft) return Base;
	if (Draft->Type != EJson::Object) return Draft;
	const auto Local = Draft->AsObject();
	bool Remove = false;
	if (Local->Values.Num() == 1 && Local->TryGetBoolField(TEXT("$delete"), Remove) && Remove) return nullptr;
	auto Result = Base && Base->Type == EJson::Object ? MakeShared<FJsonObject>(*Base->AsObject()) : MakeShared<FJsonObject>();
	for (const auto& Pair : Local->Values)
	{
		auto Value = Merge(Result->TryGetField(Pair.Key), Pair.Value);
		if (Value) Result->SetField(Pair.Key, Value);
		else Result->RemoveField(Pair.Key);
	}
	return MakeShared<FJsonValueObject>(Result);
}

}

FObject SelectDraftJointFields(const USkeleton& Skeleton, FName Name, const FJsonObject& Overrides, const FJsonObject& Draft)
{
	auto Fields = MakeShared<FJsonObject>();
	if (auto Pose = Merge(Overrides.TryGetField(TEXT("reference_pose")), Draft.TryGetField(TEXT("reference_pose"))))
		Fields->SetField(TEXT("reference_pose"), Pose);
	auto Rows = MakeShared<FJsonObject>();
	const auto Saved = Child(Overrides, TEXT("bones")), Local = Child(Draft, TEXT("bones"));
	const auto& Ref = Skeleton.GetReferenceSkeleton();
	for (int32 I = Ref.FindRawBoneIndex(Name); I != INDEX_NONE; I = Ref.GetRawParentIndex(I))
	{
		const FString Bone = Ref.GetRawRefBoneInfo()[I].Name.ToString();
		if (auto Row = Merge(Saved ? Saved->TryGetField(Bone) : nullptr, Local ? Local->TryGetField(Bone) : nullptr))
			Rows->SetField(Bone, Row);
	}
	Fields->SetObjectField(TEXT("bones"), Rows);
	return Fields;
}

namespace
{
TArray<FValue> Numbers(std::initializer_list<double> Values)
{
	TArray<FValue> Result;
	Result.Reserve(Values.size());
	for (double V : Values) Result.Add(MakeShared<FJsonValueNumber>(V));
	return Result;
}
TArray<FValue> XYZ(const FVector& V) { return Numbers({V.X, V.Y, V.Z}); }
TArray<FValue> XYZW(const FQuat& Q) { return Numbers({Q.X, Q.Y, Q.Z, Q.W}); }
FObject Srt(const FTransform& T)
{
	auto Out = MakeShared<FJsonObject>();
	Out->SetArrayField(TEXT("translation_cm"), XYZ(T.GetTranslation()));
	Out->SetArrayField(TEXT("rotation_xyzw"), XYZW(T.GetRotation()));
	Out->SetArrayField(TEXT("scale"), XYZ(T.GetScale3D()));
	return Out;
}

void DescribeCoordinates(const FJointFrame& Frame, const FJointCoordinates& C, FJsonObject& Values)
{
	for (int32 I = 0; I < int(EJointComponent::Count); ++I)
	{
		const auto Component = EJointComponent(I);
		if (!Frame.IsOpen(Component)) continue;
		const FString Name = ComponentName(Component).ToString();
		if (Component == EJointComponent::Orientation) Values.SetArrayField(Name, XYZW(C.Orientation));
		else if (Component >= EJointComponent::ScaleX) Values.SetNumberField(Name, C.Scale[I-int(EJointComponent::ScaleX)]);
		else if (Component >= EJointComponent::SlideX) Values.SetNumberField(Name, C.Slide[I-int(EJointComponent::SlideX)]);
		else
		{
			const int First = Component >= EJointComponent::RotX ? int(EJointComponent::RotX) :
				Component >= EJointComponent::Twist ? int(EJointComponent::Twist) : int(EJointComponent::Angle);
			Values.SetNumberField(Name, C.Rotation[I - First]);
		}
	}
}
}

bool DescribePhysicalFields(USkeleton& Skeleton,USkeletalMesh* Mesh,const FJsonObject& Saved,
	const FJsonObject* Draft,const TArray<FString>& Key,const FString& Want,const FString& Text,
	const FString& Root,const FString& File,TSharedPtr<FJsonObject>& Out,AssetEdit::FIssue& Issue)
{
	FJsonObject Fields=Saved;
	if (Draft) for (const TCHAR* Name:{TEXT("bones"),TEXT("reference_pose"),TEXT("physics"),TEXT("couplings")})
	{
		if (auto Value=Merge(Saved.TryGetField(Name),Draft->TryGetField(Name))) Fields.SetField(Name,Value);
		else Fields.RemoveField(Name);
	}
	const auto Block=Child(Fields,TEXT("physics"));
	auto Address=[&](const FString& Kind,const FString& Id)
	{
		auto At=MakeShared<FJsonObject>();
		At->SetStringField(TEXT("root"),Root);
		At->SetStringField(TEXT("file"),File);
		TArray<FValue> K{MakeShared<FJsonValueString>(TEXT("physics")),MakeShared<FJsonValueString>(Kind)};
		if (!Id.IsEmpty()) K.Add(MakeShared<FJsonValueString>(Id));
		At->SetArrayField(TEXT("key"),MoveTemp(K));return At;
	};
	Out=MakeShared<FJsonObject>();
	const FString Group=Key.Num()>=2?Key[1]:FString(), Selected=Key.Num()>=3?Key[2]:FString();
	auto Rule=MakeShared<FJsonObject>();
	TArray<FValue> Items;
	// Enumerate the actual definition, including omissions. The binding may
	// additionally prescribe native tracks or explicitly request inference.
	const bool Joints=Group==TEXT("joints");
	const bool Inventory=Joints && (Text==TEXT("participation") || Text.StartsWith(TEXT("participation:")));
	const bool Candidate=Joints && Want==TEXT("addable");
	const bool Missing=Joints && !Selected.IsEmpty() && (!Block || !Child(*Block,TEXT("joints")) ||
		!Child(*Block,TEXT("joints"))->HasField(Selected));
	if ((Inventory || Candidate || Missing) && Block)
	{
		FCompiledSkeletonDefinition Compiled;
		FConstraintProgram Program;
		if (!FCompiledSkeletonDefinition::Compile(Skeleton,Mesh,Mesh,Fields,{},Compiled,Issue) ||
			!FConstraintProgram::Compile(MoveTemp(Compiled),Fields,{},{},Program,Issue)) return false;
		const auto& T=Program.Skeleton;
		if (T.Physical)
		{
			const auto& Phys=*T.Physical;
			const FString Filter=Inventory?Text.Mid(14):Text;
			const UE::UAI::FAssetSearchText FilterText(Filter);
			TArray<FValue> Table;
			TArray<double> Subtree;
			Subtree.Init(0.,T.Bones.Num());
			for (const auto& Body:Phys.Bodies) Subtree[Body.Bone]+=Body.Mass;
			for (int I=T.Bones.Num()-1;I>=0;--I) if (T.Bones[I].Parent>=0) Subtree[T.Bones[I].Parent]+=Subtree[I];
			int32 Count=0,Driven=0,Unresolved=0,Passive=0;
			for (int I=0;I<T.Bones.Num();++I)
			{
				const auto& F=T.Bones[I].Frame;
				const FString Name=F.Name.ToString();
				const int Shift=int(EJointComponent::SlideX);
				for (int K=0;K<int(EJointComponent::ScaleX);++K)
				{
					const auto KeyAxis=EJointComponent(K);
					const bool Tangent=F.Rotation==EJointRotation::Orientation &&
						KeyAxis>=EJointComponent::RotX && KeyAxis<=EJointComponent::RotZ;
					const bool Open=Tangent || F.IsOpen(KeyAxis);
					if (KeyAxis==EJointComponent::Orientation || (!Open && K<Shift &&
						(F.Rotation!=EJointRotation::Fixed || KeyAxis<EJointComponent::RotX))) continue;
					const FString Id=Name+TEXT(".")+ComponentName(KeyAxis).ToString();
					if ((!Selected.IsEmpty() && Selected!=Id) || !FilterText.Matches(Id)) continue;
					const FRuleScalar Q{I,Tangent?EJointComponent::Orientation:KeyAxis};
					const auto* Index=Phys.Index.Find(Id);
					const bool Derived=Program.Derived.ContainsByPredicate([&](const auto& D){return D.Target==Q;});
					const bool Fixed=!Open || Dynamics::IsPermanentZero(Program,Q);
					const bool Absent=!Fixed && !Derived && !Index;
					const bool Powered=Index && !Phys.DrivesByCoordinate[*Index].IsEmpty();
					const bool Independent=Index && !Fixed && !Derived;
					Count+=Independent;
					Driven+=Independent && Powered;
					Passive+=Independent && !Powered;
					Unresolved+=Absent;
					if (Candidate && !Absent) continue;
					auto R=MakeShared<FJsonObject>();
					R->SetStringField(TEXT("id"),Id);
					R->SetStringField(TEXT("motion"),Derived?TEXT("derived"):Fixed?TEXT("fixed"):Absent?TEXT("unresolved"):TEXT("independent"));
					R->SetStringField(TEXT("authority"),!Independent?TEXT("none"):Powered?TEXT("driven"):TEXT("passive"));
					R->SetStringField(TEXT("output"),Derived?TEXT("derived"):Independent?TEXT("write"):Fixed && Open?TEXT("fixed_zero"):TEXT("preserve"));
					if (Open && !Derived && !Fixed)
					{
						R->SetNumberField(TEXT("subtree_mass_kg_unscaled"),Subtree[I]);
						R->SetStringField(TEXT("matter"),Subtree[I]<=0.?TEXT("no_subtree_mass"):
							Phys.BodiesByBone[I].IsEmpty()?TEXT("descendants"):TEXT("local"));
						if (Index)
						{
							const auto& Axis=Phys.Coordinates[*Index];
							R->SetBoolField(TEXT("elastic"),Axis.Spring>0.);
							R->SetBoolField(TEXT("damped"),Axis.Damping>0.);
							R->SetNumberField(TEXT("drive_count"),Phys.DrivesByCoordinate[*Index].Num());
						}
					}
					if (Absent)
					{
						R->SetObjectField(TEXT("into"),Address(TEXT("joints"),TEXT("")));
						if (Subtree[I]>0.)
						{
							auto Entry=MakeShared<FJsonObject>();
							Entry->SetObjectField(Id,MakeShared<FJsonObject>());
							R->SetObjectField(TEXT("entry"),Entry);
							R->SetStringField(TEXT("check"),TEXT("passive candidate; verify nonzero independent inertia in the binding"));
						}
						else
						{
							R->SetObjectField(TEXT("matter_into"),Address(TEXT("bodies"),TEXT("")));
							R->SetStringField(TEXT("check"),TEXT("measure or partition existing mass first; no authority inferred"));
						}
					}
					else if (Index) R->SetObjectField(TEXT("at"),Address(TEXT("joints"),Id));
					if (Missing && Want==TEXT("rules")) { Out->SetObjectField(TEXT("rule"),R); return true; }
					Table.Add(MakeShared<FJsonValueObject>(R));
				}
			}
			if (Inventory || (Candidate && !Table.IsEmpty()))
			{
				Rule->SetNumberField(TEXT("independent"),Count);
				Rule->SetNumberField(TEXT("driven"),Driven);
				Rule->SetNumberField(TEXT("passive"),Passive);
				Rule->SetNumberField(TEXT("unresolved"),Unresolved);
				Rule->SetStringField(TEXT("scope"),TEXT("definition before binding prescriptions and optional inference"));
				if (Want==TEXT("rules")) Rule->SetArrayField(TEXT("components"),MoveTemp(Table));
				else Out->SetArrayField(TEXT("items"),MoveTemp(Table));
				Out->SetObjectField(TEXT("rule"),Rule);
				return true;
			}
		}
	}
	const UE::UAI::FAssetSearchText SearchText(Text);
	if (Want==TEXT("addable") || !Block || (Want==TEXT("rules") && Selected.IsEmpty()))
	{
		auto Add=[&](const TCHAR* Kind,const TCHAR* Usage,const TCHAR* Field)
		{
			if ((!Group.IsEmpty() && Group!=Kind) || !SearchText.Matches(Kind)) return;
			auto Item=MakeShared<FJsonObject>();
			Item->SetStringField(TEXT("kind"),Kind);
			Item->SetObjectField(TEXT("into"),Address(Kind,TEXT("")));
			Item->SetStringField(TEXT("meaning"),Usage);
			Item->SetStringField(TEXT("fields"),Field);
			Items.Add(MakeShared<FJsonValueObject>(Item));
		};
		Add(TEXT("sites"),TEXT("Named frame on a bone or body. No new collision geometry."),TEXT("bone | body, translation_cm?:[x,y,z], rotation?:[x,y,z,w] | {normal,tangent}"));
		Add(TEXT("regions"),TEXT("Select a material neighborhood, leaving the entire collision surface active."),TEXT("body,source:mesh,lod,seed_site,radius_cm,normal_cos?,section? | body,source:shape,shape; planes?:[{normal,offset_cm}]"));
		Add(TEXT("layers"),TEXT("Select an actual region. Use rules at the layer for resolved material and geometry."),
			TEXT("surface:region, mode:cover|attached|deformable|boundary, support?:[region], material?:body, mass_source?:body|independent. ")
			TEXT("cover only: covers:[{region,side:outward|inward|both}]. attached uses existing joints. ")
			TEXT("deformable takes independent mass, elements:{kg_m2>0,stretch_n_m>=0,bend_nm>=0,relax_s>=0,anchor_n_m>0 if supported}. ")
			TEXT("boundary reads physics_scene.participants.<binding>.surface_samples.<layer>."));
		Add(TEXT("sets"),TEXT("Reuse one motion across explicitly signed local axes. Membership grants no motor access."),TEXT("members:[{id,bone,axes:{name:+axis|-axis},site?|region?}] | chain:{from,to} | branch:{root,exclude?}; symmetry?:[{a,b,basis:[9]}]"));
		Add(TEXT("posture"),TEXT("Secondary motor preference on normalized displacements."),TEXT("members:[{axis,coefficient}],k_joule,d_joule_s,rest?"));
		Add(TEXT("bodies"),TEXT("Measured or integrated body, SI quantities except positions in cm."),TEXT("bone, mass_kg? | density_kg_m3?, com_cm?, inertia_kg_m2?:[xx,yy,zz,xy,xz,yz], surface?, shapes?, material?, source?"));
		Add(TEXT("joints"),TEXT("Use Bone.component as the key. Omit drive to leave a coordinate passive. Use rules text participation or participation:Bone to inspect the compiled definition."),TEXT("natural?, mechanical_rest?, response_span?, passive?:{k,d,rest?}, drive?:profile, group?"));
		Add(TEXT("profiles"),TEXT("Reusable directional SI ratings and controller response."),TEXT("kind:rotary|linear, negative_max, positive_max, usage?, response:{k,d}|{frequency_hz,damping_ratio,effective_mass}|{auto:{settle_s?,damping_ratio?,blend_s?}}, hold?"));
		Add(TEXT("actuators"),TEXT("One shared drive, one column of signed transmission."),TEXT("profile, transmission:{Bone.component:ratio}, group?"));
		Add(TEXT("elements"),TEXT("Shared passive spring/damper. Extension is the signed sum of SI coordinates times transmission ratios. No drive authority."),TEXT("transmission:{Bone.component:ratio}, k?, d?, rest_si if k>0"));
		Add(TEXT("task_response"),TEXT("Optional common task gains before motor allocation. Linear: N/m, N s/m. Angular: Nm/rad, Nm s/rad (unit chord for directions). Leaves local joint and explicit effort requests unchanged."),TEXT("linear? and angular?: {k,d} | {frequency_hz,damping_ratio,effective_mass} | {auto:{settle_s?,damping_ratio?,blend_s?}}"));
		Add(TEXT("load_cases"),TEXT("Read-only static sizing sample. Each extra payload is counted once. Does not attach or animate an object."),TEXT("down?:[x,y,z], pose?:{Bone.component:deg_or_cm}, payloads?:{id:{bone,com_cm:[x,y,z],mass_kg}}"));
		if (Want==TEXT("rules")) {Rule->SetArrayField(TEXT("options"),MoveTemp(Items)); Out->SetObjectField(TEXT("rule"),Rule);}
		else Out->SetArrayField(TEXT("items"),MoveTemp(Items));
		return true;
	}
	FCompiledSkeletonDefinition Tree;
	if (!FCompiledSkeletonDefinition::Compile(Skeleton,Mesh,Mesh,Fields,{},Tree,Issue)) return false;
	if (!Tree.Physical) return false;
	const auto& Def=*Tree.Physical;
	TArray<FTransform> Local,Component;
	for (const auto& B:Tree.Bones) Local.Add(B.Frame.ReferenceLocal);
	FString Why;
	if (!Tree.BuildComponentPose(Local,Component,Why)) {Issue={TEXT("invalid_physical_definition"),Why,Key};return false;}
	for (const TCHAR* Kind:{TEXT("sites"),TEXT("regions"),TEXT("layers"),TEXT("sets"),TEXT("posture"),TEXT("bodies"),TEXT("joints"),TEXT("task_response"),TEXT("profiles"),TEXT("elements"),TEXT("actuators"),TEXT("load_cases")})
	{
		if (!Group.IsEmpty() && Group!=Kind) continue;
		const auto Map=Child(*Block,Kind);
		if (!Map) continue;
		TArray<FString> Ids; UaiJson::GetKeys(Map->Values, Ids); Ids.Sort();
		for (const auto& Id:Ids)
		{
			if (!Selected.IsEmpty() && Id!=Selected) continue;
			const auto Author=Child(*Map,Id);
			if (!Author) continue;
			FString Bone;
			Author->TryGetStringField(TEXT("bone"),Bone);
			const auto* Site=Def.Sites.Find(Id);
			if (Site && FString(Kind)==TEXT("sites")) Bone=Tree.Bones[Site->Bone].Frame.Name.ToString();
			if (!SearchText.MatchesAny({Id,Bone,Kind})) continue;
			auto Item=MakeShared<FJsonObject>();
			auto DescribeResponse=[](FJsonObject& Into,const auto& G)
			{
				const auto& A=G.Automatic;
				Into.SetStringField(TEXT("response_kind"),A.Enabled?TEXT("auto"):TEXT("calibrated"));
				if (!A.Enabled)
				{
					Into.SetNumberField(TEXT("k"),G.K);
					Into.SetNumberField(TEXT("d"),G.D);
					return;
				}
				if (A.Settle>0.) Into.SetNumberField(TEXT("settle_s"),A.Settle);
				else Into.SetStringField(TEXT("settle_source"),TEXT("motion_duration"));
				Into.SetNumberField(TEXT("damping_ratio"),A.Damping);
				if (A.Blend>=0.) Into.SetNumberField(TEXT("blend_s"),A.Blend);
				else Into.SetStringField(TEXT("blend_source"),TEXT("quarter_settle"));
			};
			Item->SetStringField(TEXT("kind"),Kind);
			Item->SetStringField(TEXT("id"),Id);
			Item->SetObjectField(TEXT("at"),Address(Kind,Id));
			if (!Bone.IsEmpty()) Item->SetStringField(TEXT("bone"),Bone);
			if (FString(Kind)==TEXT("task_response"))
			{
				if (const auto* G=Def.TaskResponse.Find(Id==TEXT("angular")))
				{
					DescribeResponse(*Item,*G);
				}
			}
			if (Site && FString(Kind)==TEXT("sites"))
			{
				auto Pose=Site->Local;
				Pose.SetTranslation(Pose.GetTranslation()*100.);
				Item->SetObjectField(TEXT("local"),Srt(Pose));
				Item->SetObjectField(TEXT("reference_component"),Srt(Pose*Component[Site->Bone]));
				Item->SetArrayField(TEXT("normal_component"),XYZ((Pose*Component[Site->Bone]).GetRotation().GetAxisZ()));
			}
			if (FString(Kind)==TEXT("sets"))
			{
				const auto& S=Def.Sets.FindChecked(Id);
				Item->SetNumberField(TEXT("members"),S.Members.Num());
				if (Want==TEXT("rules"))
				{
					TArray<FValue> Members;
					for (const auto& Member:S.Members)
					{
						auto Row=MakeShared<FJsonObject>(),Axes=MakeShared<FJsonObject>();
						Row->SetStringField(TEXT("id"),Member.Id);
						Row->SetStringField(TEXT("bone"),Tree.Bones[Member.Bone].Frame.Name.ToString());
						for (const auto& KV:Member.Axes) Axes->SetStringField(KV.Key,(KV.Value.Sign>0.?TEXT("+"):TEXT("-"))+KV.Value.Name);
						Row->SetObjectField(TEXT("axes"),Axes);
						Row->SetObjectField(TEXT("reference_component"),Srt(Component[Member.Bone]));
						const int Parent=Tree.Bones[Member.Bone].Parent;
						if (Parent!=INDEX_NONE) Row->SetStringField(TEXT("parent"),Tree.Bones[Parent].Frame.Name.ToString());
						Row->SetBoolField(TEXT("in_mesh"),Tree.Bones[Member.Bone].MeshIndex!=INDEX_NONE);
						Members.Add(MakeShared<FJsonValueObject>(Row));
					}
					if (Mesh && IsInGameThread())
					{
						auto* Temporary=NewObject<USkeletalMeshComponent>(GetTransientPackage(),NAME_None,RF_Transient);
						Temporary->SetSkeletalMesh(Mesh);
						const auto Skin=Collision::FMeshLOD::ReadObserved(*Temporary,0,Why);
						Temporary->SetSkeletalMesh(nullptr);
						Relations::FBundle Bundle;
						if (Skin && Bundle.Build(Tree,S,Component,*Skin))
						{
							Item->SetStringField(TEXT("root_bone"),Tree.Bones[Bundle.Root].Frame.Name.ToString());
							Item->SetNumberField(TEXT("lod"),Skin->Lod);
							Item->SetBoolField(TEXT("ordered"),Bundle.Ordered);
							Item->SetArrayField(TEXT("across"),XYZ(Bundle.Across));
							Item->SetArrayField(TEXT("forward"),XYZ(Bundle.Forward));
							Item->SetArrayField(TEXT("inward_estimate"),XYZ(Bundle.Inward));
							Item->SetStringField(TEXT("basis_source"),TEXT("reference skin and projected branch covariance; not a motion limit"));
							TArray<FValue> Branches;
							for (const auto& B:Bundle.Strands)
							{
								auto R=MakeShared<FJsonObject>();
								R->SetStringField(TEXT("member"),B.Id);
								R->SetStringField(TEXT("tip_bone"),Tree.Bones[B.Bones.Last()].Frame.Name.ToString());
								R->SetNumberField(TEXT("station_cm"),B.Station);
								R->SetNumberField(TEXT("reach_cm"),B.Reach);
								if (B.HalfWidth>0.) R->SetNumberField(TEXT("half_width_cm"),B.HalfWidth);
								if (B.HalfDepth>0.) R->SetNumberField(TEXT("half_depth_cm"),B.HalfDepth);
								R->SetBoolField(TEXT("offset"),B.Offset);
								R->SetArrayField(TEXT("tip_cm"),XYZ(B.Tip));
								Branches.Add(MakeShared<FJsonValueObject>(R));
							}
							Item->SetArrayField(TEXT("branches"),MoveTemp(Branches));
							for (int I=0;I<Members.Num();++I)
								if (const auto* Part=Bundle.Parts.Find(S.Members[I].Bone))
								{
									auto Row=Members[I]->AsObject();
									Row->SetNumberField(TEXT("area_cm2"),Part->Area);
									Row->SetNumberField(TEXT("faces"),Part->Faces.Num());
									Row->SetNumberField(TEXT("example_triangle"),Skin->Faces[Part->Faces[0]].RenderTriangle);
								}
						}
						else Item->SetStringField(TEXT("surface_unresolved"),Why.IsEmpty()?TEXT("no attributed surface"):Why);
					}
					Item->SetArrayField(TEXT("resolved"),MoveTemp(Members));
				}
			}
			if (FString(Kind)==TEXT("layers"))
			{
				if (const auto* L=Def.Layers.FindByPredicate([&](const auto& V){return V.Id==Id;}))
				{
					Item->SetStringField(TEXT("surface"),L->Surface);
					Item->SetStringField(TEXT("material"),L->Material);
					Item->SetStringField(TEXT("mass_source"),L->MassSource);
					Item->SetStringField(TEXT("mode"),Author->GetStringField(TEXT("mode")));
					Item->SetNumberField(TEXT("coverage_edges"),L->Covers.Num());
					Item->SetNumberField(TEXT("support_regions"),L->Support.Num());
					if (Want==TEXT("rules") && !Dynamics::DescribeLayer(Tree,Mesh,*L,*Item,Issue)) return false;
				}
			}
			if (FString(Kind)==TEXT("regions"))
			{
				Item->SetStringField(TEXT("body"),Def.Regions.FindChecked(Id).Body);
				if (Want==TEXT("rules") && !Dynamics::DescribeRegion(Tree,Mesh,Id,*Item,Issue)) return false;
			}
		if (Want==TEXT("rules") && FString(Kind)==TEXT("bodies"))
		{
			const auto* Body=Def.Bodies.FindByPredicate([&](const auto& B){return B.Id==Id;});
			if (Body)
			{
				auto Scaled=*Body;
				Scaled.ScaleMass(Component[Body->Bone].GetScale3D());
				Item->SetNumberField(TEXT("mass_kg"),Scaled.Mass);
				Item->SetStringField(TEXT("source"),Body->Source);
				Item->SetBoolField(TEXT("estimated_inertia"),Body->Estimated);
				Item->SetBoolField(TEXT("mass_scales_by_volume"),Body->VolumeMass);
				TArray<FValue> Moments;
				for (auto V:{Scaled.Inertia.Diagonal,Scaled.Inertia.Products})
					for (int K=0;K<3;++K) Moments.Add(MakeShared<FJsonValueNumberString>(FString::Printf(TEXT("%.17g"),V[K])));
				Item->SetArrayField(TEXT("inertia_kg_m2"),MoveTemp(Moments));
			}
		}
		if (Want==TEXT("rules") && FString(Kind)==TEXT("joints"))
		{
			if (const auto* Index=Def.Index.Find(Id))
			{
				const auto& Axis=Def.Coordinates[*Index];
				Item->SetStringField(TEXT("bone"),Tree.Bones[Axis.Bone].Frame.Name.ToString());
				Item->SetStringField(TEXT("angle_or_slide"),Axis.IsLinear()?TEXT("cm"):TEXT("deg"));
				Item->SetStringField(TEXT("effort_unit"),Axis.IsLinear()?TEXT("N"):TEXT("N m"));
				Item->SetStringField(TEXT("natural_source"),Axis.NaturalSource);
				if (Axis.NaturalSource!=TEXT("unknown")) Item->SetNumberField(TEXT("natural"),Axis.Natural/Axis.ToSI());
				Item->SetNumberField(TEXT("mechanical_rest"),Axis.Rest/Axis.ToSI());
				Item->SetNumberField(TEXT("passive_k_si"),Axis.Spring);
				Item->SetNumberField(TEXT("passive_d_si"),Axis.Damping);
				TArray<FValue> Drives;
				for (const auto K:Def.DrivesByCoordinate[*Index])
				{
					const auto& Motor=Def.Actuators[K];
					auto Row=MakeShared<FJsonObject>();
					Row->SetStringField(TEXT("id"),Motor.Id);
					Row->SetStringField(TEXT("units"),Motor.Profile.Linear?TEXT("N"):TEXT("N m"));
					Row->SetNumberField(TEXT("lower"),-Motor.Profile.Usage*Motor.Profile.Negative);
					Row->SetNumberField(TEXT("upper"),Motor.Profile.Usage*Motor.Profile.Positive);
					Row->SetBoolField(TEXT("estimated"),Motor.Profile.Sized);
					DescribeResponse(*Row,Motor.Profile);
					for (auto G:Motor.Gears) if (G.Coordinate==*Index) Row->SetNumberField(TEXT("ratio"),G.Ratio);
					Drives.Add(MakeShared<FJsonValueObject>(Row));
				}
				Item->SetStringField(TEXT("authority"),Drives.IsEmpty()?TEXT("passive"):TEXT("motor"));
				Item->SetArrayField(TEXT("motors"),MoveTemp(Drives));
				TArray<Dynamics::FStaticAxis> Reference;
				Dynamics::SampleStaticLoad(Tree,Def,{},Reference);
				Item->SetNumberField(TEXT("reference_static"),Reference[*Index].Required);
				Item->SetNumberField(TEXT("reference_bound"),Reference[*Index].Bound);
				Item->SetNumberField(TEXT("reference_inertia_si"),Reference[*Index].Inertia);
			}
		}
		if (Want==TEXT("rules") && FString(Kind)==TEXT("load_cases"))
		{
			const auto* Sample=Def.Samples.FindByPredicate([&](const auto& S){return S.Id==Id;});
			if (Sample) DescribeLoadCase(Tree,Def,*Sample,*Item);
		}
			if (Want==TEXT("rules"))
			{
				Item->SetObjectField(TEXT("entry"),Author);
				Item->SetBoolField(TEXT("editable"),true);
				if (Def.Provenance)
					if (auto Tag=Def.Provenance->TryGetField(FString(Kind)+TEXT(".")+Id)) Item->SetField(TEXT("provenance"),Tag);
				Out->SetObjectField(TEXT("rule"),Item);
				return true;
			}
			Items.Add(MakeShared<FJsonValueObject>(Item));
		}
	}
	if (Want==TEXT("rules"))
	{
		Issue={TEXT("unknown_physical_field"),TEXT("Select an existing named physical definition entry."),Key};
		Issue.File=File;
		return false;
	}
	Out->SetArrayField(TEXT("items"),MoveTemp(Items));
	return true;
}

static FObject NativeFrame(const FCompiledBone& Bone, bool bIncludeResidual = false)
{
	const auto& Frame = Bone.Frame;
	auto Native = MakeShared<FJsonObject>();
	Native->SetStringField(TEXT("reference_source"),
		Bone.ReferenceCoverage == EReferenceCoverage::Mesh ? TEXT("mesh") :
		Bone.ReferenceCoverage == EReferenceCoverage::FixedSkeletonFallback ? TEXT("skeleton_fixed_fallback") :
		Bone.ReferenceCoverage == EReferenceCoverage::MissingMeshBone ? TEXT("mesh_bone_missing") : TEXT("skeleton"));
	Native->SetArrayField(TEXT("joint_basis_xyzw"), XYZW(Frame.Basis));
	if (Frame.bHasReference)
	{
		Native->SetObjectField(TEXT("zero_local"), Srt(Frame.ZeroLocal));
		Native->SetObjectField(TEXT("reference_local"), Srt(Frame.ReferenceLocal));
		FJointCoordinates Coordinates;
		FPoseResidual Residual;
		FString Error;
		if (ReadLocalPose(Frame, Frame.ReferenceLocal, Coordinates, Residual, Error))
		{
			auto Readback = MakeShared<FJsonObject>();
			DescribeCoordinates(Frame, Coordinates, *Readback);
			Native->SetObjectField(TEXT("reference_coordinates"), Readback);
			if (bIncludeResidual)
			{
				Native->SetObjectField(TEXT("reconstructed_local"), Srt(Residual.Reconstructed));
				auto Delta = MakeShared<FJsonObject>();
				Delta->SetArrayField(TEXT("translation_cm"), XYZ(Residual.TranslationCm));
				Delta->SetNumberField(TEXT("rotation_deg"), Residual.RotationDegrees);
				Delta->SetArrayField(TEXT("scale_ratio"), XYZ(Residual.ScaleRatio));
				Native->SetObjectField(TEXT("residual"), Delta);
			}
		}
		else Native->SetStringField(TEXT("inverse_issue"), Error);
	}
	return Native;
}

static bool ReferenceSurface(USkeletalMesh* Mesh, USkeletalMeshComponent* Scene, const FJsonObject& Request,
	const FCompiledSkeletonDefinition& Tree, TConstArrayView<FTransform> Pose, const TBitArray<>& Available,
	FJsonObject& Result, FString& Why)
{
	TArray<FString> Names;
	const TArray<FValue>* Values = nullptr;
	FVector Direction;
	if (!Request.TryGetStringArrayField(TEXT("bones"), Names) || Names.IsEmpty() ||
	    !Request.TryGetArrayField(TEXT("toward"), Values) || Values->Num() != 3 ||
	    !(*Values)[0]->TryGetNumber(Direction.X) || !(*Values)[1]->TryGetNumber(Direction.Y) ||
	    !(*Values)[2]->TryGetNumber(Direction.Z) || Direction.ContainsNaN() || !Direction.Normalize())
	{
		Why = TEXT("Select bone names and a nonzero component direction in surface.bones and surface.toward.");
		return false;
	}
	if (!Mesh || !IsInGameThread())
	{
		Why = TEXT("Surface points need a bound SkeletalMesh in the editor.");
		return false;
	}
	auto Skin = Scene ? Collision::FMeshLOD::ReadObserved(*Scene, 0, Why)
	                  : Collision::FMeshLOD::ReadDefault(*Mesh, 0, Why);
	if (!Skin) return false;

	// Skin weights index the mesh, not the full definition. Missing mesh
	// influences must never be replaced by the dominant bone's transform.
	TArray<int32> ToTree;
	ToTree.Init(INDEX_NONE, Skin->Names.Num());
	for (int32 I = 0; I < Tree.Bones.Num(); ++I)
	{
		const int32 J = Tree.Bones[I].MeshIndex;
		if (ToTree.IsValidIndex(J) && Available[I]) ToTree[J] = I;
	}
	TBitArray<> Selected(false, ToTree.Num());
	for (const auto& Name : Names)
	{
		const int32 I = Skin->Names.IndexOfByKey(FName(*Name));
		if (I == INDEX_NONE || ToTree[I] == INDEX_NONE)
		{
			Why = FString::Printf(TEXT("Bone '%s' has no reference frame on this mesh."), *Name);
			return false;
		}
		Selected[I] = true;
	}
	struct FExtreme { int32 Id = INDEX_NONE; double Along = 0.; FVector Point = FVector::ZeroVector; };
	TArray<FExtreme> Best;
	Best.SetNum(ToTree.Num());
	for (int32 V = 0; V < Skin->Skin.Num(); ++V)
	{
		const auto& Weights = Skin->Skin[V];
		uint32 Peak = 0, Requested = 0;
		for (const auto& W : Weights.Influences)
		{
			Peak = FMath::Max(Peak, W.Weight);
			if (ToTree.IsValidIndex(W.Bone) && Selected[W.Bone]) Requested = FMath::Max(Requested, W.Weight);
		}
		if (!Peak || Requested < Peak || !Weights.Sum) continue;
		FVector Point = FVector::ZeroVector;
		for (const auto& W : Weights.Influences)
		{
			if (!ToTree.IsValidIndex(W.Bone) || ToTree[W.Bone] == INDEX_NONE || !Skin->InverseBind.IsValidIndex(W.Bone))
			{
				Why = TEXT("A selected surface vertex needs a missing mesh or definition frame.");
				return false;
			}
			const auto A = Skin->Anchor(V, W);
			Point += Pose[ToTree[W.Bone]].TransformPosition(A.Local) * A.Weight;
		}
		const double Projection = Direction.Dot(Point);
		for (const auto& W : Weights.Influences)
			if (W.Weight == Peak && Selected[W.Bone])
			{
				auto& Found = Best[W.Bone];
				if (Found.Id == INDEX_NONE || Projection > Found.Along) Found = {V, Projection, Point};
			}
	}
	for (int32 B = 0; B < Best.Num(); ++B)
	{
		const auto& Pick = Best[B];
		if (Pick.Id == INDEX_NONE) continue;
		auto Item = MakeShared<FJsonObject>();
		Item->SetNumberField(TEXT("vertex"), Pick.Id);
		Item->SetArrayField(TEXT("component_cm"), XYZ(Pick.Point));
		Item->SetArrayField(TEXT("offset_cm"), XYZ(Pose[ToTree[B]].InverseTransformPosition(Pick.Point)));
		TArray<FValue> Anchors;
		const auto& Weights = Skin->Skin[Pick.Id];
		for (const auto& W : Weights.Influences)
		{
			auto Anchor = MakeShared<FJsonObject>();
			const auto A = Skin->Anchor(Pick.Id, W);
			Anchor->SetStringField(TEXT("bone"), A.Bone.ToString());
			Anchor->SetNumberField(TEXT("weight"), A.Weight);
			Anchor->SetArrayField(TEXT("local_cm"), XYZ(A.Local));
			Anchors.Add(MakeShared<FJsonValueObject>(Anchor));
		}
		Item->SetArrayField(TEXT("anchors"), MoveTemp(Anchors));
		Result.SetObjectField(Skin->Names[B].ToString(), Item);
	}
	return true;
}

bool DescribeJointField(USkeleton& Skeleton, USkeletalMesh* Mesh, const FJsonObject& Fields,
	const FJsonObject& Request, const TArray<FString>& Key, FJsonObject& Rule, AssetEdit::FIssue& Issue,
	const FJsonObject* CollectionDraft)
{
	auto Fail = [&](TArray<FString> At, FString Why)
	{
		Issue = {TEXT("unavailable_joint_pose"), MoveTemp(Why), MoveTemp(At)};
		Issue.File = TEXT("skeleton-definition.hjson");
		return false;
	};
	USkeletalMesh* Bound = Mesh;
	USkeletalMeshComponent* Scene = nullptr;
	if (const auto Select = Child(Request, TEXT("select")))
	{
		FString Path;
		if (Select->HasField(TEXT("mesh")))
		{
			Bound = Select->TryGetStringField(TEXT("mesh"), Path) && !Path.IsEmpty() ? LoadObject<USkeletalMesh>(nullptr, *Path) : nullptr;
			if (!Bound)
				return Fail({TEXT("target_mesh")}, TEXT("Choose an existing SkeletalMesh object for this definition."));
		}
		if (Select->HasField(TEXT("component")))
		{
			if (Select->TryGetStringField(TEXT("component"), Path) && !Path.IsEmpty())
				Scene = Source::BoundMeshComponent(FindObject<UObject>(nullptr, *Path));
			if (!Scene || !Scene->IsRegistered() || !Scene->GetWorld() || Scene->GetWorld()->WorldType != EWorldType::Editor || !Scene->GetSkeletalMeshAsset())
				return Fail({TEXT("target_mesh")}, TEXT("Choose a registered skeletal mesh component or an actor with a single skeletal mesh component in the current Editor world."));
			if (Select->HasField(TEXT("mesh")) && Scene->GetSkeletalMeshAsset() != Bound)
				return Fail({TEXT("target_mesh")}, TEXT("The chosen component and mesh identify different meshes."));
			Bound = Scene->GetSkeletalMeshAsset();
		}
	}
	FCompiledSkeletonDefinition Compiled;
	if (Key.Num() == 1)
	{
		// The complete pose needs just one parent-ordered pass, without compiling dynamics.
		FJsonObject PoseFields;
		for (const TCHAR* K : { TEXT("bones"), TEXT("reference_pose") })
			if (auto Value = Merge(Fields.TryGetField(K), CollectionDraft ? CollectionDraft->TryGetField(K) : nullptr))
				PoseFields.SetField(K, Value);
		if (!FCompiledSkeletonDefinition::Compile(Skeleton, Mesh, Bound, PoseFields, {}, Compiled, Issue)) return false;
		TArray<FTransform> References, Components;
		References.Reserve(Compiled.Bones.Num());
		for (const auto& Bone : Compiled.Bones) References.Add(Bone.Frame.ReferenceLocal);
		FString Error;
		if (!Compiled.BuildComponentPose(References, Components, Error)) return Fail(Key, Error);
		auto Frames = MakeShared<FJsonObject>();
		const auto Selection = Child(Request, TEXT("select"));
		const bool bSurface = Selection && Selection->HasField(TEXT("surface"));
		TBitArray<> Available(false, Compiled.Bones.Num());
		for (int32 I = 0; I < Compiled.Bones.Num(); ++I)
		{
			const auto& Bone = Compiled.Bones[I];
			Available[I] = Bone.Frame.bHasReference && (Bone.Parent == INDEX_NONE || Available[Bone.Parent]);
			if (bSurface) continue;
			auto Native = NativeFrame(Bone);
			if (Bone.Parent != INDEX_NONE) Native->SetStringField(TEXT("parent"), Compiled.Bones[Bone.Parent].Frame.Name.ToString());
			if (Bound) Native->SetBoolField(TEXT("in_mesh"), Bone.MeshIndex != INDEX_NONE);
			if (Available[I])
			{
				Native->SetObjectField(TEXT("reference_component"), Srt(Components[I]));
				if (Scene) Native->SetObjectField(TEXT("reference_world"), Srt(FCompiledSkeletonDefinition::ToWorld(Components[I], Scene->GetComponentTransform())));
			}
			Frames->SetObjectField(Bone.Frame.Name.ToString(), Native);
		}
		if (Scene)
		{
			Rule.SetStringField(TEXT("component"), Scene->GetPathName());
			Rule.SetObjectField(TEXT("component_to_world"), Srt(Scene->GetComponentTransform()));
		}
		if (bSurface)
		{
			const auto Surface = Child(*Selection, TEXT("surface"));
			if (!Surface) return Fail(Key, TEXT("surface requires a bones and toward object."));
			if (!ReferenceSurface(Bound, Scene, *Surface, Compiled, Components, Available, *Frames, Error)) return Fail(Key, Error);
		}
		Rule.SetObjectField(bSurface ? TEXT("surface") : TEXT("frames"), Frames);
		return true;
	}
	const FName Name(*Key[1]);
	if (!FCompiledSkeletonDefinition::Compile(Skeleton, Mesh, Bound, Fields, MakeArrayView(&Name,1), Compiled, Issue)) return false;
	const auto& Bone = Compiled.Bones.Last();
	const auto& Frame = Bone.Frame;
	auto Units = MakeShared<FJsonObject>();
	for (int32 I = 0; I < int(EJointComponent::Count); ++I)
		if (Frame.IsOpen(EJointComponent(I))) Units->SetStringField(ComponentName(EJointComponent(I)).ToString(), ComponentUnit(EJointComponent(I)));
	Rule.SetObjectField(TEXT("components"), Units);
	Rule.SetStringField(TEXT("bone"), Frame.Name.ToString());
	if (Bone.Parent != INDEX_NONE) Rule.SetStringField(TEXT("parent"), Compiled.Bones[Bone.Parent].Frame.Name.ToString());
	if (Bound) Rule.SetBoolField(TEXT("in_mesh"), Bone.MeshIndex != INDEX_NONE);
	if (Key.Num()==2)
	{
		const auto Author=Child(Fields,TEXT("physics"));
		if (!Author || Author->HasField(TEXT("sizing")))
		{
			auto Info=MakeShared<FJsonObject>();
			Info->SetStringField(TEXT("source"),Author?TEXT("sizing"):TEXT("legacy_estimate"));
			Info->SetStringField(TEXT("resolved_by"),TEXT("bone_animation physical_response.physical_estimate"));
			const Dynamics::FSizing Default;
			const auto Values=Author?Child(*Author,TEXT("sizing")):nullptr;
			auto Parameter=[&](const TCHAR* K,double V)
			{
				if (Values) Values->TryGetNumberField(K,V);
				Info->SetNumberField(K,V);
			};
			Parameter(TEXT("density_kg_m3"),Default.Density);
			Parameter(TEXT("frequency_hz"),Default.Frequency);
			Parameter(TEXT("damping_ratio"),Default.Damping);
			Parameter(TEXT("support_g"),Default.SupportG);
			Rule.SetObjectField(TEXT("physics_projection"),Info);
		}
	}
	if (Fields.HasField(TEXT("physics")) && Key.Num()==2)
	{
		// Keep the cheap selected-chain pose query. Resolve drive and mass owners on
		// the full tree only for this explicit, single-bone rule lookup.
		FCompiledSkeletonDefinition Full;
		if (!FCompiledSkeletonDefinition::Compile(Skeleton,Mesh,Bound,Fields,{},Full,Issue)) return false;
		const auto& Physics=*Full.Physical;
		const int32 Index=Full.IndexByName.FindChecked(Name);
		auto Result=MakeShared<FJsonObject>();
		auto Bodies=MakeShared<FJsonObject>();
		auto Channels=MakeShared<FJsonObject>();
		auto Calibration=MakeShared<FJsonObject>();
		for (int I:Physics.BodiesByBone[Index])
		{
			const auto& B=Physics.Bodies[I];
			auto M=MakeShared<FJsonObject>();
			M->SetStringField(TEXT("source"),B.Source);
			M->SetNumberField(TEXT("mass_kg"),B.Mass);
			M->SetStringField(TEXT("material_source"),B.Material.Source.IsEmpty()?FString(TEXT("unmeasured")):B.Material.Source);
			M->SetObjectField(TEXT("material"),Dynamics::MaterialValues(B.Material));
			M->SetBoolField(TEXT("estimated"),B.Estimated);
			M->SetNumberField(TEXT("shapes"),B.Shapes.Num());
			M->SetStringField(TEXT("surface"),B.MeshSurface?TEXT("mesh"):TEXT("shapes"));
			auto Numbers=[&](FString KeyName,std::initializer_list<double> X)
			{
				TArray<TSharedPtr<FJsonValue>> Arr;
				for (double D:X) Arr.Add(MakeShared<FJsonValueNumberString>(FString::Printf(TEXT("%.17g"),D)));
				M->SetArrayField(KeyName,MoveTemp(Arr));
			};
			Numbers(TEXT("com_cm"),{B.Center.X*100.,B.Center.Y*100.,B.Center.Z*100.});
			const auto& D=B.Inertia.Diagonal;
			const auto& P=B.Inertia.Products;
			Numbers(TEXT("inertia_kg_m2"),{D.X,D.Y,D.Z,P.X,P.Y,P.Z});
			Bodies->SetObjectField(B.Id,M);
		}
		for (int C:Physics.ByBone[Index])
		{
			const auto& Joint=Physics.Coordinates[C];
			auto Settings=MakeShared<FJsonObject>();
			Settings->SetStringField(TEXT("unit"),Joint.IsLinear()?TEXT("cm"):TEXT("deg"));
			Settings->SetStringField(TEXT("natural_source"),Joint.NaturalSource);
			if (Joint.NaturalSource!=TEXT("unknown")) Settings->SetNumberField(TEXT("natural"),Joint.Natural/Joint.ToSI());
			if (Joint.RestAuthored || Joint.Spring>0.) Settings->SetNumberField(TEXT("mechanical_rest"),Joint.Rest/Joint.ToSI());
			if (Joint.Span>0.) Settings->SetNumberField(TEXT("response_span"),Joint.Span/Joint.ToSI());
			if (Physics.Provenance)
			{
				const auto* Tag=UaiJson::Find(Physics.Provenance->Values, TEXT("joints.")+Joint.Id);
				if (Tag) Settings->SetField(TEXT("provenance"),*Tag);
			}
			Calibration->SetObjectField(Joint.Id,Settings);
			auto Motors=MakeShared<FJsonObject>();
			for (int I:Physics.DrivesByCoordinate[C])
			{
				const auto& A=Physics.Actuators[I];
				auto M=MakeShared<FJsonObject>();
				M->SetNumberField(TEXT("positive_max"),A.Profile.Positive);
				M->SetNumberField(TEXT("negative_max"),A.Profile.Negative);
				M->SetNumberField(TEXT("usage"),A.Profile.Usage);
				M->SetNumberField(TEXT("response_k"),A.Profile.K);
				M->SetNumberField(TEXT("response_d"),A.Profile.D);
				M->SetNumberField(TEXT("hold_k"),A.Profile.HoldK);
				M->SetNumberField(TEXT("hold_d"),A.Profile.HoldD);
				M->SetNumberField(TEXT("load_fraction"),A.Profile.LoadFraction);
				M->SetNumberField(TEXT("margin_k"),A.Profile.MarginK);
				M->SetStringField(TEXT("unit"),A.Profile.Linear?TEXT("N"):TEXT("N m"));
				if (!A.Group.IsEmpty()) M->SetStringField(TEXT("group"),A.Group);
				auto Ratios=MakeShared<FJsonObject>();
				for (auto Gear:A.Gears) Ratios->SetNumberField(Physics.Coordinates[Gear.Coordinate].Id,Gear.Ratio);
				M->SetObjectField(TEXT("transmission"),Ratios);
				Motors->SetObjectField(A.Id,M);
			}
			Channels->SetObjectField(Joint.Id,Motors);
		}
		Result->SetObjectField(TEXT("bodies"),Bodies);
		Result->SetObjectField(TEXT("joints"),Channels);
		Result->SetObjectField(TEXT("calibration"),Calibration);
		const auto BoneMap=Child(Fields,TEXT("bones"));
		const auto Declared=BoneMap ? Child(*BoneMap,*Name.ToString()) : nullptr;
		Result->SetStringField(TEXT("role"),!Physics.ByBone[Index].IsEmpty()?TEXT("mechanical"):
			Declared && Declared->HasField(TEXT("derived"))?TEXT("derived"):
			Physics.Sizing && (Frame.SlideAxes || Frame.Rotation!=EJointRotation::Fixed)?TEXT("resolve_at_binding"):TEXT("fixed_relative"));
		Rule.SetObjectField(TEXT("physics"),Result);
	}
	if (Key.Num() > 2 && Key[2] != TEXT("zero_pose") && Key[2] != TEXT("joint_basis")) return true;

	auto Native = NativeFrame(Bone, Key.Num() <= 2 || Key[2] != TEXT("joint_basis"));
	Rule.SetObjectField(TEXT("frame"), Native);
	if (!Frame.bHasReference) return true;
	if (Key.Num() > 2 && Key[2] == TEXT("joint_basis")) return true;

	TArray<FTransform> References, Components;
	References.Reserve(Compiled.Bones.Num());
	bool HasZeroOverride = false;
	for (const auto& Ancestor : Compiled.Bones)
	{
		if (!Ancestor.Frame.bHasReference)
			return Fail({TEXT("bones"), Ancestor.Frame.Name.ToString()}, TEXT("A moving ancestor is missing from the selected mesh reference."));
		References.Add(Ancestor.Frame.ReferenceLocal);
		HasZeroOverride |= !Ancestor.Frame.ZeroLocal.Equals(Ancestor.Frame.ReferenceLocal, 0.);
	}
	FString Error;
	if (!Compiled.BuildComponentPose(References, Components, Error)) return Fail(Key, Error);
	const FTransform ReferenceComponent = Components.Last();
	Native->SetObjectField(TEXT("reference_component"), Srt(ReferenceComponent));
	if (HasZeroOverride)
	{
		for (int32 I = 0; I < References.Num(); ++I) References[I] = Compiled.Bones[I].Frame.ZeroLocal;
		if (!Compiled.BuildComponentPose(References, Components, Error)) return Fail(Key, Error);
		Native->SetObjectField(TEXT("zero_component"), Srt(Components.Last()));
	}
	if (Scene)
	{
		Native->SetStringField(TEXT("component"), Scene->GetPathName());
		Native->SetObjectField(TEXT("component_to_world"), Srt(Scene->GetComponentTransform()));
		Native->SetObjectField(TEXT("reference_world"), Srt(FCompiledSkeletonDefinition::ToWorld(ReferenceComponent, Scene->GetComponentTransform())));
		if (HasZeroOverride) Native->SetObjectField(TEXT("zero_world"), Srt(FCompiledSkeletonDefinition::ToWorld(Components.Last(), Scene->GetComponentTransform())));
	}

	return true;
}
}
