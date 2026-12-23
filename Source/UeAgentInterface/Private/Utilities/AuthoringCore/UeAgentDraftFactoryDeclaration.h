#pragma once

#include "UeAgentAssetEdit.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringNativeDefaults.h"

namespace UE::UAI::AssetEdit
{
class FDraftFactoryDeclaration final : public IDraftDeclaration
{
public:
	UeAgentAuthoringNativeDefaults::FScratchScope Scope;
	UObject* Seed=nullptr;
	UClass* BlueprintClass=nullptr;
	UObject* Object() const override{return Seed;}
	UClass* GeneratedClass() const override{return BlueprintClass;}
};
}
