#include "Domains/Animation/BoneAuthoring/Definition/UeAgentSkeletonDefinitionFactory.h"

#include "Animation/Skeleton.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentSkeletonDefinition.h"
#include "Engine/SkeletalMesh.h"
#include "Factories/AnimSequenceFactory.h"

UUeAgentSkeletonDefinitionFactory::UUeAgentSkeletonDefinitionFactory()
{
	SupportedClass = UUeAgentSkeletonDefinition::StaticClass();
	bCreateNew = true;
}

bool UUeAgentSkeletonDefinitionFactory::ConfigureProperties()
{
	auto* Picker = NewObject<UAnimSequenceFactory>(this);
	if (!Picker->ConfigureProperties()) return false;
	Skeleton = Picker->TargetSkeleton;
	TargetMesh = nullptr;
	return true;
}

UObject* UUeAgentSkeletonDefinitionFactory::FactoryCreateNew(UClass* InClass, UObject* InParent, FName InName,
	EObjectFlags Flags, UObject* Context, FFeedbackContext* Warn)
{
	if (TargetMesh && TargetMesh->GetSkeleton() != Skeleton)
	{
		return nullptr;
	}
	UUeAgentSkeletonDefinition* Definition = NewObject<UUeAgentSkeletonDefinition>(InParent, InClass, InName, Flags);
	Definition->Skeleton = Skeleton.Get();
	Definition->TargetMesh = TargetMesh.Get();
	return Definition;
}
