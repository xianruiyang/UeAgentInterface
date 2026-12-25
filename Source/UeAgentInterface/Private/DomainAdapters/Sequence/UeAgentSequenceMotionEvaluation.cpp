#include "DomainAdapters/Sequence/UeAgentSequenceMotionEvaluation.h"
#include "Misc/EngineVersionComparison.h"
#include "Components/SceneComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "ControlRig.h"
#include "Editor.h"
#include "Engine/World.h"
#include "IControlRigObjectBinding.h"
#include "LevelSequence.h"
#include "LevelSequenceActor.h"
#include "LevelSequencePlayer.h"
#include "MovieScene.h"
#include "Utilities/AuthoringCore/UeAgentMovieSceneBindingName.h"
#include "Rigs/RigHierarchy.h"
#include "Sequencer/MovieSceneControlRigParameterSection.h"
#include "UObject/Package.h"

namespace UE::UAI::DomainAdapters::Sequence::Animation
{
bool FEvaluation::Control(const FRigTarget& Target,FName Name,FTransform& World,FTransform& Basis,USceneComponent** Component,const FObject& RotationObservation) const
{
	if (!Player) return false;
	for (auto* Section:Target.Sections)
	{
		if (!Section->GetRange().Contains(Current.FloorToFrame())) continue;
		#if UE_VERSION_OLDER_THAN(5, 9, 0)
		auto* Rig=Section->GetControlRig(WorldContext->IsGameWorld() ? WorldContext : nullptr);
#else
		auto* Rig=WorldContext->IsGameWorld() ? Section->GetControlRig(WorldContext,BoundObject(Target.BindingId)) : Section->GetControlRig();
#endif
		if (!Rig || !Rig->GetObjectBinding()) continue;
		auto* Object=Cast<USceneComponent>(Rig->GetObjectBinding()->GetBoundObject());
		auto* ControlElement=Rig->FindControl(Name);
		if (!Object || Object->GetWorld()!=WorldContext || !ControlElement) continue;
		const auto Local=Rig->GetControlValue(Name).GetAsTransform(ControlElement->Settings.ControlType,ControlElement->Settings.PrimaryAxis);
		World=Rig->GetControlGlobalTransform(Name)*Object->GetComponentTransform();
		Basis=Local.Inverse()*World;
		if (RotationObservation)
		{
			auto* Hierarchy=Rig->GetHierarchy();
			RotationObservation->SetField(TEXT("evaluated_control_local_degrees"),Array(Local.GetRotation().Euler(),3));
			RotationObservation->SetField(TEXT("channel_basis_world_degrees"),Array(Basis.GetRotation().Euler(),3));
			const FTransform NativeBasis=Hierarchy->GetControlOffsetTransform(ControlElement,ERigTransformType::CurrentGlobal)*Object->GetComponentTransform();
			RotationObservation->SetField(TEXT("native_offset_world_degrees"),Array(NativeBasis.GetRotation().Euler(),3));
			RotationObservation->SetField(TEXT("native_offset_world_scale"),Array(NativeBasis.GetScale3D(),3));
			RotationObservation->SetField(TEXT("channel_basis_world_scale"),Array(Basis.GetScale3D(),3));
			RotationObservation->SetStringField(TEXT("native_control_type"),StaticEnum<ERigControlType>()->GetNameStringByValue(static_cast<int64>(ControlElement->Settings.ControlType)));
			const bool Preferred=Hierarchy->GetUsePreferredRotationOrder(ControlElement);
			RotationObservation->SetBoolField(TEXT("preferred_order_active"),Preferred);
			if (Preferred) RotationObservation->SetStringField(TEXT("rotation_order"),StaticEnum<EEulerRotationOrder>()->GetNameStringByValue(static_cast<int64>(Hierarchy->GetControlPreferredEulerRotationOrder(ControlElement))));
		}
		if (Component) *Component=Object;
		return true;
	}
	return false;
}
bool FEvaluation::Reference(const FString& Name,const FRigTarget* Local,FTransform& World,USceneComponent** Component) const
{
	FTransform Basis;
	if (Component) *Component=nullptr;
	if (Local && Local->Rig->FindControl(*Name)) return Control(*Local,*Name,World,Basis,Component);
	for (const auto& Target:Targets)
	{
		const FString Prefix=Target.Alias+TEXT("/");
		FString ControlName=Name.StartsWith(Prefix) ? Name.Mid(Prefix.Len()) : Name;
		if (Target.Rig->FindControl(*ControlName)) return Control(Target,*ControlName,World,Basis,Component);
	}
	for (const auto& B:Sequence.GetMovieScene()->GetBindings())
	{
		if (!Player || UeAgentTimeline::NativeBindingName(*Sequence.GetMovieScene(), B) != Name) continue;
		auto* Bound=BoundObject(B.GetObjectGuid());
		if (!Bound) return false;
		if (const auto* A=Cast<AActor>(Bound)) {World=A->GetActorTransform(); if (Component) *Component=A->GetRootComponent(); return true;}
		if (auto* C=Cast<USceneComponent>(Bound)) {World=C->GetComponentTransform(); if (Component) *Component=C; return true;}
	}
	return false;
}
bool FEvaluation::Bones(const FRigTarget& Target,const TArray<FName>& Names,TArray<FTransform>& Out) const
{
	if (!Player) return false;
	for (auto* Section:Target.Sections)
	{
		if (!Section->GetRange().Contains(Current.FloorToFrame())) continue;
		#if UE_VERSION_OLDER_THAN(5, 9, 0)
		auto* Rig=Section->GetControlRig(WorldContext->IsGameWorld() ? WorldContext : nullptr);
#else
		auto* Rig=WorldContext->IsGameWorld() ? Section->GetControlRig(WorldContext,BoundObject(Target.BindingId)) : Section->GetControlRig();
#endif
		auto* Mesh=Rig && Rig->GetObjectBinding() ? Cast<USkeletalMeshComponent>(Rig->GetObjectBinding()->GetBoundObject()) : nullptr;
		if (!Mesh || !Mesh->IsRegistered() || Mesh->GetWorld()!=WorldContext || Mesh->LeaderPoseComponent.IsValid()) continue;
		Mesh->RefreshBoneTransforms();
		Mesh->UpdateComponentToWorld();
		Out.Reset(Names.Num());
		for (const FName Name:Names)
		{
			const int32 Index=Mesh->GetBoneIndex(Name);
			if (Index==INDEX_NONE || !Mesh->RequiredBones.Contains(Index) || !Mesh->GetComponentSpaceTransforms().IsValidIndex(Index)) return false;
			const FTransform Pose=Mesh->GetBoneTransform(Index);
			if (Pose.ContainsNaN()) return false;
			Out.Add(Pose);
		}
		return true;
	}
	return false;
}
}
