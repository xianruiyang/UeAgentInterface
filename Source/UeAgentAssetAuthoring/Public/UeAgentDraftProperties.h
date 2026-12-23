#pragma once

#include "Dom/JsonObject.h"

namespace UE::UAI::AssetEdit
{
	/** Convert only declared property rows and their owned members between native and author field names. */
	UEAGENTASSETAUTHORING_API TSharedRef<FJsonObject> PropertyRows(const FJsonObject& Input,const TCHAR* From,const TCHAR* To);
}
