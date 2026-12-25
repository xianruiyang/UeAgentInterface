#pragma once

#include "Core/Contract/UeAgentDiagnostic.h"
#include "UeAgentEditDiscovery.h"

namespace UE::UAI::AssetEdit
{
	// Native paths can belong to a projected object. Only the provider knows how to
	// map them to the draft. Keep its address and carry the public failure facts.
	inline bool NativeDraftError(FIssue& Issue, const Contract::FDiagnostic& Error)
	{
		Issue.Code = Error.Code;
		Issue.Message = Error.PublicMessage;
		for (auto* Fact = &Error; Fact; Fact = Fact->PublicCause.Get())
		{
			if (Fact->ActualValue || Fact->ExpectedValue)
				DescribeInvalidField(Issue, Fact->ActualValue, Fact->ExpectedValue);
			if (Fact->CandidateChoices.IsValid())
			{
				if (!Issue.ConstraintEvidence) Issue.ConstraintEvidence = MakeShared<FJsonObject>();
				if (!Issue.ConstraintEvidence->HasField(TEXT("choices")))
					Issue.ConstraintEvidence->SetField(TEXT("choices"), Fact->CandidateChoices);
			}
			const FString& Fix = Fact->RecoveryAction.IsEmpty() ? Fact->SuggestedFix : Fact->RecoveryAction;
			if (!Fix.IsEmpty())
			{
				if (!Issue.ConstraintEvidence) Issue.ConstraintEvidence = MakeShared<FJsonObject>();
				if (!Issue.ConstraintEvidence->HasField(TEXT("fix")))
					Issue.ConstraintEvidence->SetStringField(TEXT("fix"), Fix);
			}
		}
		return false;
	}
}
