#pragma once

#include "Factories/Factory.h"
#include "UeAgentSkeletonDefinitionFactory.generated.h"

class USkeletalMesh;
class USkeleton;

UCLASS()
class UUeAgentSkeletonDefinitionFactory : public UFactory
{
	GENERATED_BODY()

public:
	UUeAgentSkeletonDefinitionFactory();
	virtual FText GetDisplayName() const override { return FText::FromString(TEXT("SkeletonDefinition")); }
	virtual bool ConfigureProperties() override;
	virtual UObject* FactoryCreateNew(UClass* InClass, UObject* InParent, FName InName, EObjectFlags Flags,
		UObject* Context, FFeedbackContext* Warn) override;

	UPROPERTY(Transient)
	TObjectPtr<USkeleton> Skeleton;

	UPROPERTY(Transient)
	TObjectPtr<USkeletalMesh> TargetMesh;
};
