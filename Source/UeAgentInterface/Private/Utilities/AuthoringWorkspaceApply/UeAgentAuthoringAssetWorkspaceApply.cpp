// Copyright Epic Games, Inc. All Rights Reserved.

#include "Utilities/AuthoringWorkspaceApply/UeAgentAuthoringAssetWorkspaceApply.h"

#include "Utilities/AuthoringWorkspaceApply/UeAgentAuthoringWorkspaceDependencyGraph.h"

namespace UeAgentAuthoringAssetWorkspaceApply
{
	static bool ProjectFailure(const UeAgentAuthoringOperationApply::FApplyWorkspaceResult& OutResult, FFailure& OutFailure)
	{
		using namespace UeAgentAuthoringOperationApply;
		FApplyFailureProjection Failure;
		if (TryProjectApplyFailure(OutResult, Failure))
		{
			OutFailure.Phase = Failure.Phase;
			OutFailure.Diagnostic = Failure.Diagnostic;
		}
		else
		{
			OutFailure.Phase = TEXT("execution");
			OutFailure.Diagnostic = UeAgentAuthoringDiagnostics::FDiagnostic::Failure(
                TEXT("asset_workspace_apply_failed"), TEXT("The asset workspace failed without reporting a diagnostic."));
		}
		return false;
	}

	bool Execute(
		const UeAgentApplyWorkspaceContract::FContract& WorkspaceContract,
		const UeAgentAuthoringWorkspaceRouter::FWorkspace& Workspace,
		const UeAgentAuthoringOperationApply::FProviderRegistry& ProviderRegistry,
		const FString& RequestId,
		const bool bSaveWhenCallerControlled,
		const UeAgentAuthoringOperationApply::FBackendOptions& BackendOptions,
		UeAgentAuthoringOperationApply::FApplyWorkspaceResult& OutResult,
		FFailure& OutFailure,
		FPreparedCommit* Deferred)
	{
		using namespace UeAgentAuthoringOperationApply;
		if (Deferred) *Deferred = nullptr;

		OutResult = FApplyWorkspaceResult();
		OutFailure = FFailure();
		UeAgentAuthoringWorkspaceDependencyGraph::FDependencyGraph Graph;
		UeAgentAuthoringWorkspaceDependencyGraph::FGraphFailure GraphFailure;
		if (!UeAgentAuthoringWorkspaceDependencyGraph::BuildDependencyGraph(
			WorkspaceContract,
			Workspace,
			UeAgentAuthoringWorkspaceDependencyGraph::FDependencyInputs(),
			Graph,
			GraphFailure))
		{
			OutFailure.Phase = TEXT("preflight");
			OutFailure.Diagnostic = GraphFailure.Diagnostic;
			return false;
		}

		UeAgentAuthoringWorkspaceTransaction::FExecutionOptions ExecutionOptions;
		FOperationFailure RequestFailure;
		if (!BuildApplyEntryExecutionOptions(
			RequestId,
			ExecutionOptions,
			RequestFailure))
		{
			OutFailure.Phase = TEXT("preflight");
			OutFailure.Diagnostic = RequestFailure.Diagnostic;
			return false;
		}
		ExecutionOptions.bSaveWhenCallerControlled = bSaveWhenCallerControlled;

		if (ApplyWorkspace(
			WorkspaceContract,
			Workspace,
			Graph,
			UeAgentApplyInputContract::FRegistry::Get(),
			ProviderRegistry,
			ExecutionOptions,
			BackendOptions,
			OutResult))
		{
			if (Deferred && BackendOptions.bPreflightOnly)
			{
				// Keep the native proposal alive, including its private validation
				// package. A discarded batch simply destroys it without publishing.
				const int32 Count = OutResult.Preflight.UnitsChecked;
				*Deferred = [WorkspaceContract, Workspace, Graph = MoveTemp(Graph), ExecutionOptions,
					Options = BackendOptions, Prepared = MoveTemp(OutResult)]
					(FApplyWorkspaceResult& Result, FFailure& Failure) mutable
				{
					Result = MoveTemp(Prepared);
					Options.bPreflightOnly = false;
					if (!ExecutePreparedWorkspace(WorkspaceContract, Workspace, Graph, ExecutionOptions, Options, Result))
						return ProjectFailure(Result, Failure);
					return true;
				};
				OutResult = FApplyWorkspaceResult();
				OutResult.Preflight.UnitsChecked = Count;
			}
			return true;
		}

		return ProjectFailure(OutResult, OutFailure);
	}

bool FGroup::Append(const FString& Package, const UeAgentApplyWorkspaceContract::FContract& SourceContract,
	const UeAgentAuthoringWorkspaceRouter::FWorkspace& Source,
	const UeAgentAuthoringOperationApply::FProviderRegistry& Providers,
	const UeAgentAuthoringOperationApply::FBackendOptions& Options,
	UeAgentAuthoringDiagnostics::FDiagnostic& Error)
{
	using namespace UeAgentAuthoringOperationApply;
	if (Workspace.Units.IsEmpty())
	{
		// Retain the full registered apply policy, including compile, save and rollback.
		// Each constituent also validates its own graph and domain before enlistment.
		Contract = SourceContract;
		Workspace = Source;
		Workspace.Units.Reset();
		Graph.ContractId = Source.ContractId;
	}
	UeAgentAuthoringWorkspaceDependencyGraph::FDependencyGraph Local;
	UeAgentAuthoringWorkspaceDependencyGraph::FGraphFailure GraphFailure;
	if (!UeAgentAuthoringWorkspaceDependencyGraph::BuildDependencyGraph(SourceContract,Source,{},Local,GraphFailure))
	{
		Error=MoveTemp(GraphFailure.Diagnostic);
		return false;
	}
	// The draft planner already ordered packages by their declared dependencies.
	FWorkspaceOperationPreflightProvider Provider(UeAgentApplyInputContract::FRegistry::Get(),Providers);
	for (int32 Index : Local.OrderedUnitIndices)
	{
		Graph.OrderedUnitIndices.Add(Workspace.Units.Num());
		auto& Unit=Workspace.Units.Add_GetRef(Source.Units[Index]);
		Unit.CanonicalUnitKey=Package+TEXT("/")+Unit.CanonicalUnitKey;
		FOperationFailure Failure;
		if (!Provider.PreflightUnit(Unit,Prepared.Add(Unit.CanonicalUnitKey),Failure))
		{
			Error=MoveTemp(Failure.Diagnostic);
			return false;
		}
	}
	if (Options.FinalReadback) Observers.Add(Options.FinalReadback);
	return true;
}

void FGroup::Adopt(FGroup&& Source)
{
	if (Workspace.Units.IsEmpty())
	{
		Contract=MoveTemp(Source.Contract);
		Workspace=MoveTemp(Source.Workspace);
		Graph=MoveTemp(Source.Graph);
	}
	else
	{
		for (int32 Index:Source.Graph.OrderedUnitIndices)
		{
			Graph.OrderedUnitIndices.Add(Workspace.Units.Num());
			Workspace.Units.Add(MoveTemp(Source.Workspace.Units[Index]));
		}
	}
	for (auto& Pair:Source.Prepared) Prepared.Add(Pair.Key,MoveTemp(Pair.Value));
	Observers.Append(MoveTemp(Source.Observers));
}

bool FGroup::PreflightUnit(const UeAgentAuthoringWorkspaceRouter::FWorkspaceUnit& Unit,
	TUniquePtr<UeAgentAuthoringWorkspaceTransaction::IPreparedMutation>& Mutation,
	UeAgentAuthoringWorkspaceTransaction::FOperationFailure&) const
{
	return Prepared.RemoveAndCopyValue(Unit.CanonicalUnitKey,Mutation);
}

bool FGroup::Commit(UeAgentAuthoringWorkspaceTransaction::FExecutionResult& Result)
{
	using namespace UeAgentAuthoringOperationApply;
	using namespace UeAgentAuthoringWorkspaceTransaction;
	FPreflightResult Check;
	if (!PreflightWorkspace(Contract, Workspace, Graph, *this, Check))
	{
		Result.Diagnostic=MoveTemp(Check.Diagnostic);
		return false;
	}
	FExecutionOptions Execution;
	FOperationFailure Failure;
	if (!BuildApplyEntryExecutionOptions(FGuid::NewGuid().ToString(),Execution,Failure))
	{
		Result.Diagnostic=MoveTemp(Failure.Diagnostic);
		return false;
	}
	Execution.bSaveWhenCallerControlled=true;
	FBackendOptions Options;
	Options.TransactionDescription=NSLOCTEXT("UeAgentInterface","PublishProduct","Publish generated animation");
	Options.bRequireJointReadback=true;
	Options.FinalReadback=[this](FOperationFailure& Error)
	{
		for (auto& Read : Observers)
			if (!Read(Error)) return false;
		return true;
	};
	FOperationTransactionBackend Backend(MoveTemp(Options));
	return ExecuteAtomic(Contract,Workspace,Graph,Check,Backend,Execution,Result);
}
}
