#include "Domains/Animation/BoneAuthoring/Definition/UeAgentSkeletonDefinition.h"

#include "Dom/JsonObject.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

TSharedPtr<const FJsonObject> UUeAgentSkeletonDefinition::ReadOverrides() const
{
	if (!ParsedOverrides || ParsedSource != AuthoringOverrides)
	{
		ParsedSource = AuthoringOverrides;
		ParsedOverrides = MakeShared<FJsonObject>();
		if (!ParsedSource.IsEmpty() && !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(ParsedSource), ParsedOverrides))
		{
			ParsedOverrides.Reset();
		}
	}
	return ParsedOverrides;
}
