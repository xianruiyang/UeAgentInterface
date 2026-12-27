#pragma once

#include "Dom/JsonObject.h"

class FProperty;
class UObject;
class UStruct;

namespace UeAgentDetailsAuthoringService { struct FCapturePolicy; }

namespace UE::UAI::AssetEdit
{
	struct FIssue;

	/** Locate a selected member without requiring it to be present in the opened asset. */
	UEAGENTINTERFACE_API TSharedPtr<FJsonObject> DraftMember(const FJsonObject* Document,
		const TArray<FString>& Key, int32 Depth = 2);

	/** Describe exactly the editable surface used by the selected native object. */
	UEAGENTINTERFACE_API bool DescribeMemberProperties(const UObject& Owner,
		const UeAgentDetailsAuthoringService::FCapturePolicy& Policy, const FJsonObject& Request,
		const TArray<FString>& Key, int32 Depth, TSharedPtr<FJsonObject>& Out, FIssue& Issue, const FJsonObject* Draft,
		const TCHAR* Collection = TEXT("properties"));
	/** A single observation. Never retain instance or document addresses in a declaration. */
	struct FFieldRuleContext
	{
		const UStruct* Scope = nullptr;
		const FJsonObject* Groups = nullptr;
		const UObject* Instance = nullptr;
		const FJsonObject* Request = nullptr;
		const TArray<FString>* Key = nullptr;
		bool bDraft = true;
		int32 CollectionDepth = INDEX_NONE;
		// Inside a struct, siblings are values under the same fields object,
		// not category/property rows on the enclosing UObject.
		const FJsonObject* StructMembers = nullptr;
	};

	/** A short rule for one selected field, with the same descriptor as the native codec. */
	UEAGENTINTERFACE_API TSharedRef<FJsonObject> ReflectedFieldRule(const FProperty& Property,
		const FJsonObject& Row, bool bEditable, const FFieldRuleContext& Context = {});

	/** Narrow a captured property to a struct member or array element, if it exists. */
	TSharedPtr<FJsonObject> NestedValueRule(const FProperty& Property, TSharedPtr<FJsonValue> Value,
		bool bEditable, const FFieldRuleContext& Context);
}
