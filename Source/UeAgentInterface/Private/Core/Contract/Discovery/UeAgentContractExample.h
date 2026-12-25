#pragma once

#include "Core/Contract/UeAgentDiagnostic.h"

#include "CoreMinimal.h"
#include "Core/Contract/UeAgentContract.h"

namespace UE::UAI::Contract
{
	class FUeAgentContractSchema;

	/** Validates an example supplied by the domain and renders the canonical Python value. */
	UEAGENTINTERFACE_API bool TryFormatContractExample(
		const FUeAgentContractSchema& Schema,
		FUeAgentContractValue Candidate,
		FUeAgentContractValue& OutCanonicalInstance,
		FString& OutPythonLiteral,
		UE::UAI::Contract::FDiagnostic& OutError);

	/** Builds one validated minimal instance for discovery examples. */
	UEAGENTINTERFACE_API bool TryBuildMinimalContractExample(
		const FUeAgentContractSchema& Schema,
		FUeAgentContractValue& OutCanonicalInstance,
		FString& OutPythonLiteral,
		UE::UAI::Contract::FDiagnostic& OutError);
}
