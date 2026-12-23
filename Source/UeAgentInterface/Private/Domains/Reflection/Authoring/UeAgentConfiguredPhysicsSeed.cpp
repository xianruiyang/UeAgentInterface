#include "Domains/Reflection/Authoring/UeAgentConfiguredPhysicsSeed.h"
#include "Core/Contract/UeAgentDiagnostic.h"
#include "Dom/JsonObject.h"
#include "Engine/SkeletalMesh.h"
#include "PhysicsAssetGenerationSettings.h"
#include "PhysicsAssetUtils.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "UObject/Package.h"

namespace UeAgentReflectionAuthoring
{
	UObject* CreatePhysicsSeed(UPackage& Package,const FJsonObject& Inputs,FName Name,EObjectFlags Flags,UE::UAI::Contract::FDiagnostic& Error)
	{
		FString Path;
		if (!Inputs.TryGetStringField(TEXT("skeletal_mesh"),Path) || Path.IsEmpty())
		{
			Error=UE::UAI::Contract::FDiagnostic::Failure(TEXT("missing_creation_input"),TEXT("Choose the factory's target skeletal mesh in create.inputs.skeletal_mesh."),TEXT("asset_create"));
			return nullptr;
		}
		auto* Source=LoadObject<USkeletalMesh>(nullptr,*Path);
		if (!Source)
		{
			Error=UE::UAI::Contract::FDiagnostic::Failure(TEXT("skeletal_mesh_unavailable"),TEXT("The selected skeletal mesh could not be loaded."),TEXT("asset_create"));
			return nullptr;
		}
		auto* Seed=NewObject<UPhysicsAsset>(&Package,Name,Flags);
		FText Reason;
		// This is the generation step used by UPhysicsAssetFactory after its modal
		// options dialog. Binding a new physics asset to the source mesh is a
		// separate edit of that package, outside this single draft.
		if (!FPhysicsAssetUtils::CreateFromSkeletalMesh(Seed,Source,GetDefault<UPhysicsAssetGenerationSettings>()->CreateParams,Reason,false))
		{
			Error=UE::UAI::Contract::FDiagnostic::Failure(TEXT("physics_generation_failed"),Reason.ToString(),TEXT("asset_create"));
			return nullptr;
		}
		return Seed;
	}
}
