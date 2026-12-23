#pragma once

#include "Dom/JsonObject.h"

class FProperty;

namespace UE::UAI::AssetEdit
{
	/** Values are from the requested observation. Constraints and choices belong to the native declaration. */
	UEAGENTINTERFACE_API TSharedRef<FJsonObject> ReflectedFieldRule(const FProperty& Property, const FJsonObject& Row, bool bEditable);
}
