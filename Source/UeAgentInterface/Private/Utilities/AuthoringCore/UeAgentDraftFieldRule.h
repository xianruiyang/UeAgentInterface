#pragma once

#include "Dom/JsonObject.h"

class FProperty;
class UObject;
class UStruct;

namespace UE::UAI::AssetEdit
{
	/** A single observation. Never retain instance or document addresses in a declaration. */
	struct FFieldRuleContext
	{
		const UStruct* Scope = nullptr;
		const FJsonObject* Groups = nullptr;
		const UObject* Instance = nullptr;
		const FJsonObject* Request = nullptr;
		const TArray<FString>* Key = nullptr;
		bool bDraft = true;
	};

	/** A short rule for one selected field, with the same descriptor as the native codec. */
	UEAGENTINTERFACE_API TSharedRef<FJsonObject> ReflectedFieldRule(const FProperty& Property,
		const FJsonObject& Row, bool bEditable, const FFieldRuleContext& Context = {});
}
