#pragma once

#include "Dom/JsonObject.h"

namespace UE::UAI::AssetEdit
{
	/** Convert only declared property rows and their owned members between native and author field names. */
	UEAGENTASSETAUTHORING_API TSharedRef<FJsonObject> PropertyRows(const FJsonObject& Input,const TCHAR* From,const TCHAR* To);
	/** Inverse for a single edited value when its enclosing descriptor comes from reflection. */
	UEAGENTASSETAUTHORING_API TSharedPtr<FJsonValue> NativePropertyValue(const TSharedPtr<FJsonValue>& Value);
}
