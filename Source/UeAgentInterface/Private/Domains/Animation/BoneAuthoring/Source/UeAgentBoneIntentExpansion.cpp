#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationInput.h"
#include "UeAgentAssetSearchText.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalDefinition.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"

namespace UE::UAI::BoneAuthoring::Source
{
namespace Intent
{
using namespace Dynamics;
using namespace Input;

static FString String(const FNode& N) { return N.Text()?N.Value->AsString():FString(); }
static TArray<FValue> Vector(const FVector& V)
{
	return {MakeShared<FJsonValueNumber>(V.X),MakeShared<FJsonValueNumber>(V.Y),MakeShared<FJsonValueNumber>(V.Z)};
}
static void Frame(FJsonObject& D,const FNamedSite& Site)
{
	const FQuat Q=Site.Local.GetRotation();
	auto F=MakeShared<FJsonObject>();
	F->SetArrayField(TEXT("translation_cm"),Vector(Site.Local.GetTranslation()*100.));
	F->SetArrayField(TEXT("rotation_xyzw"),{MakeShared<FJsonValueNumber>(Q.X),MakeShared<FJsonValueNumber>(Q.Y),
		MakeShared<FJsonValueNumber>(Q.Z),MakeShared<FJsonValueNumber>(Q.W)});
	D.SetObjectField(TEXT("frame"),F);
}
static const TMap<FString,EPhysicalKind> Kinds={
	{TEXT("local_axis"),EPhysicalKind::LocalAxis},{TEXT("surface_gap"),EPhysicalKind::SurfaceGap},
	{TEXT("region_gap"),EPhysicalKind::RegionGap},{TEXT("inside"),EPhysicalKind::Inside},
	{TEXT("aim"),EPhysicalKind::Aim},{TEXT("relative_velocity"),EPhysicalKind::RelativeVelocity},
	{TEXT("relative_spin"),EPhysicalKind::RelativeSpin},{TEXT("force"),EPhysicalKind::Force},
	{TEXT("torque"),EPhysicalKind::Torque},{TEXT("motor_fraction"),EPhysicalKind::MotorFraction}
};

struct FExpansion
{
	FSourceValidator& V;
	FSourceValidator::FExpanded& Meta;
	const FNode& Source;
	FObject Output;
	const FCompiledSkeletonDefinition* Profile=nullptr;

	const FCompiledSkeletonDefinition* Definition(const FNode& Role,bool RequirePhysical=true)
	{
		return V.ProfileFor(Role,RequirePhysical);
	}
	bool Place(const FNode& N,FJsonObject& Target,const FCompiledSkeletonDefinition& Tree,FString& Site,
		FString& Region,int& Index)
	{
		const auto& Def=*Tree.Physical;
		if (!Site.IsEmpty())
		{
			const auto* S=Def.Sites.Find(Site);
			if (!S) return V.Fail(N.At(TEXT("site")),TEXT("Unknown local site: ")+Site);
			Frame(Target,*S);
			Index=S->Bone;
		}
		if (!Region.IsEmpty())
		{
			const auto* R=Def.Regions.Find(Region);
			if (!R) return V.Fail(N.At(TEXT("region")),TEXT("Unknown surface region: ")+Region);
			Index=R->Bone;
		}
		if (!Tree.Bones.IsValidIndex(Index)) return V.Fail(N.At(TEXT("bone")),TEXT("Choose an existing native bone or named source."));
		Target.SetStringField(TEXT("bone"),Tree.Bones[Index].Frame.Name.ToString());
		return true;
	}
	bool Reference(const FNode& Ref,FJsonObject& Target,FPhysicalChannel& Spec)
	{
		if (!Ref.Value) return true;
		if (!Ref.At(TEXT("site")).Value && !Ref.At(TEXT("region")).Value) return true;
		if (!V.Fields(Ref,{TEXT("binding"),TEXT("site"),TEXT("region")})) return false;
		Spec.OtherRegion=String(Ref.At(TEXT("region")));
		Spec.OtherSite=String(Ref.At(TEXT("site")));
		if (Spec.OtherSite.IsEmpty()==Spec.OtherRegion.IsEmpty()) return V.Fail(Ref,TEXT("Use a named site or a named region."));
		auto Name=String(Ref.At(TEXT("binding")));
		if (Name.IsEmpty()) Name=Source.Key.Last();
		const bool Local=Name==Source.Key.Last();
		const auto* Tree=Local?Profile:Definition(V.Authoring.At(Name));
		if (!Tree) return false;
		auto R=MakeShared<FJsonObject>();
		R->SetStringField(TEXT("binding"),Name);
		int Index=INDEX_NONE;
		if (!Place(Ref,*R,*Tree,Spec.OtherSite,Spec.OtherRegion,Index)) return false;
		Target.SetObjectField(TEXT("reference"),R);
		return true;
	}
	// Preserve author units and timing through the ordinary single channel
	// compiler. Scalar channels occupy only X of its vector storage.
	bool ScalarCurve(const FNode& S,FObject& Result,bool Fraction)
	{
		auto A=S.At(TEXT("actions"));
		if (!V.Map(A,true)) return false;
		auto Actions=MakeShared<FJsonObject>();
		for (const auto& P:A.Object()->Values)
		{
			auto Action=A.At(UaiJson::Name(P.Key)), Key=Action.At(TEXT("keys"));
			if (!Action.Object() || !Key.Value || Key.Value->Type!=EJson::Array) return V.Fail(Key,TEXT("Provide ordered scalar keys."));
			auto Copy=MakeShared<FJsonObject>(*Action.Object());
			TArray<FValue> Values;
			for (int I=0;I<Key.Value->AsArray().Num();++I)
			{
				const auto K=Key.At(I), X=K.At(TEXT("value"));
				if (!X.Number() || (Fraction && FMath::Abs(X.Value->AsNumber())>1.))
					return V.Fail(X,Fraction?TEXT("Use a signed fraction in [-1,1]."):TEXT("Use a finite scalar in the axis units."));
				auto One=MakeShared<FJsonObject>(*K.Object());
				One->SetArrayField(TEXT("value"),Vector({X.Value->AsNumber(),0.,0.}));
				Values.Add(MakeShared<FJsonValueObject>(One));
			}
			auto H=Action.At(TEXT("handoff"));
			if (H.Object() && H.At(TEXT("velocity")).Number())
			{
				auto Carrier=MakeShared<FJsonObject>(*H.Object());
				Carrier->SetArrayField(TEXT("velocity"),Vector({H.At(TEXT("velocity")).Value->AsNumber(),0.,0.}));
				Copy->SetObjectField(TEXT("handoff"),Carrier);
			}
			Copy->SetArrayField(TEXT("keys"),MoveTemp(Values));
			Actions->SetObjectField(P.Key,Copy);
		}
		Result=MakeShared<FJsonObject>(*S.Object());
		Result->SetObjectField(TEXT("actions"),Actions);
		return true;
	}
	bool Channel(const FNode& Rel,const FNode& Patch,FJsonObject& T,FPhysicalChannel& Spec)
	{
		auto C=MakeShared<FJsonObject>();
		auto Active=Rel.At(TEXT("active")), Change=Patch.At(TEXT("active"));
		if (!V.Map(Active,true) || !V.Map(Change)) return false;
		auto Spans=MakeShared<FJsonObject>();
		for (const auto& A:{Active,Change}) if (A.Object())
		for (const auto& P:A.Object()->Values)
		{
			if (!Spec.Scalar()) Spans->SetField(P.Key,P.Value);
			else
			{
				FObject Span;
				if (!ScalarCurve(A.At(UaiJson::Name(P.Key)),Span,Spec.Kind==EPhysicalKind::MotorFraction)) return false;
				Spans->SetObjectField(P.Key,Span);
			}
		}
		C->SetObjectField(TEXT("active"),Spans);
		const FNode Weight=Patch.At(TEXT("weight")).Value?Patch.At(TEXT("weight")):Rel.At(TEXT("weight"));
		if (Weight.Value)
		{
			if (!Weight.Number() || Weight.Value->AsNumber()<=0.) return V.Fail(Weight,TEXT("Use a positive weight."));
			C->SetField(TEXT("weight"),Weight.Value);
		}
		if (Spec.Scalar()) C->SetArrayField(TEXT("axes"),{MakeShared<FJsonValueString>(TEXT("x"))});
		else if (auto Axes=Rel.At(TEXT("axes"));Axes.Value) C->SetField(TEXT("axes"),Axes.Value);
		T.SetObjectField(TEXT("position"),C);
		return true;
	}
	bool Axis(const FNode& Field,int Bone,const FPhysicalMember* M,FPhysicalChannel& Spec,bool Probe=false)
	{
		auto Key=String(Field);
		if (Key.IsEmpty()) return V.Fail(Field,TEXT("Name one local coordinate or set alias."));
		if (M)
		{
			auto* A=M->Axes.Find(Key);
			if (!A)
			{
				TArray<FString> Names; M->Axes.GetKeys(Names);
				return V.Fail(Field,TEXT("Axis unavailable for ")+M->Id+TEXT(". Choose ")+FString::Join(Names,TEXT(", ")));
			}
			Spec.Sign=A->Sign;
			Key=A->Name;
		}
		else if (Key.StartsWith(TEXT("-")) || Key.StartsWith(TEXT("+")))
		{
			if (Key[0]=='-') Spec.Sign=-1.;
			Key=Key.Mid(1);
		}
		const auto& F=Profile->Bones[Bone].Frame;
		for (int I=0;I<int(EJointComponent::ScaleX);++I)
		{
			auto Part=EJointComponent(I);
			const bool Ball=F.Rotation==EJointRotation::Orientation && Part>=EJointComponent::RotX && Part<=EJointComponent::RotZ;
			if (Key!=ComponentName(Part).ToString() || Part==EJointComponent::Orientation || (!F.IsOpen(Part)&&!Ball)) continue;
			Spec.Coordinate=F.Name.ToString()+TEXT(".")+Key;
			Spec.Linear=Part>=EJointComponent::SlideX && Part<=EJointComponent::SlideZ;
			return true;
		}
		return !Probe && V.Fail(Field,TEXT("Unknown or fixed scalar on ")+F.Name.ToString());
	}
	bool Parse(const FNode& Rel,const FNode& Patch,int Bone,const FPhysicalMember* Member,FPhysicalChannel& Spec)
	{
		const auto K=Rel.At(TEXT("kind"));
		const auto* Kind=Kinds.Find(String(K));
		if (!Kind) return V.Fail(K,TEXT("Choose local_axis, surface_gap, region_gap, inside, aim, relative_velocity, relative_spin, force, torque or motor_fraction."));
		Spec.Kind=*Kind;
		if (!V.Fields(Rel,{TEXT("kind"),TEXT("axis"),TEXT("axes"),TEXT("basis"),TEXT("radius_cm"),TEXT("min_cm"),TEXT("max_cm"),
			TEXT("actuator"),TEXT("weight"),TEXT("active")})) return false;
		auto A=Patch.At(TEXT("axis")).Value?Patch.At(TEXT("axis")):Rel.At(TEXT("axis"));
		auto Size=Rel.At(TEXT("radius_cm")),Lo=Rel.At(TEXT("min_cm")),Hi=Rel.At(TEXT("max_cm"));
		auto Motor=Rel.At(TEXT("actuator")), Basis=Rel.At(TEXT("basis"));
		if (Spec.Scalar() && Rel.At(TEXT("axes")).Value) return V.Fail(Rel.At(TEXT("axes")),TEXT("Scalar requests have one coordinate."));
		if (Spec.Kind!=EPhysicalKind::Inside && (Size.Value||Lo.Value||Hi.Value)) return V.Fail(Rel,TEXT("Only inside has bounds."));
		if (Spec.Kind!=EPhysicalKind::MotorFraction && Motor.Value) return V.Fail(Motor,TEXT("Use drive_group to restrict motion requests."));
		if (!Spec.Effort() && Basis.Value) return V.Fail(Basis,TEXT("Only force or torque takes a load basis."));
		if (Spec.Kind==EPhysicalKind::LocalAxis) return Axis(A,Bone,Member,Spec);
		if (A.Value && Spec.Kind!=EPhysicalKind::Aim) return V.Fail(A,TEXT("axis selects a local scalar or an aim vector."));
		if (Spec.Kind==EPhysicalKind::MotorFraction) Spec.Actuator=String(Motor);
		if (Spec.Kind==EPhysicalKind::Aim && A.Value)
		{
			if (!V.Values(A,3,&Spec.Axis.X)) return false;
			if (!Spec.Axis.Normalize()) return V.Fail(A,TEXT("Use a nonzero direction in site space."));
		}
		if (Spec.Kind==EPhysicalKind::Inside)
		{
			if (Size.Value)
			{
				if (Lo.Value||Hi.Value||!Size.Number()||Size.Value->AsNumber()<=0.) return V.Fail(Size,TEXT("Use one positive radius or a box."));
				Spec.Radius=.01*Size.Value->AsNumber();
			}
			else
			{
				if (!V.Values(Lo,3,&Spec.Min.X) || !V.Values(Hi,3,&Spec.Max.X)) return false;
				for (int I=0;I<3;++I) if (Spec.Min[I]>Spec.Max[I]) return V.Fail(Hi.At(I),TEXT("The upper bound must include the lower bound."));
				Spec.Min*=.01;Spec.Max*=.01;
			}
		}
		if (Basis.Value)
		{
			if (Basis.Named({TEXT("site")})) Spec.Basis=ELoadBasis::Site;
			else if (Basis.Named({TEXT("surface")})) Spec.Basis=ELoadBasis::Surface;
			else if (!Basis.Named({TEXT("reference")})) return V.Fail(Basis,TEXT("Choose reference, site or surface."));
		}
		return true;
	}
	bool Add(const FNode& N)
	{
		const auto& Name=N.Key.Last();
		auto Rel=N.At(TEXT("relation")), Ref=N.At(TEXT("reference")), Set=N.At(TEXT("set"));
		const bool Named=Set.Value || N.At(TEXT("site")).Value || N.At(TEXT("region")).Value;
		if (!Rel.Value && !Named && !Ref.At(TEXT("site")).Value && !Ref.At(TEXT("region")).Value && !N.At(TEXT("overrides")).Value)
		{Output->SetField(Name,N.Value);return true;}
		if (!Profile) Profile=Definition(Source);
		if (!Profile) return false;
		const auto& Def=*Profile->Physical;
		auto Exceptions=N.At(TEXT("overrides"));
		if (!V.Map(Exceptions) || !N.Object()) return false;
		const bool Motor=Rel.At(TEXT("kind")).Named({TEXT("motor_fraction")});
		if (Rel.Value && (N.At(TEXT("position")).Value || N.At(TEXT("orientation")).Value ||
		                  N.At(TEXT("transform")).Value || N.At(TEXT("scale")).Value))
			return V.Fail(Rel,TEXT("Use a separate target for a second request."));
		if (Motor && (Ref.Value || Named || N.At(TEXT("frame")).Value || N.At(TEXT("bone")).Value))
			return V.Fail(Rel,TEXT("motor_fraction selects its own actuator. Omit the spatial source and reference."));
		if (Named && N.At(TEXT("frame")).Value) return V.Fail(N.At(TEXT("frame")),TEXT("Use the selected member frame once."));
		const FMemberSet* Group=Set.Text()?Def.Sets.Find(String(Set)):nullptr;
		if (Set.Value && !Group) return V.Fail(Set,TEXT("Select a member set from this skeleton definition."));
		if (!Motor && int(Set.Value.IsValid())+int(N.At(TEXT("site")).Value.IsValid())+int(N.At(TEXT("region")).Value.IsValid())+
			int(N.At(TEXT("bone")).Value.IsValid())!=1) return V.Fail(N,TEXT("Use one bone, site, region or set."));
		if (Exceptions.Object()) for (const auto& E:Exceptions.Object()->Values)
			if (!Group || !Group->Members.ContainsByPredicate([&](const auto& M){return M.Id==UaiJson::Name(E.Key);}))
				return V.Fail(Exceptions.At(UaiJson::Name(E.Key)),TEXT("Not a member of this set."));
		TArray<TSharedPtr<FPhysicalChannel>> Shared;
		bool Explicit=false;
		double Total=0.;
		int Unit=-1;
		for (int I=0;I<(Group?Group->Members.Num():1);++I)
		{
			const auto* M=Group?&Group->Members[I]:nullptr;
			auto Id=M?Name+TEXT("[")+M->Id+TEXT("]"):Name;
			auto Patch=M?Exceptions.At(M->Id):FNode{};
			if (Patch.Value)
			{
				if (!V.Fields(Patch,{TEXT("axis"),TEXT("weight"),TEXT("active"),TEXT("drive_group"),TEXT("omit")})) return false;
				const auto Omit=Patch.At(TEXT("omit"));
				if (Omit.Value)
				{
					if (Omit.Value->Type!=EJson::Boolean || !Omit.Value->AsBool() || Patch.Object()->Values.Num()!=1)
						return V.Fail(Omit,TEXT("omit:true excludes this member and takes no other override."));
					continue;
				}
			}
			if (Output->HasField(Id) || (Group && Source.At(TEXT("targets")).At(Id).Value))
				return V.Fail(N,TEXT("Expanded member collides with another target name: ")+Id);
			auto Spec=MakeShared<FPhysicalChannel>();
			auto T=MakeShared<FJsonObject>(*N.Object());
			for (auto* Key:{TEXT("set"),TEXT("site"),TEXT("region"),TEXT("overrides"),TEXT("relation")}) T->RemoveField(Key);
			if (auto D=Patch.At(TEXT("drive_group"));D.Value) T->SetField(TEXT("drive_group"),D.Value);
			Spec->Name=Name;
			if (M) Spec->Member=M->Id;
			Spec->Site=M?M->Site:String(N.At(TEXT("site")));
			Spec->Region=M?M->Region:String(N.At(TEXT("region")));
			int Bone=M?M->Bone:Profile->IndexByName.FindRef(FName(*String(N.At(TEXT("bone")))),INDEX_NONE);
			if (Motor)
			{
				const auto Key=String(Rel.At(TEXT("actuator")));
				const auto* A=Def.Actuators.FindByPredicate([&](const auto& X){return X.Id==Key;});
				if (!A || A->Gears.IsEmpty()) return V.Fail(Rel.At(TEXT("actuator")),TEXT("Choose a declared actuator on this binding."));
				Bone=Def.Coordinates[A->Gears[0].Coordinate].Bone;
			}
			if (!Place(N,*T,*Profile,Spec->Site,Spec->Region,Bone) || !Reference(Ref,*T,*Spec)) return false;
			if (Rel.Value)
			{
				if (!Parse(Rel,Patch,Bone,M,*Spec) || !Channel(Rel,Patch,*T,*Spec)) return false;
				if ((Spec->Gap() || Spec->Basis==ELoadBasis::Surface) && !Ref.At(TEXT("binding")).Value && Spec->OtherRegion.IsEmpty() && Spec->OtherSite.IsEmpty())
					return V.Fail(Ref,TEXT("Choose the binding or material surface to observe."));
				if (Spec->Kind==EPhysicalKind::RegionGap && Spec->OtherRegion.IsEmpty() && Spec->Region.IsEmpty())
					return V.Fail(Rel,TEXT("Choose a source region or a reference region."));
				if (Spec->Kind==EPhysicalKind::LocalAxis)
				{
					if (Ref.Value) return V.Fail(Ref,TEXT("A local coordinate is already relative to its joint."));
					if (Unit>=0 && Unit!=int(Spec->Linear)) return V.Fail(Rel.At(TEXT("axis")),TEXT("Separate linear and angular aliases. Incompatible member: ")+Spec->Member);
					Unit=int(Spec->Linear);
				}
				if (Spec->Effort() && Group)
				{
					if (auto W=Patch.At(TEXT("weight")); W.Number()) {Explicit=true;Spec->Share=W.Value->AsNumber();}
					Total+=Spec->Share;
					Shared.Add(Spec);
				}
			}
			else if (Patch.Value)
			{
				for (auto* Key:{TEXT("position"),TEXT("orientation"),TEXT("scale"),TEXT("transform")})
				{
					const auto C=N.At(Key);
					if (!C.Object()) continue;
					auto Modified=MakeShared<FJsonObject>(*C.Object());
					if (auto W=Patch.At(TEXT("weight")); W.Value) Modified->SetField(TEXT("weight"),W.Value);
					if (auto A=Patch.At(TEXT("active")); A.Object())
					{
						auto Base=C.At(TEXT("active")).Object();
						auto Spans=Base?MakeShared<FJsonObject>(*Base):MakeShared<FJsonObject>();
						for (const auto& KV:A.Object()->Values) Spans->SetField(KV.Key,KV.Value);
						Modified->SetObjectField(TEXT("active"),Spans);
					}
					if (Patch.At(TEXT("axis")).Value) return V.Fail(Patch.At(TEXT("axis")),TEXT("Use relation.local_axis to override a signed axis."));
					T->SetObjectField(Key,Modified);
				}
			}
			Output->SetObjectField(Id,T);
			Meta.Add(Id,Spec);
		}
		for (auto& S:Shared) {S->Share/=Total;S->ShareByArea=!Explicit;}
		return true;
	}
};
}

bool FSourceValidator::IntentOptions(const FNode& Row,const FString& Filter,FIntentOption Emit)
{
	using namespace Dynamics;
	if (!Row.At(TEXT("skeleton_definition")).Value) return true;
	FExpanded Meta;
	Intent::FExpansion Probe{*this,Meta,Row,nullptr};
	Probe.Profile=Probe.Definition(Row,false);
	if (!Probe.Profile) return false;
	if (!Probe.Profile->Physical) return true;
	const auto& Def=*Probe.Profile->Physical;
	const UE::UAI::FAssetSearchText SearchText(Filter);
	auto Matches=[&](const FString& Name,const TCHAR* Kind){ return SearchText.Matches(Name) || SearchText.Equals(Kind); };
	for (const auto& Group:Def.Sets)
	{
		const auto& Members=Group.Value.Members;
		if (Members.IsEmpty()) continue;
		for (const auto& Pair:Members[0].Axes)
		{
			const auto& Alias=Pair.Key;
			if (!Matches(Group.Key,TEXT("local_axis")) && !SearchText.Matches(Alias)) continue;
			const FNode Field{MakeShared<FJsonValueString>(Alias),{}};
			auto Resolved=MakeShared<FJsonObject>();
			int Unit=-1;
			for (const auto& M:Members)
			{
				Input::FPhysicalChannel Spec;
				if (!M.Axes.Contains(Alias) || !Probe.Axis(Field,M.Bone,&M,Spec,true) ||
					(Unit>=0 && Unit!=int(Spec.Linear))) break;
				Unit=int(Spec.Linear);
				Resolved->SetStringField(M.Id,(Spec.Sign<0.?TEXT("-"):TEXT("+"))+Spec.Coordinate);
			}
			if (Resolved->Values.Num()==Members.Num()) Emit(TEXT("set"),Group.Key,Alias,Unit?TEXT("cm"):TEXT("deg"),Resolved);
		}
	}
	for (const auto& Site:Def.Sites)
		if (Matches(Site.Key,TEXT("site"))) Emit(TEXT("site"),Site.Key,{},TEXT("cm/s"),nullptr);
	for (const auto& Region:Def.Regions)
		if (Matches(Region.Key,TEXT("region")) && Region.Value.Surface && Region.Value.Surface->Problem.IsEmpty())
			Emit(TEXT("region"),Region.Key,{},TEXT("cm/s"),nullptr);
	for (const auto& Motor:Def.Actuators)
		if (!Motor.Gears.IsEmpty() && Matches(Motor.Id,TEXT("motor_fraction")))
			Emit(TEXT("actuator"),Motor.Id,{},TEXT("fraction"),nullptr);
	return true;
}

bool FSourceValidator::ExpandTargets(FNode& Row,FExpanded& Expanded)
{
	const auto TargetsNode=Row.At(TEXT("targets"));
	if (!TargetsNode.Object()) return true;
	auto Fields=MakeShared<FJsonObject>();
	Intent::FExpansion Builder{*this,Expanded,Row,Fields};
	for (const auto& P:TargetsNode.Object()->Values) if (!Builder.Add(TargetsNode.At(UaiJson::Name(P.Key)))) return false;
	// The IK layer consumes two residuals. Both projections point at the same
	// authored actions. Never split the spatial knots or their passage times.
	bool HasTransform = false;
	for (auto& Pair : Fields->Values)
	{
		const FNode Target{Pair.Value, TargetsNode.At(UaiJson::Name(Pair.Key)).Key};
		const auto Rigid = Target.At(TEXT("transform"));
		if (!Rigid.Value) continue;
		if (Target.At(TEXT("position")).Value || Target.At(TEXT("orientation")).Value)
			return Fail(Rigid, TEXT("A transform already supplies position and orientation. Put independent requests on separate targets."));
		if (!this->Fields(Rigid, {TEXT("active"), TEXT("weight"), TEXT("orientation_weight"), TEXT("radius_cm")}) ||
		    !Map(Rigid.At(TEXT("active")), true)) return false;
		for (const auto* Field : {TEXT("weight"), TEXT("orientation_weight"), TEXT("radius_cm")})
			if (const auto X = Rigid.At(Field); X.Value && (!X.Number() || X.Value->AsNumber() <= 0.))
				return Fail(X, TEXT("Supply a positive finite value."));
		auto Copy = MakeShared<FJsonObject>(*Target.Object());
		for (const bool Angular : {false, true})
		{
			auto C = MakeShared<FJsonObject>();
			C->SetField(TEXT("active"), Rigid.At(TEXT("active")).Value);
			const auto Weight = Angular && Rigid.At(TEXT("orientation_weight")).Value ?
			    Rigid.At(TEXT("orientation_weight")) : Rigid.At(TEXT("weight"));
			if (Weight.Value) C->SetField(TEXT("weight"), Weight.Value);
			Copy->SetObjectField(Angular ? TEXT("orientation") : TEXT("position"), C);
		}
		Pair.Value = MakeShared<FJsonValueObject>(Copy);
		HasTransform = true;
	}
	if (HasTransform || !Expanded.IsEmpty() || Fields->Values.Num()!=TargetsNode.Object()->Values.Num())
	{
		auto Copy=MakeShared<FJsonObject>(*Row.Object());
		Copy->SetObjectField(TEXT("targets"),Fields);
		Row.Value=MakeShared<FJsonValueObject>(Copy);
	}
	return true;
}
void FSourceValidator::RemapIssue(const FExpanded& Expanded)
{
	if (Issue.Key.Num()<4 || Issue.Key[2]!=TEXT("targets")) return;
	if (Issue.Key.Num() > 4 && (Issue.Key[4] == TEXT("position") || Issue.Key[4] == TEXT("orientation")) &&
	    ModelBinding.At(TEXT("targets")).At(Issue.Key[3]).At(TEXT("transform")).Value)
		Issue.Key[4] = TEXT("transform");
	if (const auto* Spec=Expanded.Find(Issue.Key[3]))
	{
		Issue.Key[3]=(*Spec)->Name;
		if (Issue.Key.Num()>4 && (*Spec)->Kind!=Input::EPhysicalKind::Transform && Issue.Key[4]==TEXT("position"))
			Issue.Key[4]=TEXT("relation");
		if (!(*Spec)->Member.IsEmpty()) Issue.Message=(*Spec)->Member+TEXT(": ")+Issue.Message;
	}
}
} // namespace UE::UAI::BoneAuthoring::Source
