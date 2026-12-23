#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalBody.h"
#include "Components/PrimitiveComponent.h"
#include "PhysicsEngine/BodySetup.h"
#include "PhysicsEngine/BodyInstance.h"
#include "PhysicalMaterials/PhysicalMaterial.h"
#include "Dom/JsonObject.h"
#include "GameFramework/Actor.h"
#include "UeAgentAssetEdit.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
using Input::FRational;
using Input::FFrozenPose;
void FSceneSources::Capture(const FString& Alias,UObject& Object,UObject* Live)
{
	if (Observed.Contains(Alias)) return;
	Observed.Add(Alias);
	UPrimitiveComponent* Primitive=Cast<UPrimitiveComponent>(&Object);
	if (AActor* A=Cast<AActor>(&Object)) Primitive=Cast<UPrimitiveComponent>(A->GetRootComponent());
	// Object may be a duplicate in the isolated sequence player. It has
	// the timed body settings, but not the level's stationary boundaries.
	if (UseWorld && Live)
	{
		auto* Native=Cast<UPrimitiveComponent>(Live);
		if (auto* Actor=Cast<AActor>(Live)) Native=Cast<UPrimitiveComponent>(Actor->GetRootComponent());
		if (Native) Bound.Add(Native->GetPathName());
		if (!Surveyed) if (auto* World=Live->GetWorld()) Survey(*World);
	}
	const auto* Info=Requested.Find(Alias);
	if (!Info) return;
	UBodySetup* Setup=Primitive ? Primitive->GetBodySetup() : nullptr;
	if (Setup) Input::FNativePhase::Observe(Setup);
	FString Mode=TEXT("free"),Field,Why;
	(*Info)->TryGetStringField(TEXT("base"),Mode);
	FBody B;
	B.Id=Alias;
	const auto* ComponentBody=Primitive?Primitive->GetBodyInstance():nullptr;
	auto* Instance=ComponentBody?ComponentBody->GetSimplePhysicalMaterial():nullptr;
	if (Instance) Input::FNativePhase::Observe(Instance);
	if (!ReadBodyParameters(**Info,Setup,Mode==TEXT("free"),B,Field,Why,Instance))
	{
		Problems.Add(Alias,Field+TEXT(": ")+Why);
		return;
	}
	if (Primitive && B.VolumeMass && !(*Info)->HasField(TEXT("density_kg_m3")) && B.Mass>0.)
		if (const auto* Body=Primitive->GetBodyInstance(); Body && Body->IsValidBodyInstance())
		{
			const double Actual=Body->GetBodyMass();
			if (FMath::IsFinite(Actual) && Actual>0.)
			{
				B.Inertia.Diagonal*=Actual/B.Mass;
				B.Inertia.Products*=Actual/B.Mass;
				B.Mass=Actual;
				B.VolumeMass=false;
			}
		}
	Objects.Add(Alias,MoveTemp(B));
}

namespace SceneInput
{
static TSharedPtr<FJsonObject> Child(const FJsonObject& O,const TCHAR* Key)
{
	const TSharedPtr<FJsonObject>* Obj=nullptr;
	return O.TryGetObjectField(Key,Obj) ? *Obj : nullptr;
}
static bool Vector(const FJsonObject& O,const TCHAR* Key,FVector& V)
{
	if (!O.HasField(Key)) return true;
	const TArray<TSharedPtr<FJsonValue>>* A=nullptr;
	if (!O.TryGetArrayField(Key,A) || A->Num()!=3) return false;
	for (int I=0; I<3; ++I)
		if ((*A)[I]->Type!=EJson::Number || !(*A)[I]->TryGetNumber(V[I]) || !FMath::IsFinite(V[I])) return false;
	return true;
}
static FTransform Metric(FTransform T)
{
	T.SetTranslation(T.GetTranslation()*.01);
	return T;
}
}
FScene::FScene(const Input::FInputSnapshot& Source,AssetEdit::FIssue& InIssue,const FJsonObject& Document)
	: Snap(Source),Issue(InIssue),Settings(SceneInput::Child(Document,TEXT("physics_scene"))),Events(SceneInput::Child(Document,TEXT("events"))) {}
bool FScene::Bad(const FString& Alias,const TCHAR* Field,FString Reason)
{
	Issue={TEXT("animation_physics_input"),MoveTemp(Reason),{TEXT("physics_scene"),Field}};
	if (!Alias.IsEmpty()) Issue.Key.Add(Alias);
	Issue.File=TEXT("animation.hjson");
	return false;
}
bool FScene::ReadTime(const TSharedPtr<FJsonValue>& Value,Input::FRational& At)
{
	FString Why;
	return Value && Snap.Clock.Read(Value,Events.Get(),At,Why);
}
void FSite::Sample(FRational At,FTransform& Out,FTwist& Speed) const
{
	Speed={};
	Out=Component;
	// A moving free root is stored in the native root bone, never in this
	// measured component frame. Use it for coordinate changes only.
	if (Times.IsEmpty()) { Out=Mode==EBase::Prescribed?Component:Original; return; }
	if (At<Times[0]) { Out=Frames[0]; return; }
	if (At>=Times.Last()) { Out=Frames.Last(); return; }
	const int I=Algo::UpperBound(Times,At)-1;
	const double H=Times[I+1].AsDouble()-Times[I].AsDouble();
	const double U=(At.AsDouble()-Times[I].AsDouble())/H;
	const auto& A=Frames[I];
	const auto& B=Frames[I+1];
	Out=FTransform(FQuat::Slerp(A.GetRotation(),B.GetRotation(),U).GetNormalized(),
		FMath::Lerp(A.GetTranslation(),B.GetTranslation(),U),A.GetScale3D());
	Speed.Angular=RotationLog(B.GetRotation()*A.GetRotation().Inverse())/H;
	Speed.Linear=(B.GetTranslation()-A.GetTranslation())/H-(Speed.Angular^Out.GetTranslation());
}
int32 FScene::Resolve(const FString& Alias,FName Bone) const
{
	const int* Id=Index.Find(Alias);
	if (!Id) return INDEX_NONE;
	const auto& S=Sites[*Id];
	if (Bone.IsNone()) return S.Base;
	if (const auto* N=S.Nodes.Find(Bone)) return *N;
	return INDEX_NONE;
}

int32 FScene::Bind(const FString& Alias,bool Skeleton,TConstArrayView<FRational> Times)
{
	using namespace SceneInput;
	auto Reject=[&](const TCHAR* K,FString Why){ Bad(Alias,K,MoveTemp(Why)); return INDEX_NONE; };
	const auto Config=Settings ? Child(*Settings,TEXT("participants")) : nullptr;
	const auto Spec=Config ? Child(*Config,*Alias) : nullptr;
	if (Config && Config->HasField(Alias) && !Spec) return Reject(TEXT("participants"),TEXT("Expected a physical participant."));
	FString Mode=TEXT("free");
	if (Spec && Spec->HasField(TEXT("base")) && !Spec->TryGetStringField(TEXT("base"),Mode))
		return Reject(TEXT("participants"),TEXT("Expected a base mode."));
	FSite S;
	S.Alias=Alias;
	S.Skeleton=Skeleton;
	if (Mode==TEXT("fixed")) S.Mode=EBase::Fixed;
	else if (Mode==TEXT("prescribed")) S.Mode=EBase::Prescribed;
	else if (Mode!=TEXT("free")) return Reject(TEXT("participants"),TEXT("Choose fixed, prescribed or free for the participant base."));
	if (Times.IsEmpty()) return Reject(TEXT("participants"),TEXT("Missing physical sample range."));
	for (auto T:Times)
	{
		const auto* Frozen=Snap.Times.Find(T);
		const auto* Pose=Frozen?Frozen->Poses.Find(Alias):nullptr;
		if (!Pose) return Reject(TEXT("participants"),TEXT("No binding transform in the native snapshot."));
		const FTransform Native=Skeleton ? Pose->ComponentWorld : Pose->BindingWorld;
		if (!Native.IsValid()) return Reject(TEXT("participants"),TEXT("Nonfinite physical base transform."));
		if (T==Times[0]) S.Component=Metric(Native);
		if (!Skeleton && S.Mode!=EBase::Prescribed) break;
		S.Times.Add(T);
		S.Frames.Add(Metric(Native));
	}
	if (!S.Frames.IsEmpty() && !S.Frames.ContainsByPredicate([&](const FTransform& A)
		{ return !A.Equals(S.Component,0.); }))
	{
		S.Times.Reset();
		S.Frames.Reset();
	}
	const auto Init=Settings ? Child(*Settings,TEXT("initial")) : nullptr;
	const auto Entry=Init ? Child(*Init,*Alias) : nullptr;
	const auto& FrozenBinding=Snap.Bindings.FindChecked(Alias);
	S.Id=FrozenBinding.Id;
	if (S.Mode!=EBase::Prescribed && FrozenBinding.ProjectedTick.IsSet())
	{
		FRational T;
		if (Snap.Clock.AtRate(Times[0],Snap.Clock.Tick,T) &&
			FMath::IsNearlyEqual(T.AsDouble(),double(FrozenBinding.ProjectedTick->Value),1.e-7) &&
			S.Component.Equals(Metric(FrozenBinding.EntryWritten),1.e-6))
			S.Component=Metric(FrozenBinding.EntryBefore);
	}
	S.Original=S.Component;
	S.PoseSource=Skeleton && FrozenBinding.bReferenceBase ? TEXT("reference") : TEXT("native_entry");
	const auto Output=Spec ? Child(*Spec,TEXT("output")) : nullptr;
	if (Output) Output->TryGetStringField(TEXT("binding"),S.Output);
	if (S.Output.IsEmpty() && S.Mode==EBase::Free && !Skeleton) S.Output=Alias;
	if (S.Mode==EBase::Prescribed || (!Skeleton && S.Mode==EBase::Fixed)) S.Output.Reset();
	// Use only an actual left neighbor. A later authored key or a generated
	// output can never be used as the entry derivative of a free participant.
	if ((S.Mode==EBase::Free || Skeleton) && !FrozenBinding.bReferenceBase && (!Entry || !Entry->HasField(TEXT("position_cm"))))
	{
		const FFrozenPose* Left=nullptr;
		FRational Time;
		for (const auto& Pair:Snap.Times)
			if (Pair.Key<Times[0] && (!Left || Pair.Key>Time))
				if (const auto* P=Pair.Value.Poses.Find(Alias)) { Left=P; Time=Pair.Key; }
		if (Left)
		{
			S.Incoming=Time;
			const auto Before=Metric(Skeleton ? Left->ComponentWorld : Left->BindingWorld);
			const double H=Times[0].AsDouble()-Time.AsDouble();
			S.StartLinear=(S.Component.GetTranslation()-Before.GetTranslation())/H;
			S.StartAngular=RotationLog(S.Component.GetRotation()*Before.GetRotation().Inverse())/H;
			S.SpeedSource=TEXT("incoming");
		}
	}
	if (Entry)
	{
		if (!Vector(*Entry,TEXT("linear_cm_s"),S.StartLinear) || !Vector(*Entry,TEXT("angular_rad_s"),S.StartAngular))
			return Reject(TEXT("initial"),TEXT("Initial velocities must be finite three-component vectors in cm/s and rad/s."));
		if (Entry->HasField(TEXT("linear_cm_s"))) S.StartLinear*=.01;
		if (Entry->HasField(TEXT("linear_cm_s")) || Entry->HasField(TEXT("angular_rad_s")) || Entry->HasField(TEXT("rates")))
			S.SpeedSource=TEXT("authored");
		if (Entry->HasField(TEXT("joints")) || Entry->HasField(TEXT("position_cm")) || Entry->HasField(TEXT("rotation")))
			S.PoseSource=TEXT("authored");
		FVector P=S.Component.GetTranslation()*100.;
		if (!Vector(*Entry,TEXT("position_cm"),P)) return Reject(TEXT("initial"),TEXT("Expected a finite world position_cm."));
		S.Component.SetTranslation(P*.01);
		if (Entry->HasField(TEXT("rotation")))
		{
			const TArray<TSharedPtr<FJsonValue>>* A=nullptr;
			double QV[4];
			if (!Entry->TryGetArrayField(TEXT("rotation"),A) || A->Num()!=4)
				return Reject(TEXT("initial"),TEXT("Expected [x,y,z,w] world rotation."));
			for (int K=0;K<4;++K) if ((*A)[K]->Type!=EJson::Number || !(*A)[K]->TryGetNumber(QV[K]))
				return Reject(TEXT("initial"),TEXT("Expected numeric quaternion elements."));
			const FQuat Q(QV[0],QV[1],QV[2],QV[3]);
			if (Q.ContainsNaN() || Q.SizeSquared()<1.e-16) return Reject(TEXT("initial"),TEXT("Expected finite nonzero rotation."));
			S.Component.SetRotation(Q.GetNormalized());
		}
	}
	S.Base=Model.AddLink(INDEX_NONE,S.Component);
	if (S.Mode==EBase::Free)
	{
		Model.Links[S.Base].Rotation=EJointRotation::Orientation;
		for (int K=0;K<3;++K) Model.AddAxis(S.Base,true,K);
		for (int K=0;K<3;++K) Model.AddAxis(S.Base,false,K);
	}
	const int I=Sites.Add(MoveTemp(S));
	Index.Add(Alias,I);
	return I;
}
void FScene::AddBody(int32 Owner,FBody B)
{
	Sites[Owner].BodyIds.Add(B.Id,Model.Bodies.Num());
	Owners.Add(Owner);
	Model.Bodies.Add(MoveTemp(B));
}
bool FScene::Finish(const FSceneSources& Sources)
{
	if (Clock.IsEmpty()) return Bad({},TEXT("participants"),TEXT("Missing solver clock."));
	TArray<FString> Names;
	Sources.Requested.GetKeys(Names);
	Names.Sort();
	for (const FString& Alias:Names)
	{
		if (const auto* Problem=Sources.Problems.Find(Alias)) return Bad(Alias,TEXT("participants"),*Problem);
		const auto* Body=Sources.Objects.Find(Alias);
		if (!Body) return Bad(Alias,TEXT("participants"),TEXT("The named binding has no physical snapshot. Use a current Sequence binding."));
		const int I=Bind(Alias,false,Clock);
		if (I==INDEX_NONE) return false;
		auto B=*Body;
		B.Bone=Sites[I].Base;
		AddBody(I,MoveTemp(B));
	}
	RestitutionAcceleration=Sources.RestitutionAcceleration;
	Uncovered=Sources.Uncovered;
	for (const auto& E:Sources.Environment)
	{
		if (Sources.Bound.Contains(E.Component)) continue;
		const int I=Sites.AddDefaulted();
		auto& S=Sites[I];
		S.Alias=E.Instance;
		S.Component=S.Original=E.Frame;
		S.Mode=EBase::Fixed;
		S.PoseSource=TEXT("world_static");
		S.Base=Model.AddLink(INDEX_NONE,E.Frame);
		auto B=E.Body;
		B.Bone=S.Base;
		AddBody(I,MoveTemp(B));
		++Scenery;
	}
	// A material override on an articulated participant changes only
	// the requested coefficients on each body for this clip.
	const auto Config=Settings?SceneInput::Child(*Settings,TEXT("participants")):nullptr;
	if (Config)
		for (const auto& S:Sites)
		{
			if (!S.Skeleton) continue;
			const auto Spec=SceneInput::Child(*Config,*S.Alias);
			if (!Spec || !Spec->HasField(TEXT("material"))) continue;
			for (const auto& KV:S.BodyIds)
			{
				FString Why;
				if (!ApplyMaterialFields(*Spec,Model.Bodies[KV.Value].Material,Why))
					return Bad(S.Alias,TEXT("participants"),KV.Key+TEXT(".material: ")+Why);
			}
		}
	// Keep geometry and local anchors in the original component coordinates.
	// For an affine scale S the second central moment becomes S C S^T,
	// with C = trace(I)/2 identity - I. Only density scales the mass as well.
	TArray<FVector> Scales;
	Scales.Reserve(Model.Links.Num());
	for (const auto& L:Model.Links)
		Scales.Add(L.Rest.GetScale3D()*(L.Parent<0?FVector::OneVector:Scales[L.Parent]));
	for (int I=0;I<Model.Bodies.Num();++I)
	{
		auto& Body=Model.Bodies[I];
		if (!Sites[Owners[I]].Skeleton && Sites[Owners[I]].Mode!=EBase::Free) continue;
		Body.ScaleMass(Scales[Body.Bone]);
		if (!Body.Inertia.IsPhysical() || !FMath::IsFinite(Body.Mass))
			return Bad(Sites[Owners[I]].Alias,TEXT("participants"),TEXT("Nonphysical inertia at the current component scale for ")+Body.Id);
	}
	for (auto& M:Surfaces) M.Assemble(*this,Scales[Sites[M.Owner].Base]);
	Model.Finalize();
	const int N=Model.Axes.Num();
	State.Reset(N);
	Tau.Init(0.,N);
	for (const auto& S:Sites)
	{
		if (S.Mode!=EBase::Free) continue;
		const FVector Linear=S.Component.GetRotation().UnrotateVector(S.StartLinear);
		const FVector Angular=S.Component.GetRotation().UnrotateVector(S.StartAngular);
		const auto& Axes=Model.Links[S.Base].Axes;
		for (int I=0;I<3;++I)
		{
			State.V[Axes[I]]=Linear[I];
			State.V[Axes[I+3]]=Angular[I];
		}
	}
	Loads.SetNum(Model.Bodies.Num());
	if (Settings && !SceneInput::Vector(*Settings,TEXT("gravity_m_s2"),Gravity))
		return Bad({},TEXT("gravity_m_s2"),TEXT("Supply a finite acceleration vector in m/s^2."));
	for (int I=0;I<Loads.Num();++I) Loads[I].Force=Gravity*Model.Bodies[I].Mass;
	return true;
}
TSharedPtr<FJsonObject> FScene::DescribeSources() const
{
	auto Result=MakeShared<FJsonObject>();
	for (const auto& KV:Snap.Bindings)
	{
		auto O=MakeShared<FJsonObject>();
		const int* I=Index.Find(KV.Key);
		if (I)
		{
			const auto& S=Sites[*I];
			O->SetStringField(TEXT("base"),S.Mode==EBase::Free?TEXT("free"):S.Mode==EBase::Fixed?TEXT("fixed"):TEXT("prescribed"));
			O->SetStringField(TEXT("pose"),S.PoseSource);
			O->SetStringField(TEXT("velocity"),S.Mode==EBase::Free?S.SpeedSource:FString(TEXT("boundary")));
			if (!S.Output.IsEmpty()) O->SetStringField(TEXT("planned_output"),S.Output);
			O->SetNumberField(TEXT("samples_in_boundary"),S.Mode==EBase::Prescribed?S.Times.Num():0);
			O->SetNumberField(TEXT("initial_speed_m_s"),S.StartLinear.Size());
			O->SetNumberField(TEXT("initial_speed_rad_s"),S.StartAngular.Size());
			O->SetNumberField(TEXT("parts"),S.BodyIds.Num());
			if (!Surfaces.IsEmpty())
			{
				auto Parts=MakeShared<FJsonObject>();
				for (const auto& M:Surfaces) if (M.Owner==*I)
				{
					auto Record=MakeShared<FJsonObject>();
					M.Describe(*Record);
					M.Feedback(*this,*Record);
					Parts->SetObjectField(M.Id,Record);
				}
				if (!Parts->Values.IsEmpty()) O->SetObjectField(TEXT("layers"),Parts);
			}
			if (S.Mode==EBase::Free && S.Initial.Mass>0.)
			{
				const int Tree=Model.Links[S.Base].FreeTree;
				FCentroid Actual;
				Step.Measure(Model,Tree,Actual);
				auto Record=[&](const TCHAR* Name,const FVector& V)
				{
					TArray<TSharedPtr<FJsonValue>> A;
					for (int K=0;K<3;++K) A.Add(MakeShared<FJsonValueNumber>(V[K]));
					O->SetArrayField(Name,A);
				};
				O->SetNumberField(TEXT("mass_kg"),Actual.Mass);
				Record(TEXT("binding_scale"),S.Component.GetScale3D());
				Record(TEXT("end_angular_rad_s"),Step.Velocity[S.Base].Angular);
				Record(TEXT("delta_com_m"),Actual.Center-S.Initial.Center);
				Record(TEXT("delta_p_ns"),Actual.Linear-S.Initial.Linear);
				Record(TEXT("delta_l_com_nms"),Actual.Angular-(Actual.Center^Actual.Linear)-
					(S.Initial.Angular-(S.Initial.Center^S.Initial.Linear)));
				Record(TEXT("end_velocity_m_s"),Actual.Linear/Actual.Mass);
			}
		}
		else O->SetStringField(TEXT("base"),TEXT("observe"));
		Result->SetObjectField(KV.Key,O);
	}
	return Result;
}
void FScene::Locate(FRational At)
{
	for (const auto& S:Sites)
	{
		if (S.Mode!=EBase::Prescribed) continue;
		auto& L=Model.Links[S.Base];
		S.Sample(At,L.Rest,L.Velocity);
	}
	for (const auto& M:Surfaces) M.Sample(Model,At);
	Step.Kinematics(Model,State);
}
}
