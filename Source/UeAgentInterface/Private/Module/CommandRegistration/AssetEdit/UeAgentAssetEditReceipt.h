#pragma once
#include "Templates/SharedPointer.h"
class FJsonObject;
namespace UE::UAI::CommandEdge { class FUeAgentCommandRequest; class FUeAgentCommandResult; }
namespace UE::UAI::Module::CommandRegistration::AssetEditCommands
{
CommandEdge::FUeAgentCommandResult Receipt(const CommandEdge::FUeAgentCommandRequest& Request,TSharedRef<FJsonObject> Result);
}
