#pragma once

#include "Core/Contract/UeAgentDiagnostic.h"

#include "CoreMinimal.h"

class FProperty;
class FConfigFile;
class UObject;

namespace UeAgentAuthoringPropertyValues { class FPropertyValueStorage; }

namespace UE::UAI::DomainAdapters::EditorProject
{
// Operation-owned native values cannot receive CDO default propagation.
class UEAGENTINTERFACE_API FSettingsConfigBeforeValues final
{
public:
	static TSharedPtr<const FSettingsConfigBeforeValues> Capture(UObject& Settings,
		UE::UAI::Contract::FDiagnostic& Error);
	bool HasChanged(const UObject& Settings, const FProperty& Property) const;
	bool Restore(UObject& Settings, UE::UAI::Contract::FDiagnostic& Error) const;

private:
	TMap<const FProperty*, TSharedPtr<UeAgentAuthoringPropertyValues::FPropertyValueStorage>> Values;
};

UEAGENTINTERFACE_API FString SettingsConfigKey(const FProperty& Property);
UEAGENTINTERFACE_API FString SettingsConfigFilename(const UObject& Settings);
UEAGENTINTERFACE_API bool StageSettingsConfig(UObject& Settings, TFunctionRef<bool(const FProperty&)> HasChanged,
	const FString& FinalPath, const FString& StagingPath, UE::UAI::Contract::FDiagnostic& Error);
// Reuses the native section writer while preserving text outside this target.
UEAGENTINTERFACE_API bool StageConfigSection(const FConfigFile& Config, const FString& Section,
	const FString& FinalPath, const FString& StagingPath, UE::UAI::Contract::FDiagnostic& Error);
// Reads the actual file through native LoadConfig into a detached pre-edit object.
// The temporary cache key cannot overwrite a live config branch or modify CVars.
UEAGENTINTERFACE_API bool ReadSettingsConfig(UObject& Snapshot, const UObject& Owner, const FString& Filename, UE::UAI::Contract::FDiagnostic& Error);
}
