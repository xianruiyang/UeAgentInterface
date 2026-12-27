// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "Core/Contract/UeAgentDiagnostic.h"

#include "CoreMinimal.h"

class UObject;
class UNiagaraNodeFunctionCall;
class UNiagaraScript;
class UNiagaraSystem;

namespace UeAgentNiagaraStackValidation
{
	struct FFix
	{
		FString Id;
		FString Description;
	};

	struct FIssue
	{
		FString Id;
		UE::UAI::Contract::FDiagnostic Diagnostic;
		FString EntryKey;
		FString EntryName;
		FString EmitterHandleId;
		FString EmitterName;
		TArray<FFix> Fixes;
	};

	struct FResult
	{
		bool bInspectionComplete = false;
		int32 ErrorCount = 0;
		int32 WarningCount = 0;
		UE::UAI::Contract::FDiagnostic InspectionDiagnostic;
		TArray<FIssue> Issues;
		UEAGENTINTERFACE_API UE::UAI::Contract::FDiagnostic GetFailure(bool bIncludeWarnings = false) const;

		int32 GetBlockingIssueCount() const
		{
			return ErrorCount + WarningCount;
		}
	};

	UEAGENTINTERFACE_API FResult InspectAsset(UObject* Asset, bool bIncludeIssues = false);
	struct FInputChoices
	{
		TArray<FString> Parameters;
		TArray<UNiagaraScript*> DynamicInputs;
	};
	// Value-only snapshot. Never keep view-model pointers across an edit.
	struct FInputState
	{
		bool bParent = false;
		bool bDiffers = false;
		bool bLocal = false;
		bool bVisible = true;
		bool bEditable = true;
		bool bStatic = false;
		FString EditSwitch;
		FString VisibleSwitch;
		TSharedPtr<FJsonObject> Observed;
	};
	void InspectModuleInputs(UNiagaraNodeFunctionCall& Module, TMap<FString, FInputState>& Out,
		const FString& ChoiceName = FString(), FInputChoices* Choices = nullptr, bool bReadAll = false);
	void CollectInheritedInputs(UNiagaraSystem& System, TMap<UNiagaraNodeFunctionCall*, TSet<FString>>& Out);
	bool InspectInputSource(UNiagaraNodeFunctionCall& Module, const FString& Name, bool bReset,
		bool& bInheritedModule, bool& bDiffersFromBase, bool& bHasLocalOverride, FInputChoices* Choices = nullptr);
}
