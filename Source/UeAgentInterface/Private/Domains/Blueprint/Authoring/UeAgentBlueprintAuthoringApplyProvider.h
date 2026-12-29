// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Domains/Blueprint/Authoring/UeAgentBlueprintMutationModel.h"
#include "Utilities/AuthoringOperationApply/UeAgentApplyInputContract.h"

class FJsonObject;
class FJsonValue;
class UObject;
class UBlueprint;

namespace UeAgentAuthoringWorkspaceTransaction
{
	struct FOperationFailure;
}

namespace UeAgentAuthoringOperationApply
{
	class IApplyProvider;
	class IDurablePackageStager;
}

namespace UeAgentBlueprintAuthoring
{
	struct UEAGENTINTERFACE_API FAssetApplyRequest
	{
		UeAgentApplyInputContract::EOperation Operation = UeAgentApplyInputContract::EOperation::Update;
		FString AssetPath;
		FString AssetKind;
		FString SourceAssetPath;
		TArray<TSharedPtr<FJsonValue>> Properties;
		TSharedPtr<FJsonObject> ProviderExtension;
		bool bCompactValues = false;
		bool bPreflightOnly = false;
		/** Synchronous inspection while the isolated validation object is still alive. */
		TFunction<void(UBlueprint&,const TMap<const UEdGraphNode*,FString>&)> InspectProposed;
		TFunction<bool(UeAgentAuthoringWorkspaceTransaction::FOperationFailure&)> FinalReadback;
		TSharedPtr<UeAgentAuthoringOperationApply::IDurablePackageStager> PackageStager;
	};

	struct UEAGENTINTERFACE_API FAssetApplyResult
	{
		FString Status;
		FString Phase;
		UE::UAI::Contract::FDiagnostic Diagnostic;
		FString ResolvedOperation;
		FString AssetPath;
		FString ObjectPath;
		FString AssetKind;
		UObject* Asset = nullptr;
		int32 UnitsChecked = 0;
		int32 MutationsApplied = 0;
		bool bRollbackAttempted = false;
		bool bRollbackSucceeded = false;
		FMutationCounters Domain;
		/** Temporary, native-only graph GUID -> submitted key -> created node GUID. */
		TSharedPtr<FJsonObject> CreatedNodeIds;

		bool IsApplied() const { return Status == TEXT("applied"); }
	};

	UEAGENTINTERFACE_API bool RegisterApplyContracts(UE::UAI::Contract::FDiagnostic& OutError);
	UEAGENTINTERFACE_API TSharedRef<UeAgentAuthoringOperationApply::IApplyProvider> MakeApplyProvider(bool bCompactValues = false);
	// A one-shot publication of a validated independent create in this draft.
	using FPreparedCreate = TUniqueFunction<bool(FAssetApplyResult&)>;
	UEAGENTINTERFACE_API bool PrepareCreate(const FAssetApplyRequest& Request,
		FAssetApplyResult& OutResult, FPreparedCreate& OutCommit);

	UEAGENTINTERFACE_API bool ApplyAsset(const FAssetApplyRequest& Request, FAssetApplyResult& OutResult, const FString& RequestId = FString());
	UEAGENTINTERFACE_API bool ApplyAssetWorkspace(
		const FString& WorkspaceRoot,
		const FString& ExpectedAssetPath,
		FAssetApplyResult& OutResult,
		const FString& RequestId = FString());
	UEAGENTINTERFACE_API bool ApplyAssetInlineWorkspace(
		const TSharedPtr<const FJsonObject>& Document,
		const FString& ExpectedAssetPath,
		FAssetApplyResult& OutResult,
		const FString& RequestId = FString(),
		TFunction<bool(UeAgentAuthoringWorkspaceTransaction::FOperationFailure&)> FinalReadback = {});
}
