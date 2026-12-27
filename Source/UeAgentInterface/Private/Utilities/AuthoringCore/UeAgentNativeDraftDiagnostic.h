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
		// A compiler can put the actual fault in a child diagnostic, leaving only
		// a summary at the top. Preserve distinct public reasons and candidate names
		// without projecting native object paths onto the caller's draft.
		TArray<TSharedPtr<FJsonValue>> Related;
		TSet<FString> Seen;
		auto Collect = [&](auto&& Self, const Contract::FDiagnostic& Detail) -> void
		{
			const bool bMessage = !Detail.PublicMessage.IsEmpty() && Detail.PublicMessage != Issue.Message;
			if (bMessage || !Detail.CandidateName.IsEmpty())
			{
				bool bDuplicate = false;
				Seen.Add(Detail.Code + TEXT("\n") + Detail.CandidateName + TEXT("\n") + Detail.PublicMessage, &bDuplicate);
				if (!bDuplicate)
				{
					auto Row = MakeShared<FJsonObject>();
					if (!Detail.Code.IsEmpty() && Detail.Code != Issue.Code) Row->SetStringField(TEXT("code"), Detail.Code);
					if (!Detail.CandidateName.IsEmpty()) Row->SetStringField(TEXT("name"), Detail.CandidateName);
					if (bMessage) Row->SetStringField(TEXT("message"), Detail.PublicMessage);
					Related.Add(MakeShared<FJsonValueObject>(Row));
				}
			}
			for (const auto& Child : Detail.Diagnostics) Self(Self, Child);
			if (Detail.PublicCause) Self(Self, *Detail.PublicCause);
		};
		Collect(Collect, Error);
		if (!Related.IsEmpty())
		{
			if (!Issue.ConstraintEvidence) Issue.ConstraintEvidence = MakeShared<FJsonObject>();
			if (!Issue.ConstraintEvidence->HasField(TEXT("related")))
				Issue.ConstraintEvidence->SetArrayField(TEXT("related"), MoveTemp(Related));
		}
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
