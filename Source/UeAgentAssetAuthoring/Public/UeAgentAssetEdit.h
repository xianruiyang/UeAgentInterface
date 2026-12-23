// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "IO/IoHash.h"

class UClass;

namespace UE::UAI::AssetEdit
{
	struct FTarget
	{
		FString Package;
		TSharedPtr<FJsonObject> Create;
		/** Native bindings for the selected existing document, when resolving a fresh UE observation. */
		TSharedPtr<FJsonObject> Bindings;
		TMap<FString,FIoHash> SourcePackages;
		/** Packages whose saved bytes differ from this draft's acknowledged observations. */
		TSet<FString> ChangedSourcePackages;
		/** Empty selects the provider's complete representation, including existing drafts. */
		FString ProfileId;
	};

	struct FIssue
	{
		FString Code;
		FString Message;
		TArray<FString> Key;
		int32 Line = 0;
		int32 Column = 0;
		TSharedPtr<FJsonValue> Opened;
		TSharedPtr<FJsonValue> Current;
		TSharedPtr<FJsonValue> Desired;
		TSet<int32> ArrayKeyParts;
		FString File;
		TSharedPtr<FJsonObject> ConstraintEvidence;
		FString Root; // An affected source field may belong to another selected asset.
		bool bPreparationIncomplete = false; // A valid request has no ready native write yet.
	};

	struct FObservation
	{
		TSharedPtr<FJsonObject> Properties;
		TSharedPtr<FJsonObject> Definitions;
		TSharedPtr<FJsonObject> NativeBindings;
	};

	struct FWriteResult
	{
		bool bSaved = false;
		FString State;
		FIssue Issue;
		FGuid PackageIdentity;
		TMap<FString,TSharedPtr<FJsonObject>> DocumentBindings;
	TSharedPtr<FJsonObject> Restoration;
		// Optional result from the observed native product. Resolve after the selected commits settle.
		TFunction<TSharedPtr<FJsonObject>()> Readback;
	};

	/** Immutable, fully checked native changes. No UObject write occurs before Commit. */
	class IPreparedWrite
	{
	public:
		virtual ~IPreparedWrite() = default;
		virtual FWriteResult Commit() = 0;
	};

	/** A factory object owned entirely by the current preflight. */
	class IDraftDeclaration
	{
	public:
		virtual ~IDraftDeclaration()=default;
		virtual UObject* Object() const=0;
		virtual UClass* GeneratedClass() const{return nullptr;}
	};

	/** Consume and release a complete business document before the next native owner is visited. */
	class IShardWriter
	{
	public:
		virtual ~IShardWriter() = default;
		virtual bool Put(const FString& RelativeFile, const TSharedRef<FJsonObject>& Content,
			const TSharedPtr<FJsonObject>& NativeBindings, FIssue& Issue) = 0;
		/** Transfer an immutable, detached document. The writer may finish encoding it
		 * while the provider reads the next owner, and joins before publication. */
		virtual bool PutOwned(const FString& RelativeFile, TSharedRef<FJsonObject>&& Content,
			const TSharedPtr<FJsonObject>& NativeBindings, FIssue& Issue)
		{
			return Put(RelativeFile, Content, NativeBindings, Issue);
		}
		virtual void TrackPackage(const FString& Package) = 0;
	};

	UEAGENTASSETAUTHORING_API TSharedPtr<FJsonValue> ReadDraftValue(const TSharedPtr<FJsonObject>& Root,const TArray<FString>& Key);
	UEAGENTASSETAUTHORING_API void WriteDraftValue(const TSharedPtr<FJsonObject>& Root,const TArray<FString>& Key,const TSharedPtr<FJsonValue>& Value);

	/** A durable field location and the three observations used to prepare a native edit. */
	struct FDocumentEdit
	{
		FString File;
		TArray<FString> Key;
		TSharedPtr<FJsonValue> Opened;
		TSharedPtr<FJsonValue> Desired;
		TSharedPtr<FJsonValue> Current;
		TSharedPtr<FJsonObject> Bindings;
		/** Absolute keys of descendants whose native instance was replaced. */
		TArray<TArray<FString>> Replaced;
	};

	/** Native ownership of a root's reflected fields. The workspace owns files and publishing. */
	class IRootProvider
	{
	public:
		virtual ~IRootProvider() = default;
		virtual FString TypeId() const = 0;
		/** Producers can consume selected declarations and prepare derived writes before the product's normal native provider. */
		virtual int32 PreparationPhase() const { return 0; }
		virtual bool PrepareRelated(const FTarget&,const TSet<FString>&,TUniquePtr<IPreparedWrite>&,FIssue&) const {return true;}
		/** Choose the business document used for an unqualified domain query. */
		virtual FString PreferredSearchFile(const FJsonObject&) const { return {}; }
		/** Materialize an explicitly selected native member into a sparse editable document. */
		virtual bool SeedLocation(const FTarget&, const FString&, const TArray<FString>&, const TSharedPtr<FJsonObject>&) const { return false; }
		virtual TArray<FString> OptionalProfiles() const { return {}; }
		virtual bool IsFallback() const { return false; }
		virtual const TCHAR* ShardedEntry() const { return nullptr; }
		/** Can observe and reconcile a named business file independently of its sibling documents. */
		virtual bool SupportsDocumentSelection() const { return false; }
		virtual bool ObserveShards(const FTarget&, IShardWriter&, FIssue&) const { return false; }
		virtual bool ObserveEdits(const FTarget&, TArray<FDocumentEdit>&, FIssue&) const { return false; }
		virtual bool ObserveAffected(const FTarget&, TArray<FDocumentEdit>&, FIssue&) const { return false; }
		/** Collect the saved packages that determine inherited or composed native values. */
		virtual void RefreshSourcePackages(FTarget&) const {}
		virtual bool ChangesSince(const FTarget&,const FString&,const TSet<FString>&,TArray<FDocumentEdit>&,FIssue&) const { return true; }
		virtual void AcceptChanges(const FTarget&,const FString&) const {}
		virtual bool PrepareEdits(const FTarget&, const TArray<FDocumentEdit>&, TUniquePtr<IPreparedWrite>&, FIssue&) const { return false; }
		virtual bool Supports(const UClass& AssetClass) const = 0;
		virtual TSharedPtr<FJsonObject> CreationCandidate(const FString& Folder) const = 0;
		virtual TArray<TSharedPtr<FJsonValue>> CreationInputs() const { return {}; }
		virtual bool MatchesCreation(const FJsonObject& Create) const = 0;
		virtual TSharedPtr<IDraftDeclaration> Declare(const FTarget&,FIssue&) const {return nullptr;}
		virtual bool Observe(const FTarget& Target, FObservation& Out, FIssue& Issue) const = 0;
		virtual bool ObserveFields(const FTarget&, const TSet<FName>&, FObservation&, FIssue& Issue) const
		{
			Issue = {TEXT("field_observation_unavailable"), TEXT("The selected editor cannot verify these fields independently.")};
			return false;
		}
		virtual bool Query(const FTarget& Target, const FJsonObject& Request, const TArray<FString>& Key,
			const FJsonObject* Draft, TSharedPtr<FJsonObject>& Result, FIssue& Issue) const = 0;
		virtual bool Prepare(const FTarget& Target, const TSharedRef<FJsonObject>& Changes,
			TUniquePtr<IPreparedWrite>& Out, FIssue& Issue) const = 0;
	};

	/** One managed file's accepted old bytes and desired new bytes. Unset means absent. */
	struct FFileChange
	{
		FString File;
		TOptional<TArray<uint8>> Before;
		TOptional<TArray<uint8>> After;
	};

	class IDraftServices
	{
	public:
		virtual ~IDraftServices() = default;
		virtual bool Decode(const FString& Text, const FString& File, TSharedPtr<FJsonObject>& Out, FIssue& Issue) const = 0;
		virtual bool Encode(const TSharedRef<FJsonObject>& Object, FString& Text, FIssue& Issue) const = 0;
		virtual bool Install(const FString& Directory, TArray<FFileChange>& Changes, FIssue& Issue) const = 0;
		virtual bool Recover(const FString& Directory, FIssue& Issue) const = 0;
		/** Enumerate the actual native content-browser menu for this target folder. */
		virtual bool CreationMenu(const FString& Folder,TArray<TSharedPtr<FJsonObject>>& Choices,FIssue& Issue) const = 0;
		/** Return actual bytes when the installed author file differs from the accepted digest. */
		virtual bool ReadCandidate(const FString& Directory, const FString& File, FIoHash Accepted,
			TOptional<TArray<uint8>>& Changed, FIssue& Issue, FIoHash* Digest = nullptr) const = 0;
	};

	UEAGENTASSETAUTHORING_API void RegisterProvider(TSharedRef<IRootProvider> Provider);
	UEAGENTASSETAUTHORING_API void UnregisterProvider(const FString& Type);
	UEAGENTASSETAUTHORING_API bool IsAssetDraftDirectory(const FString& Directory);
	UEAGENTASSETAUTHORING_API bool ReadDocumentIntents(const FString& Directory,const FString& Package,const IRootProvider& Provider,
		const IDraftServices& Services,FTarget& Target,TArray<FDocumentEdit>& Edits,FIssue& Issue);
	UEAGENTASSETAUTHORING_API bool ReadBoundDocumentIntents(const FString& Directory,const FString& Package,const IDraftServices& Services,TArray<FDocumentEdit>& Edits,FIssue& Issue);
	UEAGENTASSETAUTHORING_API bool ReadLocalInputs(const FString& Directory,const FString& File,
		TArray<FDocumentEdit>& Inputs,const IDraftServices& Services,FIssue& Issue);
	UEAGENTASSETAUTHORING_API TSharedRef<FJsonObject> Execute(FName Command, const FJsonObject& Request, const IDraftServices& Services);
}
