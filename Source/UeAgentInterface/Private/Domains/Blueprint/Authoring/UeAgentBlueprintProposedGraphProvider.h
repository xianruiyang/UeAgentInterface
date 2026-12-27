// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "Utilities/AuthoringOperationApply/UeAgentAuthoringObjectApplyProvider.h"

class UBlueprint;
class UEdGraphNode;

namespace UeAgentBlueprintAuthoring
{
	using FProposedGraphInspector = TFunction<void(UBlueprint&, const TMap<const UEdGraphNode*, FString>&)>;

	// Isolate the inspector in a per-request provider. Each domain still prepares
	// its own validation object with the same value policy as an actual write.
	template <typename TLifecycle>
	TSharedRef<UeAgentAuthoringOperationApply::IApplyProvider> MakeGraphInspectionProvider(
		const FString& ProviderId, bool bCompactValues, FProposedGraphInspector Inspect)
	{
		auto Lifecycle = MakeShared<TLifecycle>();
		Lifecycle->Inspect = MoveTemp(Inspect);
		UeAgentAuthoringObjectApply::FOptions Options;
		Options.bAllowDomainAuthorizedOwners = true;
		Options.bCompactValues = bCompactValues;
		return MakeShared<UeAgentAuthoringOperationApply::FReflectionApplyProvider>(ProviderId, Lifecycle, Options);
	}
}
