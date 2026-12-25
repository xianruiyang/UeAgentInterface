#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalDefinition.h"
#include "UeAgentJsonFields.h"

#include "Domains/Animation/BoneAuthoring/Definition/UeAgentCompiledSkeletonDefinition.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalBody.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "PhysicsEngine/SkeletalBodySetup.h"
#include "Engine/SkeletalMesh.h"
#include "Dom/JsonObject.h"
#include "UeAgentAssetEdit.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
void FBody::ScaleMass(const FVector& S)
{
	if (S.Equals(FVector::OneVector,1.e-12) || !(Mass>0.)) return;
	const double Volume=VolumeMass ? FMath::Abs(S.X*S.Y*S.Z) : 1.;
	FVector& D=Inertia.Diagonal;
	const FVector C=(FVector(.5*(D.X+D.Y+D.Z))-D)*S*S;
	D=(FVector(C.X+C.Y+C.Z)-C)*Volume;
	Inertia.Products*=FVector(S.X*S.Y,S.X*S.Z,S.Y*S.Z)*Volume;
	Mass*=Volume;
}

bool FTensor::IsPhysical() const
{
	// I must be positive definite. The second moment tr(I)/2 * 1 - I must be PSD
	// (principal moments obey the triangle inequalities in every rotated frame).
	const double S = Diagonal.GetMax();
	if (!(S > 0.) || Diagonal.ContainsNaN() || Products.ContainsNaN()) return false;
	const FVector A = Diagonal / S, B = Products / S;
	auto Positive = [](const FVector& V, const FVector& P, double E)
	{
		return V.GetMin() > E && V.X*V.Y-P.X*P.X > E && V.X*V.Z-P.Y*P.Y > E && V.Y*V.Z-P.Z*P.Z > E
			&& V.X*V.Y*V.Z + 2.*P.X*P.Y*P.Z - V.X*P.Z*P.Z - V.Y*P.Y*P.Y - V.Z*P.X*P.X > E;
	};
	return Positive(A, B, 0.) && Positive(FVector(.5*(A.X+A.Y+A.Z))-A, -B, -1.e-12);
}

namespace DefinitionInput
{
using FObject = TSharedPtr<FJsonObject>;
static FObject Child(const FJsonObject& Parent, const TCHAR* Key)
{
	const FObject* Found = nullptr;
	return Parent.TryGetObjectField(Key, Found) ? *Found : nullptr;
}
static bool Number(const FJsonObject& O, const TCHAR* Key, double& Out, bool Optional=false)
{
	return (Optional && !O.HasField(Key)) || (O.HasTypedField<EJson::Number>(Key) && O.TryGetNumberField(Key, Out) && FMath::IsFinite(Out));
}


struct FReader
{
	FCompiledSkeletonDefinition& Rig;
	AssetEdit::FIssue& Issue;
	FDefinition& Def;
	const USkeletalMesh* Mesh;
	TSet<const UBodySetup*> NativeOwners;
	TMap<FString, FCapacity> Profiles;
	TArray<FString> Path;

	bool Bad(const TCHAR* Field, const FString& Message)
	{
		auto Keys = Path;
		if (Field && *Field) Keys.Add(Field);
		Issue = {TEXT("invalid_physical_definition"), Message, MoveTemp(Keys)};
		Issue.File = TEXT("skeleton-definition.hjson");
		return false;
	}
	bool Only(const FJsonObject& O, std::initializer_list<const TCHAR*> Names)
	{
		for (const auto& KV : O.Values)
		{
			bool Known = false;
			for (const TCHAR* Key : Names) if (UaiJson::Name(KV.Key) == Key) { Known=true; break; }
			if (!Known) return Bad(*KV.Key, TEXT("Unknown physical definition field."));
		}
		return true;
	}
	bool Body(const FString& Id, const FJsonObject& O)
	{
		if (!Only(O,{TEXT("bone"),TEXT("source"),TEXT("mass_kg"),TEXT("com_cm"),TEXT("inertia_kg_m2"), TEXT("surface"),TEXT("shapes"), TEXT("material"), TEXT("density_kg_m3")})) return false;
		FBody B;
		B.Id = Id;
		FString Surface;
		if (O.HasField(TEXT("surface")) && (!O.TryGetStringField(TEXT("surface"),Surface) || (Surface!=TEXT("mesh") && Surface!=TEXT("shapes"))))
			return Bad(TEXT("surface"),TEXT("Choose the observed mesh or the authored/native shapes."));
		B.MeshSurface=UsesSkin(O);
		FString Bone;
		if (!O.TryGetStringField(TEXT("bone"), Bone) || !Rig.IndexByName.Contains(FName(*Bone)))
			return Bad(TEXT("bone"), TEXT("Choose a bone from the bound skeleton."));
		B.Bone = Rig.IndexByName.FindChecked(FName(*Bone));
		const UBodySetup* Setup=nullptr;
		if (Mesh)
		{
			if (const auto* Asset=Mesh->GetPhysicsAsset())
			{
				const int32 Slot=Asset->FindBodyIndex(FName(*Bone));
				if (Asset->SkeletalBodySetups.IsValidIndex(Slot)) Setup=Asset->SkeletalBodySetups[Slot];
			}
		}
		FString Field, Why;
		if (!ReadBodyParameters(O,Setup,true,B,Field,Why)) return Bad(*Field,Why);
		if (Setup && B.Source==Setup->GetPathName())
		{
			if (NativeOwners.Contains(Setup)) return Bad(TEXT("bone"),TEXT("The same native body cannot contribute its mass twice."));
			NativeOwners.Add(Setup);
		}
		Def.BodiesByBone[B.Bone].Add(Def.Bodies.Num());
		Def.Bodies.Add(MoveTemp(B));
		return true;
	}
	// Both profile and spatial gains accept the same SI / natural-frequency
	// conversion. Only a profile can grant motor authority or capacity.
	bool Gains(const FJsonObject& Response,double& K,double& D,FAutomaticResponse& Law)
	{
		if (Response.HasField(TEXT("auto")))
		{
			if (!Only(Response,{TEXT("auto")})) return false;
			const auto R=Child(Response,TEXT("auto"));
			if (!R) return Bad(TEXT("auto"),TEXT("Expected {settle_s?, damping_ratio?, blend_s?}."));
			Path.Add(TEXT("auto"));
			if (!Only(*R,{TEXT("settle_s"),TEXT("damping_ratio"),TEXT("blend_s")})) return false;
			if (R->HasField(TEXT("settle_s")) && (!Number(*R,TEXT("settle_s"),Law.Settle) || Law.Settle<=0.))
				return Bad(TEXT("settle_s"),TEXT("Supply a positive response time in seconds or omit to follow the motion interval."));
			if (!Number(*R,TEXT("damping_ratio"),Law.Damping,true) || Law.Damping<0.)
				return Bad(TEXT("damping_ratio"),TEXT("Expected a nonnegative damping ratio."));
			if (R->HasField(TEXT("blend_s")) && (!Number(*R,TEXT("blend_s"),Law.Blend) || Law.Blend<0.))
				return Bad(TEXT("blend_s"),TEXT("Expected a nonnegative blend time in seconds."));
			Path.Pop();
			Law.Enabled=true;
			return true;
		}
		if (Response.HasField(TEXT("frequency_hz")))
		{
			double F=0., Z=0., M=0.;
			if (!Only(Response,{TEXT("frequency_hz"),TEXT("damping_ratio"),TEXT("effective_mass")})) return false;
			if (!Number(Response,TEXT("frequency_hz"),F) || F<=0. || !Number(Response,TEXT("damping_ratio"),Z) || Z<0.
				|| !Number(Response,TEXT("effective_mass"),M) || M<=0.)
				return Bad(nullptr,TEXT("Expected positive frequency_hz, effective_mass and nonnegative damping_ratio."));
			const double W=2.*UE_DOUBLE_PI*F;
			K=M*W*W;
			D=2.*Z*M*W;
		}
		else
		{
			if (!Only(Response,{TEXT("k"),TEXT("d")})) return false;
			if (!Number(Response,TEXT("k"),K) || K<0. || !Number(Response,TEXT("d"),D) || D<0.)
				return Bad(nullptr,TEXT("Expected nonnegative k and d in SI."));
		}
		if (!FMath::IsFinite(K) || !FMath::IsFinite(D)) return Bad(nullptr,TEXT("Response gains overflowed."));
		return true;
	}
	bool TaskResponse(const FString& Id,const FJsonObject& O)
	{
		if (Id!=TEXT("linear") && Id!=TEXT("angular"))
			return Bad(nullptr,TEXT("Use linear for lengths or angular for rotations and unit directions."));
		auto& G=(Id==TEXT("linear")?Def.TaskResponse.Linear:Def.TaskResponse.Angular).Emplace();
		return Gains(O,G.K,G.D,G.Automatic);
	}
	bool Profile(const FString& Id, const FJsonObject& O)
	{
		if (!Only(O,{TEXT("kind"),TEXT("negative_max"),TEXT("positive_max"),TEXT("usage"),TEXT("response"),TEXT("hold")})) return false;
		FCapacity C;
		FString Kind;
		if (!O.TryGetStringField(TEXT("kind"),Kind) || (Kind!=TEXT("linear") && Kind!=TEXT("rotary")))
			return Bad(TEXT("kind"),TEXT("Expected rotary (N m) or linear (N)."));
		C.Linear = Kind==TEXT("linear");
		if (!Number(O,TEXT("negative_max"),C.Negative) || C.Negative<0.) return Bad(TEXT("negative_max"),TEXT("Expected a nonnegative reverse magnitude."));
		if (!Number(O,TEXT("positive_max"),C.Positive) || C.Positive<0.) return Bad(TEXT("positive_max"),TEXT("Expected a nonnegative forward magnitude."));
		if (!Number(O,TEXT("usage"),C.Usage,true) || C.Usage<0. || C.Usage>1.) return Bad(TEXT("usage"),TEXT("Expected a fraction in [0,1]."));
		const auto Response = Child(O,TEXT("response"));
		if (!Response) return Bad(TEXT("response"),TEXT("Specify response gains in SI or frequency, damping ratio and effective inertia/mass."));
		Path.Add(TEXT("response"));
		if (!Gains(*Response,C.K,C.D,C.Automatic)) return false;
		Path.Pop();
		// Holding is a motor request. Passive joint elasticity is separate.
		C.HoldK=C.K;
		C.HoldD=C.D;
		if (O.HasField(TEXT("hold")))
		{
			const auto H=Child(O,TEXT("hold"));
			C.ExplicitHold=true;
			if (!H) return Bad(TEXT("hold"),TEXT("Expected {k,d,margin_k?} in joint units."));
			Path.Add(TEXT("hold"));
			if (!Only(*H,{TEXT("k"),TEXT("d"),TEXT("margin_k"),TEXT("load_fraction")}) || !Number(*H,TEXT("k"),C.HoldK) || C.HoldK<0.
				|| !Number(*H,TEXT("d"),C.HoldD) || C.HoldD<0.) return Bad(nullptr,TEXT("Expected nonnegative joint hold gains in SI."));
			if (!Number(*H,TEXT("load_fraction"),C.LoadFraction,true) || C.LoadFraction<0. || C.LoadFraction>1.)
				return Bad(TEXT("load_fraction"),TEXT("Supply a load compensation fraction in [0,1]."));
			Path.Pop();
		}
		C.MarginK=C.HoldK;
		if (const auto H=Child(O,TEXT("hold")))
			if (!Number(*H,TEXT("margin_k"),C.MarginK,true) || C.MarginK<0.)
				return Bad(TEXT("hold"),TEXT("Use nonnegative margin_k in joint effort per radian or metre."));
		Profiles.Add(Id,C);
		return true;
	}
	bool Joint(const FString& Id, const FJsonObject& O)
	{
		if (!Only(O,{TEXT("drive"),TEXT("passive"),TEXT("group"),TEXT("natural"),TEXT("mechanical_rest"),TEXT("response_span")})) return false;
		FString Bone, Field;
		if (!Id.Split(TEXT("."),&Bone,&Field,ESearchCase::CaseSensitive,ESearchDir::FromEnd))
			return Bad(nullptr,TEXT("Address a joint as Bone.component."));
		const int32* Index = Rig.IndexByName.Find(FName(*Bone));
		if (!Index) return Bad(nullptr,TEXT("Unknown joint bone."));
		FCoordinate J;
		J.Id = Id;
		J.Bone = *Index;
		const auto& Frame = Rig.Bones[*Index].Frame;
		J.Component = EJointComponent::Count;
		for (int32 I=0; I<int32(EJointComponent::ScaleX); ++I)
		{
			const auto C = EJointComponent(I);
			if (C!=EJointComponent::Orientation && ComponentName(C).ToString()==Field &&
				(Frame.IsOpen(C) || (Frame.Rotation==EJointRotation::Orientation && C>=EJointComponent::RotX && C<=EJointComponent::RotZ)))
			{ J.Component=C; break; }
		}
		if (J.Component==EJointComponent::Count) return Bad(nullptr,TEXT("Use an open scalar rotation or slide. Orientation exposes tangent axes rot_x, rot_y, rot_z."));
		for (int32 C : Def.ByBone[J.Bone]) if (Def.Coordinates[C].Component==J.Component)
			return Bad(nullptr,TEXT("Duplicate physical coordinate on the same skeleton bone."));
		if (J.IsLinear()) J.Dimension = int32(J.Component)-int32(EJointComponent::SlideX);
		else if (J.Component>=EJointComponent::RotX) J.Dimension = int32(J.Component)-int32(EJointComponent::RotX);
		else if (J.Component>=EJointComponent::Twist) J.Dimension = int32(J.Component)-int32(EJointComponent::Twist);
		if (O.HasField(TEXT("group")) && !O.TryGetStringField(TEXT("group"),J.Group))
			return Bad(TEXT("group"),TEXT("Expected a drive group name."));
		if (O.HasField(TEXT("passive")))
		{
			auto Passive=Child(O,TEXT("passive"));
			if (!Passive) return Bad(TEXT("passive"),TEXT("Expected a passive element."));
			Path.Add(TEXT("passive"));
			if (!Only(*Passive,{TEXT("k"),TEXT("d"),TEXT("rest")})) return false;
			if (!Number(*Passive,TEXT("k"),J.Spring,true) || J.Spring<0. || !Number(*Passive,TEXT("d"),J.Damping,true)
				|| J.Damping<0. || !Number(*Passive,TEXT("rest"),J.Rest,J.Spring==0. || O.HasField(TEXT("mechanical_rest"))))
				return Bad(nullptr,TEXT("Use nonnegative k,d in SI and a spring rest in degrees or cm."));
			J.Rest *= J.ToSI();
			J.RestAuthored=Passive->HasField(TEXT("rest"));
			Path.Pop();
		}
		if (O.HasField(TEXT("mechanical_rest")))
		{
			if (J.RestAuthored) return Bad(TEXT("mechanical_rest"),TEXT("Use one stress-free setting, not also passive.rest."));
			if (!Number(O,TEXT("mechanical_rest"),J.Rest)) return Bad(TEXT("mechanical_rest"),TEXT("Expected a finite stress-free value in degrees or cm."));
			J.Rest*=J.ToSI(); J.RestAuthored=true;
		}
		if (O.HasField(TEXT("response_span")))
		{
			if (!Number(O,TEXT("response_span"),J.Span) || J.Span<=0.) return Bad(TEXT("response_span"),TEXT("Expected a positive nominal travel in degrees or cm."));
			J.Span*=J.ToSI();
		}
		if (O.HasField(TEXT("natural")))
		{
			if (!Number(O,TEXT("natural"),J.Natural)) return Bad(TEXT("natural"),TEXT("Expected a finite relaxed coordinate in degrees or cm."));
			J.Natural*=J.ToSI(); J.NaturalAuthored=true; J.NaturalSource=TEXT("authored");
		}
		else
		{
			FJointCoordinates C; FPoseResidual R; FString Why;
			if (ReadLocalPose(Frame,Frame.ReferenceLocal,C,R,Why))
			{
				if (Frame.Rotation==EJointRotation::Orientation && !J.IsLinear())
					J.Natural=C.Orientation.ToRotationVector()[J.Dimension];
				else J.Natural=(J.IsLinear()?C.Slide:C.Rotation)[J.Dimension]*J.ToSI();
			}
			else J.NaturalSource=TEXT("unknown");
		}
		const int32 Slot = Def.Coordinates.Add(J);
		Def.ByBone[J.Bone].Add(Slot);
		Def.Index.Add(Id,Slot);
		if (O.HasField(TEXT("drive")))
		{
			FString Name;
			if (!O.TryGetStringField(TEXT("drive"),Name) || !Profiles.Contains(Name) || Profiles.FindChecked(Name).Linear!=J.IsLinear())
				return Bad(TEXT("drive"),TEXT("Reference a profile with the same physical units as this joint."));
			auto& A=Def.Actuators.AddDefaulted_GetRef();
			A.Id = Id;
			A.Group = J.Group;
			A.Profile=Profiles.FindChecked(Name);
			A.Gears.Add(FGear{Slot,1.});
		}
		return true;
	}
	bool Transmission(const FJsonObject& O,TArray<FGear>& Gears)
	{
		const auto Column=Child(O,TEXT("transmission"));
		if (!Column || Column->Values.IsEmpty()) return Bad(TEXT("transmission"),TEXT("Expected a nonempty map of signed transmission ratios."));
		Path.Add(TEXT("transmission"));
		for (const auto& KV:Column->Values)
		{
			const int32* Index=Def.Index.Find(UaiJson::Name(KV.Key));
			double Ratio=0.;
			if (!Index || !Number(*Column,*KV.Key,Ratio) || !Ratio)
				return Bad(*KV.Key,TEXT("Reference a declared coordinate with a finite nonzero ratio in SI."));
			Gears.Add(FGear{*Index,Ratio});
		}
		Path.Pop();
		Gears.Sort([](const FGear& L,const FGear& R){ return L.Coordinate<R.Coordinate; });
		return true;
	}
	bool Elastic(const FString& Id,const FJsonObject& O)
	{
		if (!Only(O,{TEXT("k"),TEXT("d"),TEXT("rest_si"),TEXT("transmission")})) return false;
		FElasticTerm Term;
		Term.Id=Id;
		if (!Number(O,TEXT("k"),Term.K,true) || Term.K<0. || !Number(O,TEXT("d"),Term.D,true) || Term.D<0. ||
			!Number(O,TEXT("rest_si"),Term.Rest,Term.K==0.))
			return Bad(nullptr,TEXT("Use nonnegative k and d and the stress-free extension rest_si for a spring."));
		if (!Transmission(O,Term.Gears)) return false;
		if (Term.K>0. || Term.D>0.) Def.Elements.Add(MoveTemp(Term));
		return true;
	}
	bool Actuator(const FString& Id,const FJsonObject& O)
	{
		if (!Only(O,{TEXT("profile"),TEXT("group"),TEXT("transmission")})) return false;
		if (Def.Index.Contains(Id)) return Bad(nullptr,TEXT("Choose an actuator id distinct from direct joint ids."));
		FString Name;
		if (!O.TryGetStringField(TEXT("profile"),Name) || !Profiles.Contains(Name))
			return Bad(TEXT("profile"),TEXT("Unknown actuator profile."));
		FActuator A;
		A.Id=Id;
		A.Profile=Profiles.FindChecked(Name);
		if (O.HasField(TEXT("group")) && !O.TryGetStringField(TEXT("group"),A.Group))
			return Bad(TEXT("group"),TEXT("Expected a drive group name."));
		if (!Transmission(O,A.Gears)) return false;
		Def.Actuators.Add(MoveTemp(A));
		return true;
	}
	static bool Values(const FJsonObject& O,const TCHAR* Key,double* V,int Size)
	{
		const TArray<TSharedPtr<FJsonValue>>* A=nullptr;
		if (!O.TryGetArrayField(Key,A) || A->Num()!=Size) return false;
		for (int I=0;I<Size;++I)
			if (!(*A)[I].IsValid() || (*A)[I]->Type!=EJson::Number || !(*A)[I]->TryGetNumber(V[I]) || !FMath::IsFinite(V[I])) return false;
		return true;
	}
	static bool Vector(const FJsonObject& O,const TCHAR* Key,FVector& V)
	{
		double X[3];
		if (!Values(O,Key,X,3)) return false;
		V=FVector(X[0],X[1],X[2]);
		return true;
	}
	bool PickBone(const FJsonObject& O,const TCHAR* Key,int& Bone)
	{
		FString N;
		const int* Found=O.TryGetStringField(Key,N)?Rig.IndexByName.Find(FName(*N)):nullptr;
		if (!Found) return Bad(Key,TEXT("Select an existing bone from this binding."));
		Bone=*Found;
		return true;
	}
	bool Site(const FString& Id,const FJsonObject& O)
	{
		if (!Only(O,{TEXT("bone"),TEXT("body"),TEXT("translation_cm"),TEXT("rotation"),TEXT("normal"),TEXT("tangent")})) return false;
		if (O.HasField(TEXT("bone"))==O.HasField(TEXT("body"))) return Bad(TEXT("bone"),TEXT("Choose exactly one bone or physical body. A site is not a new body."));
		FNamedSite A;
		A.Id=Id;
		if (O.HasField(TEXT("body")))
		{
			if (!O.TryGetStringField(TEXT("body"),A.Body)) return Bad(TEXT("body"),TEXT("Expected the name of a physical body."));
			const auto* Found=Def.Bodies.FindByPredicate([&](const FBody& B){return B.Id==A.Body;});
			if (!Found) return Bad(TEXT("body"),TEXT("No such body in physics.bodies."));
			A.Bone=Found->Bone;
		}
		else if (!PickBone(O,TEXT("bone"),A.Bone)) return false;
		FVector P(0.);
		if (O.HasField(TEXT("translation_cm")) && !Vector(O,TEXT("translation_cm"),P)) return Bad(TEXT("translation_cm"),TEXT("Expected three finite coordinates in the owner frame in cm."));
		FQuat R=FQuat::Identity;
		if (O.HasField(TEXT("normal")) || O.HasField(TEXT("tangent")))
		{
			if (O.HasField(TEXT("rotation"))) return Bad(TEXT("rotation"),TEXT("Choose either a quaternion or normal and tangent."));
			FVector Z,X;
			if (!Vector(O,TEXT("normal"),Z) || !Z.Normalize(1.e-24)) return Bad(TEXT("normal"),TEXT("Supply a nonzero local Z axis."));
			if (!Vector(O,TEXT("tangent"),X) || !X.Normalize(1.e-24)) return Bad(TEXT("tangent"),TEXT("Supply a nonzero local X direction."));
			X-=Z*(Z|X);
			if (!X.Normalize(1.e-16)) return Bad(TEXT("tangent"),TEXT("Tangent must not be parallel to the normal. Choose an independent owner axis."));
			R=FRotationMatrix::MakeFromZX(Z,X).ToQuat();
		}
		else if (O.HasField(TEXT("rotation")))
		{
			double X[4];
			if (!Values(O,TEXT("rotation"),X,4)) return Bad(TEXT("rotation"),TEXT("Expected a local unit quaternion [x,y,z,w]."));
			R=FQuat(X[0],X[1],X[2],X[3]);
			if (FMath::Abs(R.SizeSquared()-1.)>1.e-5) return Bad(TEXT("rotation"),TEXT("Quaternion must have unit norm."));
			R.Normalize();
		}
		A.Local=FTransform(R,P*.01);
		Def.Sites.Add(Id,MoveTemp(A));
		return true;
	}
	bool Region(const FString& Id,const FJsonObject& O)
	{
		if (!Only(O,{TEXT("body"),TEXT("source"),TEXT("shape"),TEXT("lod"),TEXT("seed_site"),TEXT("radius_cm"),TEXT("normal_cos"),TEXT("section"),TEXT("planes")})) return false;
		FNamedRegion A;
		A.Id=Id;
		const auto* B=O.TryGetStringField(TEXT("body"),A.Body)?Def.Bodies.FindByPredicate([&](const FBody& X){return X.Id==A.Body;}):nullptr;
		if (!B) return Bad(TEXT("body"),TEXT("Select a body in physics.bodies."));
		A.Bone=B->Bone;
		FString Kind;
		if (!O.TryGetStringField(TEXT("source"),Kind) || (Kind!=TEXT("mesh") && Kind!=TEXT("shape"))) return Bad(TEXT("source"),TEXT("Choose mesh or shape."));
		A.Mesh=Kind==TEXT("mesh");
		if (A.Mesh)
		{
			if (O.HasField(TEXT("shape"))) return Bad(TEXT("shape"),TEXT("A mesh region starts at a surface seed."));
			const auto* Seed=O.TryGetStringField(TEXT("seed_site"),A.Seed)?Def.Sites.Find(A.Seed):nullptr;
			if (!Seed) return Bad(TEXT("seed_site"),TEXT("Choose a declared reference site."));
			if (!Number(O,TEXT("radius_cm"),A.Radius) || A.Radius<=0.) return Bad(TEXT("radius_cm"),TEXT("Supply a positive distance along the reference surface."));
			if (!Number(O,TEXT("normal_cos"),A.NormalCos,true) || FMath::Abs(A.NormalCos)>1.) return Bad(TEXT("normal_cos"),TEXT("Expected a cosine in [-1,1]."));
			double Lod=0.;
			if (!Number(O,TEXT("lod"),Lod) || Lod<0. || Lod>MAX_int32 || Lod!=FMath::FloorToDouble(Lod)) return Bad(TEXT("lod"),TEXT("Select a nonnegative integer LOD."));
			A.Lod=int(Lod);
			if (O.HasField(TEXT("section")) && !O.TryGetStringField(TEXT("section"),A.Section)) return Bad(TEXT("section"),TEXT("Expected a material section name or index string."));
		}
		else
		{
			if (!O.TryGetStringField(TEXT("shape"),A.Shape) || !B->Shapes.ContainsByPredicate([&](const FShape& F){return F.Id==A.Shape;}))
				return Bad(TEXT("shape"),TEXT("Expected an existing shape id on this body."));
			for (const auto* Key:{TEXT("lod"),TEXT("seed_site"),TEXT("radius_cm"),TEXT("normal_cos"),TEXT("section")})
				if (O.HasField(Key)) return Bad(Key,TEXT("This field selects a mesh neighborhood; use planes to clip a shape."));
		}
		if (O.HasField(TEXT("planes")))
		{
			Path.Add(TEXT("planes"));
			const TArray<TSharedPtr<FJsonValue>>* Items=nullptr;
			if (!O.TryGetArrayField(TEXT("planes"),Items)) return Bad(nullptr,TEXT("Expected an array of clipping planes."));
			for (int I=0;I<Items->Num();++I)
			{
				Path.Add(FString::FromInt(I));
				const FObject* E=nullptr;
				if (!(*Items)[I]->TryGetObject(E)) return Bad(nullptr,TEXT("Supply a local plane normal and offset_cm."));
				if (!Only(**E,{TEXT("normal"),TEXT("offset_cm")})) return false;
				FVector N;double D=0.;
				if (!Vector(**E,TEXT("normal"),N) || !N.Normalize(1.e-24)) return Bad(TEXT("normal"),TEXT("Expected a nonzero body-local axis."));
				if (!Number(**E,TEXT("offset_cm"),D)) return Bad(TEXT("offset_cm"),TEXT("Supply a signed distance in cm."));
				A.Planes.Emplace(N,D);
				Path.Pop();
			}
			Path.Pop();
		}
		Def.Regions.Add(Id,MoveTemp(A));
		return true;
	}
	bool Posture(const FString& Id,const FJsonObject& O)
	{
		if (!Only(O,{TEXT("members"),TEXT("k_joule"),TEXT("d_joule_s"),TEXT("rest")})) return false;
		auto& Term=Def.Posture.AddDefaulted_GetRef();
		Term.Id=Id;
		if (!Number(O,TEXT("k_joule"),Term.K) || Term.K<0.) return Bad(TEXT("k_joule"),TEXT("Expected a nonnegative posture gain in joules."));
		if (!Number(O,TEXT("d_joule_s"),Term.D) || Term.D<0.) return Bad(TEXT("d_joule_s"),TEXT("Expected a nonnegative damping gain in joule seconds."));
		if (!Number(O,TEXT("rest"),Term.Rest,true)) return Bad(TEXT("rest"),TEXT("Expected a finite dimensionless rest value."));
		Path.Add(TEXT("members"));
		const TArray<TSharedPtr<FJsonValue>>* Items=nullptr;
		if (!O.TryGetArrayField(TEXT("members"),Items) || Items->IsEmpty()) return Bad(nullptr,TEXT("Specify a nonempty linear combination."));
		TSet<FString> Used;
		for (int I=0;I<Items->Num();++I)
		{
			Path.Add(FString::FromInt(I));
			const FObject* E=nullptr;
			if (!(*Items)[I]->TryGetObject(E)) return Bad(nullptr,TEXT("Supply axis and coefficient."));
			if (!Only(**E,{TEXT("axis"),TEXT("coefficient")})) return false;
			auto& Axis=Term.Terms.AddDefaulted_GetRef();
			if (!(*E)->TryGetStringField(TEXT("axis"),Axis.Id) || !Def.Index.Contains(Axis.Id) || Used.Contains(Axis.Id))
				return Bad(TEXT("axis"),TEXT("Use a distinct physical coordinate id."));
			if (!Number(**E,TEXT("coefficient"),Axis.Coefficient)) return Bad(TEXT("coefficient"),TEXT("Expected a finite signed multiplier."));
			Used.Add(Axis.Id);
			Path.Pop();
		}
		Path.Pop();
		return true;
	}
	bool SourceTag(const FString&,const FJsonObject& O)
	{
		if (!Only(O,{TEXT("kind"),TEXT("source"),TEXT("range"),TEXT("unit"),TEXT("revision")})) return false;
		FString K,V;
		if (!O.TryGetStringField(TEXT("kind"),K) || !(K==TEXT("authored") || K==TEXT("estimated") || K==TEXT("measured") || K==TEXT("unknown")))
			return Bad(TEXT("kind"),TEXT("Use authored, measured, estimated or unknown."));
		if (!O.TryGetStringField(TEXT("source"),V) || V.IsEmpty()) return Bad(TEXT("source"),TEXT("Describe how this value was obtained."));
		for (const TCHAR* NameKey:{TEXT("unit"),TEXT("revision")}) if (O.HasField(NameKey) && !O.TryGetStringField(NameKey,V)) return Bad(NameKey,TEXT("Expected text."));
		double Range[2];
		if (O.HasField(TEXT("range")) && (!Values(O,TEXT("range"),Range,2) || Range[1]<Range[0])) return Bad(TEXT("range"),TEXT("Use finite lower and upper values in order."));
		return true;
	}
	bool MemberSet(const FString& Id,const FJsonObject& O)
	{
		if (!Only(O,{TEXT("members"),TEXT("chain"),TEXT("branch"),TEXT("symmetry")})) return false;
		if (int(O.HasField(TEXT("members")))+int(O.HasField(TEXT("chain")))+int(O.HasField(TEXT("branch")))!=1)
			return Bad(nullptr,TEXT("Choose one of members, chain or branch."));
		FMemberSet Set;
		TSet<FString> Used;
		auto Add=[&](const FJsonObject* Entry,int B)
		{
			FPhysicalMember M;
			M.Bone=B;
			const auto& Frame=Rig.Bones[B].Frame;
			M.Id=Frame.Name.ToString();
			if (Entry)
			{
				if (!Only(*Entry,{TEXT("id"),TEXT("bone"),TEXT("site"),TEXT("region"),TEXT("axes")})) return false;
				if (!Entry->TryGetStringField(TEXT("id"),M.Id) || M.Id.IsEmpty()) return Bad(TEXT("id"),TEXT("Supply a stable member id."));
				if (Entry->HasField(TEXT("site")))
				{
					const auto* A=Entry->TryGetStringField(TEXT("site"),M.Site)?Def.Sites.Find(M.Site):nullptr;
					if (!A || A->Bone!=B) return Bad(TEXT("site"),TEXT("Select a site on this member's bone."));
				}
				if (Entry->HasField(TEXT("region")))
				{
					const auto* A=Entry->TryGetStringField(TEXT("region"),M.Region)?Def.Regions.Find(M.Region):nullptr;
					if (!A || A->Bone!=B || !M.Site.IsEmpty()) return Bad(TEXT("region"),TEXT("Select either a region on the member's body or a site."));
				}
			}
			if (Used.Contains(M.Id)) return Bad(TEXT("id"),TEXT("Duplicate member id in this set."));
			Used.Add(M.Id);
			if (Entry && Entry->HasField(TEXT("axes")))
			{
				Path.Add(TEXT("axes"));
				const auto Map=Child(*Entry,TEXT("axes"));
				if (!Map) return Bad(nullptr,TEXT("Map each motion name to a signed scalar such as +angle."));
				for (const auto& KV:Map->Values)
				{
					FString Label;
					if (KV.Key.IsEmpty() || !KV.Value->TryGetString(Label) || Label.Len()<2 || (Label[0]!='+' && Label[0]!='-'))
						return Bad(*KV.Key,TEXT("Supply an explicit + or - and an available local scalar."));
					const auto Field=Label.Mid(1);
					bool Found=false;
					for (int C=0;C<int(EJointComponent::ScaleX);++C)
					{
						const auto Component=EJointComponent(C);
						const bool Tangent=Frame.Rotation==EJointRotation::Orientation && Component>=EJointComponent::RotX && Component<=EJointComponent::RotZ;
						if (Component!=EJointComponent::Orientation && (Frame.IsOpen(Component)||Tangent) && Field==ComponentName(Component).ToString()) Found=true;
					}
					if (!Found) return Bad(*KV.Key,FString::Printf(TEXT("No such open axis on %s."),*Frame.Name.ToString()));
					M.Axes.Add(UaiJson::Name(KV.Key),FPhysicalMember::FAxisMap{Field,Label[0]=='+'?1.:-1.});
				}
				Path.Pop();
			}
			else
			{
				for (int I:Def.ByBone[B])
				{
					const auto Key=ComponentName(Def.Coordinates[I].Component).ToString();
					M.Axes.Add(Key,FPhysicalMember::FAxisMap{Key,1.});
				}
			}
			Set.Members.Add(MoveTemp(M));
			return true;
		};
		const TArray<TSharedPtr<FJsonValue>>* Items=nullptr;
		if (O.HasField(TEXT("members")))
		{
			Path.Add(TEXT("members"));
			if (!O.TryGetArrayField(TEXT("members"),Items)) return Bad(nullptr,TEXT("Expected an array of members."));
			for (int I=0;I<Items->Num();++I)
			{
				Path.Add(FString::FromInt(I));
				const FObject* Item=nullptr;
				if (!(*Items)[I]->TryGetObject(Item)) return Bad(nullptr,TEXT("Expected {id,bone,axes?}."));
				int B;
				if (!PickBone(**Item,TEXT("bone"),B) || !Add(Item->Get(),B)) return false;
				Path.Pop();
			}
			Path.Pop();
		}
		else if (const auto Chain=Child(O,TEXT("chain")))
		{
			Path.Add(TEXT("chain"));
			int Head,Tail;
			if (!Only(*Chain,{TEXT("from"),TEXT("to")}) || !PickBone(*Chain,TEXT("from"),Head) || !PickBone(*Chain,TEXT("to"),Tail)) return false;
			TArray<int> Bones;
			while (Tail>=0 && Tail!=Head) { Bones.Add(Tail); Tail=Rig.Bones[Tail].Parent; }
			if (Tail<0) return Bad(TEXT("to"),TEXT("The chain must descend from 'from' through actual parent links."));
			Bones.Add(Head);
			for (int I=Bones.Num()-1;I>=0;--I) if (!Add(nullptr,Bones[I])) return false;
			Path.Pop();
		}
		else if (const auto Branch=Child(O,TEXT("branch")))
		{
			Path.Add(TEXT("branch"));
			int Root;
			if (!Only(*Branch,{TEXT("root"),TEXT("exclude")}) || !PickBone(*Branch,TEXT("root"),Root)) return false;
			TSet<int> Skip,Included;
			if (Branch->HasField(TEXT("exclude")))
			{
				if (!Branch->TryGetArrayField(TEXT("exclude"),Items)) return Bad(TEXT("exclude"),TEXT("Expected an array of branch roots."));
				for (const auto& V:*Items)
				{
					FString N;
					const int* B=V->TryGetString(N)?Rig.IndexByName.Find(FName(*N)):nullptr;
					if (!B) return Bad(TEXT("exclude"),TEXT("Unknown excluded bone."));
					Skip.Add(*B);
				}
			}
			for (int B=Root;B<Rig.Bones.Num();++B)
				if (!Skip.Contains(B) && (B==Root || Included.Contains(Rig.Bones[B].Parent)))
				{ Included.Add(B);if (!Add(nullptr,B)) return false; }
			Path.Pop();
		}
		if (Set.Members.IsEmpty()) return Bad(nullptr,TEXT("No members resolved."));
		if (O.HasField(TEXT("symmetry")))
		{
			Path.Add(TEXT("symmetry"));
			if (!O.TryGetArrayField(TEXT("symmetry"),Items)) return Bad(nullptr,TEXT("Expected explicit member pairs and row-major orthogonal bases."));
			for (int I=0;I<Items->Num();++I)
			{
				Path.Add(FString::FromInt(I));
				const FObject* Entry=nullptr;
				if (!(*Items)[I]->TryGetObject(Entry)) return Bad(nullptr,TEXT("Expected a symmetry mapping."));
				const auto& Map=**Entry;
				if (!Only(Map,{TEXT("a"),TEXT("b"),TEXT("basis")})) return false;
				auto& Pair=Set.Mirrors.AddDefaulted_GetRef();
				if (!Map.TryGetStringField(TEXT("a"),Pair.A) || !Used.Contains(Pair.A)) return Bad(TEXT("a"),TEXT("Unknown source member."));
				if (!Map.TryGetStringField(TEXT("b"),Pair.B) || !Used.Contains(Pair.B) || Pair.B==Pair.A) return Bad(TEXT("b"),TEXT("Select a distinct destination member."));
				double V[9];
				if (!Values(Map,TEXT("basis"),V,9)) return Bad(TEXT("basis"),TEXT("Expected 9 finite entries in row order."));
				for (int K=0;K<3;++K)
				{
					Pair.Row[K]=FVector(V[3*K],V[3*K+1],V[3*K+2]);
					for (int L=0;L<=K;++L)
						if (FMath::Abs((Pair.Row[K]|Pair.Row[L])-(L==K?1.:0.))>1.e-6) return Bad(TEXT("basis"),TEXT("Use orthogonal unit rows. Reflection is allowed."));
				}
				Pair.Determinant=(Pair.Row[0]^Pair.Row[1])|Pair.Row[2];
				Path.Pop();
			}
			Path.Pop();
		}
		Def.Sets.Add(Id,MoveTemp(Set));
		return true;
	}
	bool LoadCase(const FString& Id,const FJsonObject& O)
	{
		if (!Only(O,{TEXT("down"),TEXT("pose"),TEXT("payloads")})) return false;
		auto& Case=Def.Samples.AddDefaulted_GetRef();
		Case.Id=Id;
		if (O.HasField(TEXT("down")) && (!Vector(O,TEXT("down"),Case.Down) || !Case.Down.Normalize(1.e-24)))
			return Bad(TEXT("down"),TEXT("Supply a nonzero gravity direction in the reference component."));
		if (O.HasField(TEXT("pose")))
		{
			auto Map=Child(O,TEXT("pose"));
			if (!Map) return Bad(TEXT("pose"),TEXT("Use declared coordinates in degrees or cm."));
			Path.Add(TEXT("pose"));
			for (const auto& KV:Map->Values)
			{
				const auto* I=Def.Index.Find(UaiJson::Name(KV.Key));
				double Q=0.;
				if (!I || !Number(*Map,*KV.Key,Q)) return Bad(*KV.Key,TEXT("Choose a declared coordinate and a finite sample value."));
				Case.Coordinates.Add(*I,Q*Def.Coordinates[*I].ToSI());
			}
			Path.Pop();
		}
		if (O.HasField(TEXT("payloads")))
		{
			auto Map=Child(O,TEXT("payloads"));
			if (!Map) return Bad(TEXT("payloads"),TEXT("Use one named entry per additional load."));
			Path.Add(TEXT("payloads"));
			TArray<FString> Names;
			UaiJson::GetKeys(Map->Values, Names);
			Names.Sort();
			for (const auto& Name:Names)
			{
				Path.Add(Name);
				auto Load=Child(*Map,*Name);
				if (!Load || Name.IsEmpty() || Def.Bodies.ContainsByPredicate([&](const FBody& B){return B.Id==Name;}))
					return Bad(nullptr,TEXT("Name a distinct test weight. Bodies already count once."));
				if (!Only(*Load,{TEXT("bone"),TEXT("com_cm"),TEXT("mass_kg")})) return false;
				FString Bone;
				double Kg=0.;
				FVector Center;
				if (!Load->TryGetStringField(TEXT("bone"),Bone) || !Rig.IndexByName.Contains(FName(*Bone))) return Bad(TEXT("bone"),TEXT("Choose an attachment bone."));
				if (!Vector(*Load,TEXT("com_cm"),Center)) return Bad(TEXT("com_cm"),TEXT("Use a bone-local center in cm."));
				if (!Number(*Load,TEXT("mass_kg"),Kg) || Kg<=0.) return Bad(TEXT("mass_kg"),TEXT("Supply a positive point mass in kg."));
				Case.Payloads.Add({Rig.IndexByName.FindChecked(FName(*Bone)),Kg,Center*.01});
				Path.Pop();
			}
			Path.Pop();
		}
		return true;
	}

	bool Read(const FJsonObject& Fields)
	{
		auto Block=Child(Fields,TEXT("physics"));
		Path={TEXT("physics")};
		if (!Block) return Bad(nullptr,TEXT("Expected a physical definition object."));
		if (!Only(*Block,{TEXT("bodies"),TEXT("profiles"),TEXT("joints"),TEXT("actuators"),TEXT("elements"),TEXT("task_response"),TEXT("sizing"),TEXT("load_cases"),TEXT("sites"),TEXT("regions"),TEXT("layers"),TEXT("sets"),TEXT("posture"),TEXT("provenance")})) return false;
		if (Block->HasField(TEXT("sizing")))
		{
			Path.Add(TEXT("sizing"));
			const auto T=Child(*Block,TEXT("sizing"));
			if (!T) return Bad(nullptr,TEXT("Expected an object with finite sizing parameters."));
			if (!Only(*T,{TEXT("density_kg_m3"),TEXT("support_g"),TEXT("frequency_hz"),TEXT("damping_ratio")})) return false;
			auto& A=Def.Sizing.Emplace();
			if (!Number(*T,TEXT("density_kg_m3"),A.Density,true) || A.Density<=0.) return Bad(TEXT("density_kg_m3"),TEXT("Supply a positive fallback solid density."));
			if (!Number(*T,TEXT("support_g"),A.SupportG,true) || A.SupportG<0.) return Bad(TEXT("support_g"),TEXT("Supply nonnegative load capacity in reference gravities. Zero leaves inferred joints unpowered."));
			if (!Number(*T,TEXT("frequency_hz"),A.Frequency,true) || A.Frequency<=0.) return Bad(TEXT("frequency_hz"),TEXT("Expected positive response frequency."));
			if (!Number(*T,TEXT("damping_ratio"),A.Damping,true) || A.Damping<0.) return Bad(TEXT("damping_ratio"),TEXT("Expected nonnegative damping ratio."));
			Path.Pop();
		}
		Def.ByBone.SetNum(Rig.Bones.Num());
		Def.BodiesByBone.SetNum(Rig.Bones.Num());
		auto Map=[&](const TCHAR* Key, auto ReadEntry)
		{
			if (!Block->HasField(Key)) return true;
			auto Entries=Child(*Block,Key);
			if (!Entries) return Bad(Key,TEXT("Expected a named map."));
			TArray<FString> Keys;
			UaiJson::GetKeys(Entries->Values, Keys);
			Keys.Sort();
			for (const FString& Id : Keys)
			{
				Path={TEXT("physics"), Key, Id};
				const auto Row=Child(*Entries,*Id);
				if (!Row || Id.IsEmpty()) return Bad(nullptr,TEXT("Expected a named object."));
				if (!(this->*ReadEntry)(Id,*Row)) return false;
			}
			Path={TEXT("physics")};
			return true;
		};
		if (!Map(TEXT("task_response"),&FReader::TaskResponse) ||
			!Map(TEXT("bodies"),&FReader::Body) || !Map(TEXT("profiles"),&FReader::Profile) ||
			!Map(TEXT("joints"),&FReader::Joint) || !Map(TEXT("elements"),&FReader::Elastic) || !Map(TEXT("actuators"),&FReader::Actuator)) return false;
		if (!Map(TEXT("load_cases"),&FReader::LoadCase)) return false;
		if (!Map(TEXT("sites"),&FReader::Site) || !Map(TEXT("regions"),&FReader::Region) ||
			!ReadLayers(*Block,Def,Issue) ||
			!Map(TEXT("sets"),&FReader::MemberSet) || !Map(TEXT("posture"),&FReader::Posture) ||
			!Map(TEXT("provenance"),&FReader::SourceTag)) return false;
		Def.Provenance=Child(*Block,TEXT("provenance"));
		Def.DrivesByCoordinate.SetNum(Def.Coordinates.Num());
		for (int32 I=0;I<Def.Actuators.Num();++I)
		{
			const FActuator& A=Def.Actuators[I];
			if (!A.Group.IsEmpty()) Def.DriveGroups.FindOrAdd(A.Group).Add(I);
			for (const FGear& G:A.Gears) Def.DrivesByCoordinate[G.Coordinate].Add(I);
		}
		return true;
	}
};
}

bool UsesSkin(const FJsonObject& Body)
{
	FString Surface;
	if (Body.TryGetStringField(TEXT("surface"),Surface)) return Surface==TEXT("mesh");
	FString Source;
	Body.TryGetStringField(TEXT("source"),Source);
	return !Body.HasField(TEXT("shapes")) && (Source.IsEmpty() || Source==TEXT("native"));
}

bool CompileDefinition(const FJsonObject& Fields, const USkeletalMesh* Mesh, FCompiledSkeletonDefinition& Skeleton, AssetEdit::FIssue& Issue)
{
	TSharedRef<FDefinition> Result=MakeShared<FDefinition>();
	DefinitionInput::FReader Reader{Skeleton,Issue,*Result,Mesh,{},{},{}};
	if (!Reader.Read(Fields)) return false;
	Skeleton.Physical=Result;
	return true;
}
}
