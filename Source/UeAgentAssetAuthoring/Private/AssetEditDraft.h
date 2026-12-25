#pragma once

#include "UeAgentAssetEdit.h"

namespace UE::UAI::AssetEdit
{
	inline constexpr TCHAR PropertyFile[] = TEXT("properties.hjson");
	inline constexpr TCHAR DefinitionFile[] = TEXT("definitions.hjson");

	struct FDraft
	{
		FString Directory;
		FString Provider;
		FTarget Target;
		TSharedPtr<FJsonObject> Baseline;
		TSharedPtr<FJsonObject> FieldContracts;
		bool bEngineChanged=false;
		TArray<uint8> BaselineBytes;
		TArray<uint8> AuthorBytes;
		TSharedPtr<FJsonObject> Authored;
		TSharedPtr<FJsonObject> SavedIntent;
		TArray<uint8> SavedReceipt;
		TArray<uint8> NativeMemberProof;
		TMap<FString,FIoHash> DocumentHashes;
		FString MergeFile = PropertyFile;
	};

	FString DraftRoot();
	FString DraftPath(const FString& Package);
	bool TryResolveDraftPath(const FString& Input, FString& Full);
	void RememberDraftEntry(const FString& Directory, const TCHAR* ShardedEntry);
	bool ReadDraft(const FString& Directory, FDraft& Draft, const IDraftServices& Services, FIssue& Issue, bool bRecover = false);
	bool SelectDocument(const FDraft& Draft, const TCHAR* ShardedEntry, const FString& Selection, FString& File, FIssue& Issue);
bool ResolveDocumentPath(const FString& Input,FString& Directory,FString& File,FIssue& Issue);
	bool ReadDocument(const FDraft& Draft, const FString& File, const IDraftServices& Codec, TSharedPtr<FJsonObject>& Content, FIssue& Issue,
		TSharedPtr<FJsonObject>* OutOpened = nullptr, TArray<uint8>* CompactIfClean = nullptr);
	bool ReadShardBindings(const FDraft& Draft, const FString& File, TSharedPtr<FJsonObject>& Bindings, FIssue& Issue);
	bool ReadProperties(FDraft& Draft, const IDraftServices& Codec, TSharedPtr<FJsonObject>& Properties, FIssue& Issue);
	bool Publish(const FDraft& Draft, const FObservation& Observation, const IDraftServices& Codec, FIssue& Issue);
	bool RefreshFiles(FDraft& Draft, const FObservation& Native, const TSharedPtr<FJsonObject>& Merged, const IDraftServices& Services, FIssue& Issue);
bool RecordNativeSave(FDraft& Draft, const TSharedRef<FJsonObject>& Intent, const IDraftServices& Services, FIssue& Issue,
	FGuid PackageIdentity = {}, const FJsonObject* DocumentBindings = nullptr);
	TArray<uint8> NativeMemberProof(const FString& Package);
	bool PublishShards(FDraft& Draft, const IRootProvider& Provider, const IDraftServices& Codec, FIssue& Issue);
	struct FEditedDocument
	{
		TSharedPtr<FJsonObject> Opened;
		TSharedPtr<FJsonObject> Authored;
		TSharedPtr<FJsonObject> Bindings;
		TArray<uint8> AuthorBytes;
		TArray<uint8> MachineBytes;
		// Sync only. The actual author bytes still match the last clean
		// receipt. Both trees can remain encoded until a merge needs them.
		bool bCleanBytes = false;
		bool bAuthorChanged = false;
		bool bNew = false;
	bool bRetire = false;
	};
	bool ReadEditedDocuments(FDraft& Draft, const IDraftServices& Services, TMap<FString,FEditedDocument>& Documents, FIssue& Issue,
		const TSet<FString>* Selected = nullptr,bool bObserveClean = false);
	bool DecodeEditedDocument(FEditedDocument& Doc,const FString& File,const IDraftServices& Services,FIssue& Issue);
	bool CompareCleanOpening(FEditedDocument& Doc,const FString& File,const FJsonObject& Current,bool& Same,FIssue& Issue);
	bool ObserveSourcePackages(FTarget& Target,const IDraftServices& Services,TSet<FString>& Changed,FIssue& Issue);
	bool AdoptShardIndex(FDraft& Draft,const IDraftServices& Services,FIssue& Issue);
bool RefreshEditedDocuments(FDraft& Draft, TMap<FString,FEditedDocument>& Documents, const IDraftServices& Services, FIssue& Issue,
	const TSet<FString>& AcknowledgedFiles = {},bool bAcknowledge = true);
}
