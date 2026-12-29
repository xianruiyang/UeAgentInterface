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
		/** Bound locally by ReadDraft. Not a user field or a native identity. */
		FString DraftDirectory;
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
		/** Editor-only reflected identity/units. Never part of editable HJSON. */
		TSharedPtr<FJsonObject> FieldContracts = nullptr;
	};

	/** Only verified changes to keys in a named collection, not a title or search spelling. */
	struct FPublishedKeys
	{
		FString File;
		TArray<FString> Collection;
		TMap<FString,FString> Changes;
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
		TArray<FPublishedKeys> PublishedKeys;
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
	/** Only an explicit boolean marker denotes removal. Absence and null are separate intents. */
	UEAGENTASSETAUTHORING_API bool IsDraftRemoval(const TSharedPtr<FJsonValue>& Value);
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

	/** Named definitions in a business document. "*" traverses a declared map or array of owners.
	 * Paths, labels and candidate support come from the domain, never from a guessed plural or a value. */
	struct FDocumentCollection
	{
		FString File;
		TArray<FString> Path;
		FString Kind;
		bool bAddable = false;
		FString NameField;
		/** The provider checks occupied keys directly on the live owner (e.g. a table row map). */
		bool bNativeKeyLookup = false;
		FString CategoryField;
		/** Optional owning record's source asset, used as a lookup alias, never as a writable key. */
		FString SourceAssetField;
		/** Add search spellings for a loaded class. Put its preferred menu title first. Never load for a query. */
		void (*AppendClassNames)(UClass&, TArray<FString>&) = nullptr;

		static FDocumentCollection Sourced(const FString& FileName, TArray<FString> Prefix, const TCHAR* KindName, const TCHAR* AssetField)
		{
			FDocumentCollection Spec{FileName, MoveTemp(Prefix), KindName};
			Spec.SourceAssetField=AssetField;
			return Spec;
		}

		/** Reflected properties are grouped by category. Only index a provider's declared groups. */
		static FDocumentCollection Properties(const FString& FileName, TArray<FString> Prefix = {TEXT("properties")})
		{
			Prefix.Add(TEXT("*"));
			return {FileName, MoveTemp(Prefix), TEXT("field"), false, {}};
		}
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
		/** Increment when old shard projections must be re-observed despite an unchanged native package. */
		virtual int32 DocumentRevision() const { return 0; }
		/** Static collection routes share lookup and dispatch to the existing native addable query. */
		virtual TArray<FDocumentCollection> Collections() const { return {}; }
		/** Resolve unqualified insertions only. ReadIndex is lazy and returns no document for a live UE query.
		 * Report one insertion address per logical owner, never one per storage shard. */
		virtual bool AppendInsertionOwners(const FTarget&,const TArray<FString>&,
			TFunctionRef<bool(TSharedPtr<FJsonObject>&)> ReadIndex,TArray<FDocumentCollection>&,FIssue&) const { return true; }
		/** A field lookup may also need routes owned by asset-specific child documents. */
		virtual bool AppendFieldCollections(const FTarget&,TArray<FDocumentCollection>&,FIssue&) const {return true;}
		/** Preserve native bulk relationship queries when the provider can collect a whole set at once. */
		virtual bool CollectsRelations(const FJsonObject&, const TArray<FString>&) const { return false; }
		/** New children can be authored alongside their declaring document. The provider
		 * supplies a constrained relative filename and its semantic empty content. */
		virtual bool DeclaredChildren(const FJsonObject&,const FJsonObject&,
			TMap<FString,TSharedPtr<FJsonObject>>&,FIssue&) const {return true;}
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
		/** A provider may opt in to root searches over its document bindings.
		 * For draft queries the document argument contains changed files by name. */
		virtual bool QueryAcrossDocuments(const FJsonObject&) const { return false; }
		/** Opt in only when the provider resolves all requested names inside one native context. */
		virtual bool SharesCandidateMenu(const FString&,const TArray<FString>&) const { return false; }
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
