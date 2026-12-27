// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Utilities/AuthoringOperationApply/UeAgentAuthoringOperationCoordinator.h"

namespace UeAgentAuthoringAssetWorkspaceApply
{
	struct UEAGENTINTERFACE_API FFailure
	{
		FString Phase;
		UeAgentAuthoringDiagnostics::FDiagnostic Diagnostic;

		bool IsSet() const { return !Diagnostic.IsEmpty(); }
	};

	// Retains the exact contract, workspace and ready operations, never a lookup
	// by path. Only for a single synchronous draft transaction.
	using FPreparedCommit = TUniqueFunction<bool(UeAgentAuthoringOperationApply::FApplyWorkspaceResult&, FFailure&)>;

	/**
	 * Runs the shared single-asset workspace graph, request and transaction
	 * lifecycle. Domain providers retain mutation preparation and result fields.
	 */
	UEAGENTINTERFACE_API bool Execute(
		const UeAgentApplyWorkspaceContract::FContract& WorkspaceContract,
		const UeAgentAuthoringWorkspaceRouter::FWorkspace& Workspace,
		const UeAgentAuthoringOperationApply::FProviderRegistry& ProviderRegistry,
		const FString& RequestId,
		bool bSaveWhenCallerControlled,
		const UeAgentAuthoringOperationApply::FBackendOptions& BackendOptions,
		UeAgentAuthoringOperationApply::FApplyWorkspaceResult& OutResult,
		FFailure& OutFailure,
		FPreparedCommit* Deferred = nullptr);

// Asset providers are short lived. Take ownership of their native mutations during
// preparation, then give the entire ordered set to a single durable transaction.
class FGroup final : private UeAgentAuthoringWorkspaceTransaction::IPreflightProvider
{
public:
	bool Append(const FString& Package, const UeAgentApplyWorkspaceContract::FContract& Contract,
		const UeAgentAuthoringWorkspaceRouter::FWorkspace& Source,
		const UeAgentAuthoringOperationApply::FProviderRegistry& Providers,
		const UeAgentAuthoringOperationApply::FBackendOptions& Options,
		UeAgentAuthoringDiagnostics::FDiagnostic& Error);
	// Transfer a preflighted package within a single draft transaction.
	// Its native proposal and disk observer stay alive until the joint commit.
	void Adopt(FGroup&& Source);
	bool Commit(UeAgentAuthoringWorkspaceTransaction::FExecutionResult& Result);
private:
	bool PreflightUnit(const UeAgentAuthoringWorkspaceRouter::FWorkspaceUnit& Unit,
		TUniquePtr<UeAgentAuthoringWorkspaceTransaction::IPreparedMutation>& Mutation,
		UeAgentAuthoringWorkspaceTransaction::FOperationFailure& Failure) const override;
	UeAgentApplyWorkspaceContract::FContract Contract;
	UeAgentAuthoringWorkspaceRouter::FWorkspace Workspace;
	UeAgentAuthoringWorkspaceDependencyGraph::FDependencyGraph Graph;
	mutable TMap<FString,TUniquePtr<UeAgentAuthoringWorkspaceTransaction::IPreparedMutation>> Prepared;
	TArray<TFunction<bool(UeAgentAuthoringWorkspaceTransaction::FOperationFailure&)>> Observers;
};
}
