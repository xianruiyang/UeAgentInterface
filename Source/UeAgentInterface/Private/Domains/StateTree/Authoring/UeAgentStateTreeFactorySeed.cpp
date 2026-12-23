#include "Domains/StateTree/Authoring/UeAgentStateTreeFactorySeed.h"
#include "Core/Contract/UeAgentDiagnostic.h"
#include "Dom/JsonObject.h"
#include "StateTree.h"
#include "StateTreeFactory.h"
#include "StateTreeSchema.h"
#include "UObject/Package.h"

namespace UeAgentStateTreeAuthoring
{
UObject* CreateConfiguredSeed(UPackage& Package, const FJsonObject& Inputs, FName Name, EObjectFlags Flags, UE::UAI::Contract::FDiagnostic& Error)
{
	FString Path;
	if (!Inputs.TryGetStringField(TEXT("schema"), Path) || Path.IsEmpty())
	{
		Error = UE::UAI::Contract::FDiagnostic::Failure(TEXT("missing_creation_input"), TEXT("Choose a native StateTree schema in create.inputs.schema."), TEXT("asset_create"));
		return nullptr;
	}
	auto* Schema = LoadClass<UStateTreeSchema>(nullptr, *Path);
	if (!Schema || Schema->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_Hidden))
	{
		Error = UE::UAI::Contract::FDiagnostic::Failure(TEXT("invalid_state_tree_schema"), TEXT("The selected class must be a concrete StateTree schema."), TEXT("asset_create"));
		return nullptr;
	}
	auto* Factory = NewObject<UStateTreeFactory>();
	Factory->SetSchemaClass(Schema);
	return Factory->FactoryCreateNew(UStateTree::StaticClass(), &Package, Name, Flags, nullptr, GWarn);
}
}
