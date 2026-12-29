#pragma once

#include "UeAgentDocumentProvider.h"
#include "Utilities/AuthoringCore/UeAgentDraftFactoryDeclaration.h"

class UFactory;
namespace UeAgentDetailsAuthoringService { struct FCapturePolicy; }

namespace UE::UAI::AssetEdit
{
/** Single-document domains whose declarations are created by an ordinary, noninteractive editor factory. */
class FNativeDocumentDraft : public IDocumentProvider
{
public:
	FNativeDocumentDraft(FString InType, FString InLabel, FString InFile, UClass* InClass);
	FString TypeId() const override { return Type; }
	const TCHAR* ShardedEntry() const override { return *File; }
	bool Supports(const UClass& Candidate) const override { return &Candidate == AssetClass; }
	TSharedPtr<FJsonObject> CreationCandidate(const FString&) const override;
	bool MatchesCreation(const FJsonObject& Create) const override;
	TSharedPtr<IDraftDeclaration> Declare(const FTarget&, FIssue&) const override;
	bool PrepareEdits(const FTarget&, const TArray<FDocumentEdit>&, TUniquePtr<IPreparedWrite>&, FIssue&) const final;
protected:
	// Only named maps that the native writer rebuilds from the desired set opt in.
	// Operation-based providers must still receive the full removal intent.
	virtual bool UsesCompleteMap(const TArray<FString>& Member) const { return false; }
	virtual bool Read(UObject&, const FTarget&, TSharedPtr<FJsonObject>&, FIssue&) const = 0;
	virtual bool Plan(UObject&, const FTarget&, const TSharedRef<FJsonObject>& Edited,
		const TArray<FDocumentEdit>&, TUniquePtr<IPreparedWrite>&, FIssue&) const = 0;
	bool CaptureDocuments(const FTarget&, const TSet<FString>*, IShardWriter&, FIssue&) const final;
	UObject* Native(const FTarget&, TSharedPtr<IDraftDeclaration>& Seed, FIssue&) const;
	static FString ObjectPath(const FTarget&);
	bool QueryWithRootProperties(const FTarget&, const FJsonObject&, const TArray<FString>&, const FJsonObject*,
		TSharedPtr<FJsonObject>&, FIssue&, const UeAgentDetailsAuthoringService::FCapturePolicy&) const;
	static bool CaptureRootProperties(UObject&, FJsonObject&, const UeAgentDetailsAuthoringService::FCapturePolicy&, FIssue&);
	static bool CollectRootPropertyEdits(UObject&, const TSharedRef<FJsonObject>&, const TArray<FDocumentEdit>&,
		const UeAgentDetailsAuthoringService::FCapturePolicy&, TArray<TSharedPtr<FJsonValue>>&, FIssue&);
private:
	UFactory* Factory() const;
	FString Type;
	FString Label;
	FString File;
	UClass* AssetClass;
};
}
