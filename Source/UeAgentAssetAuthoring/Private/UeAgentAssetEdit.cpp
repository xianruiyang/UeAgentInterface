#include "UeAgentAssetEdit.h"
#include "UeAgentAssetSearchText.h"
#include "UeAgentFieldEffects.h"
#include "UeAgentJsonFields.h"
#include "UeAgentAssetPreviewDraft.h"
#include "UeAgentDraftBindings.h"

#include "AssetEditDraft.h"
#include "AssetEditChanges.h"
#include "AssetEditCollections.h"
#include "AssetEditMerge.h"
#include "AssetEditDocuments.h"
#include "AssetEditSearch.h"
#include "UeAgentEditDiscovery.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "HAL/FileManager.h"
#include "Modules/ModuleManager.h"
#include "Misc/PackageName.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"

namespace UE::UAI::AssetEdit
{
	static thread_local TSet<FName>* ActiveFieldEffects=nullptr;
	FFieldEffectScope::FFieldEffectScope(TSet<FName>& In) : Previous(ActiveFieldEffects) { ActiveFieldEffects=&In; }
	FFieldEffectScope::~FFieldEffectScope() { ActiveFieldEffects=Previous; }
	void FFieldEffectScope::Observe(FName Field) { if (ActiveFieldEffects) ActiveFieldEffects->Add(Field); }

	namespace
	{
		TMap<FString, TSharedRef<IRootProvider>>& Providers()
		{
			static TMap<FString, TSharedRef<IRootProvider>> Registry;
			return Registry;
		}

		struct FLocation
		{
			FString Root;
			FString File;
			TArray<FString> Key;
			TArray<TSharedPtr<FJsonValue>> SourceKey;
			bool bFolder = false;
			bool bImplicitFile = false;
		};


		bool ReadLocation(const FJsonObject& Request, FLocation& At, bool bForFind = false)
		{
			const auto Value = Request.TryGetField(TEXT("at"));
			if (!Value) return true;
			if (Value->Type == EJson::String) { At.Root = Value->AsString(); return !At.Root.IsEmpty(); }
			if (Value->Type != EJson::Object) return false;
			const auto Object = Value->AsObject();
			At.bFolder = Object->TryGetStringField(TEXT("folder"), At.Root);
			if (!At.bFolder && !Object->TryGetStringField(TEXT("root"), At.Root)) return false;
			Object->TryGetStringField(TEXT("file"), At.File);
			if (Object->HasField(TEXT("key")))
			{
				const TArray<TSharedPtr<FJsonValue>>* Key = nullptr;
				// Bare keys use a unique declared owner. [] explicitly selects the entry.
				// A plain root without a key continues to search the whole workspace.
				At.bImplicitFile = bForFind && !At.bFolder && !Object->HasField(TEXT("file"));
				if ((!At.bImplicitFile && At.File.IsEmpty()) || !Object->TryGetArrayField(TEXT("key"), Key)) return false;
				for (const auto& Part : *Key)
				{
					if (Part->Type == EJson::String) At.Key.Add(Part->AsString());
					else if (Part->Type == EJson::Number)
					{
						const double Index = Part->AsNumber();
						if (Index < 0 || Index > MAX_int32 || Index != static_cast<int32>(Index)) return false;
						At.Key.Add(FString::FromInt(static_cast<int32>(Index)));
					}
					else return false;
				}
				At.SourceKey = *Key;
			}
			return !At.Root.IsEmpty();
		}

		TSharedRef<FJsonObject> Location(const FString& Root, const FString& File, const TArray<FString>& Key)
		{
			auto At = MakeShared<FJsonObject>();
			At->SetStringField(TEXT("root"), Root);
			if (!File.IsEmpty()) At->SetStringField(TEXT("file"), File);
			if (!Key.IsEmpty())
			{
				TArray<TSharedPtr<FJsonValue>> Keys;
				for (const FString& Name : Key) Keys.Add(MakeShared<FJsonValueString>(Name));
				At->SetArrayField(TEXT("key"), MoveTemp(Keys));
			}
			return At;
		}

		TSharedRef<FJsonObject> State(const FString& Name)
		{
			auto Result = MakeShared<FJsonObject>();
			Result->SetStringField(TEXT("status"), Name);
			return Result;
		}

		TSharedRef<FJsonObject> Diagnostic(const FIssue& Issue, const FString& Root, const FString& File = PropertyFile)
		{
			auto Out = MakeShared<FJsonObject>();
			Out->SetStringField(TEXT("code"), Issue.Code);
			Out->SetStringField(TEXT("message"), Issue.Message);
			const FString& IssueRoot = Issue.Root.IsEmpty() ? Root : Issue.Root;
			if (!IssueRoot.IsEmpty())
			{
				auto Address = Location(IssueRoot,Issue.File.IsEmpty() ? File : Issue.File,Issue.Key);
				if (!Issue.ArrayKeyParts.IsEmpty())
				{
					auto Key = Address->GetArrayField(TEXT("key"));
					for (const int32 Part : Issue.ArrayKeyParts) if (Key.IsValidIndex(Part))
						Key[Part] = MakeShared<FJsonValueNumber>(FCString::Atoi(*Issue.Key[Part]));
					Address->SetArrayField(TEXT("key"),MoveTemp(Key));
				}
				Out->SetObjectField(TEXT("at"),Address);
			}
			if (Issue.Line > 0) Out->SetNumberField(TEXT("line"), Issue.Line);
			if (Issue.Column > 0) Out->SetNumberField(TEXT("column"), Issue.Column);
			if (Issue.Opened) Out->SetField(TEXT("opened"),Issue.Opened);
			if (Issue.Current) Out->SetField(TEXT("current"),Issue.Current);
			if (Issue.Desired) Out->SetField(TEXT("desired"),Issue.Desired);
			if (Issue.ConstraintEvidence)
				for (const TCHAR* Name:{TEXT("classification"),TEXT("window"),TEXT("expected"),TEXT("actual"),TEXT("unit"),TEXT("reference"),TEXT("control"),TEXT("missing"),TEXT("iterations"),TEXT("expected_type"),TEXT("actual_type"),TEXT("choices"),TEXT("fix"),TEXT("related"),TEXT("options")})
					if (const auto Detail=Issue.ConstraintEvidence->TryGetField(Name)) Out->SetField(Name,Detail);
			AppendRemedy(Issue, *Out);
			return Out;
		}

		TSharedRef<FJsonObject> Reject(const FIssue& Issue, const FString& Root = {}, const FString& File = {})
		{
			auto Out = State(TEXT("rejected"));
			Out->SetArrayField(TEXT("issues"), {MakeShared<FJsonValueObject>(Diagnostic(Issue, Root, File))});
			return Out;
		}

		bool Occupied(const FString& Package)
		{
			if (FPackageName::DoesPackageExist(Package)) return true;
			UPackage* Resident = FindPackage(nullptr, *Package);
			if (!Resident) return false;
			TArray<UObject*> Objects;
			GetObjectsWithOuter(Resident, Objects, false);
			return Resident->IsDirty() || Objects.ContainsByPredicate([](const UObject* Object){return Object && Object->IsAsset();});
		}

		IAssetRegistry& AssetRegistry()
		{
			return FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
		}

		// Merging zero optional inputs must preserve the factory's original
		// selection, also when reopening a draft written by an older client.
		TSharedPtr<FJsonObject> CreationSelection(const TSharedPtr<FJsonObject>& Create)
		{
			const TSharedPtr<FJsonObject>* Inputs = nullptr;
			if (!Create || !Create->TryGetObjectField(TEXT("inputs"), Inputs) || !(*Inputs)->Values.IsEmpty()) return Create;
			auto Result = MakeShared<FJsonObject>(*Create);
			Result->RemoveField(TEXT("inputs"));
			return Result;
		}

		// A factory may load a package by its short reference, while the native
		// document records the full object path. Use one identity for both the
		// creation request and its saved draft. Never reinterpret arbitrary strings
		// or drop the object name of an explicitly selected export.
		TSharedPtr<FJsonObject> CanonicalCreation(const TSharedPtr<FJsonObject>& Selection, const IRootProvider& Provider)
		{
			auto Create = CreationSelection(Selection);
			const TSharedPtr<FJsonObject>* Inputs = nullptr;
			if (!Create || !Create->TryGetObjectField(TEXT("inputs"), Inputs)) return Create;
			TSharedPtr<FJsonObject> Updated;
			for (const auto& Spec : Provider.CreationInputs())
			{
				TArray<FString> Path;
				FString Type, Package;
				if (!Spec || Spec->Type != EJson::Object ||
					!Spec->AsObject()->TryGetStringArrayField(TEXT("key"), Path) ||
					Path.Num() != 2 || Path[0] != TEXT("inputs") ||
					!Spec->AsObject()->TryGetStringField(TEXT("type"), Type) ||
					!(*Inputs)->TryGetStringField(Path[1], Package) ||
					!FPackageName::IsValidLongPackageName(Package)) continue;
				const FString ObjectPath = Package + TEXT(".") + FPackageName::GetLongPackageAssetName(Package);
				const FAssetData Data = AssetRegistry().GetAssetByObjectPath(FSoftObjectPath(ObjectPath));
				const UClass* Class = Data.IsValid() ? Data.GetClass() : nullptr;
				if (!Class)
					if (const auto* Object = FindObject<UObject>(nullptr, *ObjectPath)) Class = Object->GetClass();
				while (Class && Class->GetName() != Type) Class = Class->GetSuperClass();
				if (!Class) continue;
				if (!Updated) Updated = MakeShared<FJsonObject>(**Inputs);
				Updated->SetStringField(Path[1], ObjectPath);
			}
			if (!Updated) return Create;
			auto Result = MakeShared<FJsonObject>(*Create);
			Result->SetObjectField(TEXT("inputs"), Updated);
			return Result;
		}

		TSharedPtr<IRootProvider> Resolve(const FTarget& Target, FIssue& Issue)
		{
			const bool bOccupied = Occupied(Target.Package);
			if (Target.Create && bOccupied)
			{
				Issue = {TEXT("already_exists"), TEXT("The target package is already occupied.")};
				return nullptr;
			}
			UClass* Class = nullptr;
			if (!Target.Create)
			{
				if (bOccupied)
				{
					const FString Path = Target.Package + TEXT(".") + FPackageName::GetLongPackageAssetName(Target.Package);
					const FAssetData Record = AssetRegistry().GetAssetByObjectPath(FSoftObjectPath(Path));
					if (Record.IsValid()) Class = Record.GetClass();
					if (!Class)
					{
						if (const UObject* Resident = FindObject<UObject>(nullptr, *Path)) Class = Resident->GetClass();
					}
				}
				if (!Class)
				{
					Issue = {TEXT("not_found"), TEXT("The selected asset could not be opened.")};
					return nullptr;
				}
			}
			TSharedPtr<IRootProvider> Fallback;
			for (const auto& Pair : Providers())
			{
				if (!(Target.Create ? Pair.Value->MatchesCreation(*Target.Create) : Pair.Value->Supports(*Class))) continue;
				if (!Pair.Value->IsFallback()) return Pair.Value;
				Fallback=Pair.Value;
			}
			if (Fallback) return Fallback;
			Issue = {TEXT("unsupported_asset"), TEXT("No editing provider has claimed this asset type or factory selection.")};
			return nullptr;
		}

		TMap<FString,TSet<FString>> OpenDirectories;
		TSet<FString> PackagesWithProfileDrafts;
		void ExistingProfileDrafts(const FString& Directory,TArray<FString>& Choices)
		{
			for (const auto& Pair : Providers())
				for (const auto& Profile : Pair.Value->OptionalProfiles())
				{
					const FString Alternative=Directory+TEXT(".")+Profile;
					if (IFileManager::Get().DirectoryExists(*Alternative)) Choices.AddUnique(Alternative);
				}
		}
		// A persisted draft can be queried before asset.open in a new editor
		// session. Resolve its address once, not once per hit or relation.
		void RememberOpenedDraft(const FDraft& Draft, bool bExplicitOpen)
		{
			const FString& Package=Draft.Target.Package;
			if (!bExplicitOpen)
			{
				if (const auto* Known=OpenDirectories.Find(Package); Known && Known->Contains(Draft.Directory)) return;
				FString Canonical=DraftPath(Package);
				if (!Draft.Target.ProfileId.IsEmpty()) Canonical+=TEXT(".")+Draft.Target.ProfileId;
				if (!FPaths::IsSamePath(Draft.Directory,Canonical)) return;
			}
			OpenDirectories.FindOrAdd(Package).Add(Draft.Directory);
			if (!Draft.Target.ProfileId.IsEmpty()) PackagesWithProfileDrafts.Add(Package);
			else if (!PackagesWithProfileDrafts.Contains(Package))
			{
				TArray<FString> Alternatives;
				ExistingProfileDrafts(Draft.Directory,Alternatives);
				if (!Alternatives.IsEmpty()) PackagesWithProfileDrafts.Add(Package);
			}
		}
		TSharedPtr<IDocumentProvider> PreviewProvider;

		bool SupportsPreview(const FTarget& Target)
		{
			if (!PreviewProvider || Target.Create) return false;
			const FString Path=Target.Package+TEXT(".")+FPackageName::GetShortName(Target.Package);
			const auto* Object=FindObject<UObject>(nullptr,*Path);
			const auto* Class=Object ? Object->GetClass() : AssetRegistry().GetAssetByObjectPath(FSoftObjectPath(Path)).GetClass();
			return Class && PreviewProvider->Supports(*Class);
		}
		bool OpenPreview(const FDraft& Content,const IDraftServices& Services,FDraft& Preview,TArray<FIssue>& Conflicts,FIssue& Issue)
		{
			const FString Directory=Content.Directory/TEXT("preview");
			if (IFileManager::Get().DirectoryExists(*Directory))
				return ReadDraft(Directory,Preview,Services,Issue,true) && SyncDocuments(Preview,*PreviewProvider,Services,Conflicts,Issue,true);
			Preview.Directory=Directory;
			Preview.Target.Package=Content.Target.Package;
			Preview.Provider=PreviewProvider->TypeId();
			return PublishShards(Preview,*PreviewProvider,Services,Issue);
		}
		FIssue PreviewIssue(FIssue Issue)
		{
			Issue.File=TEXT("preview")/(Issue.File.IsEmpty() ? FString(TEXT("index.hjson")) : Issue.File);
			return Issue;
		}

		TSharedPtr<FJsonValue> AtKey(const TSharedPtr<FJsonObject>& Document,const TArray<TSharedPtr<FJsonValue>>& Key)
		{
			if (!Document) return nullptr;
			TSharedPtr<FJsonValue> Value=MakeShared<FJsonValueObject>(Document);
			for (const auto& Part : Key)
			{
				if (!Value) return nullptr;
				if (Part->Type==EJson::String && Value->Type==EJson::Object) Value=Value->AsObject()->TryGetField(Part->AsString());
				else if (Part->Type==EJson::Number && Value->Type==EJson::Array)
				{
					const int32 Index=static_cast<int32>(Part->AsNumber());
					Value=Value->AsArray().IsValidIndex(Index) ? Value->AsArray()[Index] : nullptr;
				}
				else return nullptr;
			}
			return Value;
		}

		TSharedRef<FJsonObject> MissingSource(const FIssue& Issue,const FString& Root,const FString& File={})
		{
			auto Out=Reject(Issue,Root,File);
			auto Missing=MakeShared<FJsonObject>();
			Missing->SetObjectField(TEXT("at"),Location(Root,File,Issue.Key));
			Missing->SetStringField(TEXT("reason"),Issue.Code);
			Out->SetArrayField(TEXT("unexamined"),{MakeShared<FJsonValueObject>(Missing)});
			return Out;
		}

		bool ParsePackage(const FString& Name, FString& Package)
		{
			Package = FPackageName::ObjectPathToPackageName(Name);
			if (!FPackageName::IsValidLongPackageName(Package)) return false;
			return Name == Package || Name == Package + TEXT(".") + FPackageName::GetLongPackageAssetName(Package);
		}

		bool SyncExisting(FDraft& Draft, const IRootProvider& Provider, const IDraftServices& Services,
			TArray<FIssue>& Conflicts, FIssue& Issue, bool bPublish = true,const TSet<FString>& SelectedFiles = {},
			FEditFeedback* Feedback = nullptr)
		{
			if (Draft.Target.Create) return true;
			if (Provider.ShardedEntry()) return SyncDocuments(Draft,Provider,Services,Conflicts,Issue,bPublish,SelectedFiles);
			const auto Events = UnpublishedChanges(Draft.Target.Package,Draft.Directory);
			const uint64 Boundary = AssetEventBoundary();
			if (Events.bRootReplaced)
			{ Issue = {TEXT("target_replaced"),TEXT("The native object at this location was replaced. Re-select its current object.")}; return false; }
			if (!Draft.bEngineChanged && !Events.bObserveRoot && Events.Fields.IsEmpty() && !Draft.SavedIntent) return true;
			TSharedPtr<FJsonObject> Authored;
			if (!ReadProperties(Draft,Services,Authored,Issue)) return false;
			auto Fields = Events.Fields;
			if (Draft.SavedIntent) for (const auto& Group : Draft.SavedIntent->Values)
				if (Group.Value->Type == EJson::Object) for (const auto& P : Group.Value->AsObject()->Values) Fields.Add(FName(*P.Key));
			FObservation Current;
			if (!ReadCurrent(Draft,Provider,(Draft.bEngineChanged || Events.bObserveRoot) ? nullptr : &Fields,Current,Issue)) return false;
			if (Feedback) Feedback->Observe(Current.Properties);
			if (!Draft.SavedIntent && !CheckMembers(Draft,Current,Events,Issue))
			{
				Conflicts.Add(Issue);
				return true;
			}
			const auto Original=Draft.Authored;
			if (!RebaseFieldIdentities(Draft,Current,nullptr,Issue)) return false;
			auto Merge = MergeFields(Draft,*Current.Properties,nullptr);
			Draft.Authored=Original; // compare with bytes actually on disk
			Draft.FieldContracts=Current.FieldContracts;
			Current.Properties = Merge.Baseline;
			Conflicts = MoveTemp(Merge.Issues);
			if (bPublish && !RefreshFiles(Draft,Current,Merge.Authored,Services,Issue)) return false;
			if (bPublish && Conflicts.IsEmpty()) MarkObserved(Draft.Target.Package,Draft.Directory,Boundary);
			Draft.Authored = MoveTemp(Merge.Authored);
			Draft.Baseline = MoveTemp(Merge.Baseline);
			Draft.Target.Bindings = Current.NativeBindings;
			return true;
		}

		TSharedRef<FJsonObject> MissingBaseline(const FString& Directory, FString Package, const FIssue& Cause, const IDraftServices& Services)
		{
			if (Cause.Code != TEXT("baseline_missing") || !IFileManager::Get().FileExists(*(Directory / PropertyFile))) return Reject(Cause,Directory);
			if (Package.IsEmpty())
			{
				FString Relative = FPaths::ConvertRelativePathToFull(Directory);
				if (!FPaths::MakePathRelativeTo(Relative,*(DraftRoot()+TEXT("/"))) || !ParsePackage(TEXT("/")+Relative,Package)) return Reject(Cause,Directory);
			}
			FDraft Fresh;
			Fresh.Target.Package = Package;
			FIssue Issue;
			const auto Provider = Resolve(Fresh.Target,Issue);
			if (!Provider || Provider->ShardedEntry()) return Reject(Cause,Directory);
			Fresh.Provider = Provider->TypeId();
			Fresh.Directory = Directory + TEXT(".current");
			for (int32 N=2; IFileManager::Get().DirectoryExists(*Fresh.Directory); ++N)
			{
				FDraft Existing;
				TSharedPtr<FJsonObject> Visible;
				if (ReadDraft(Fresh.Directory,Existing,Services,Issue) && Existing.Target.Package == Package && ReadProperties(Existing,Services,Visible,Issue)
					&& SameDocumentValue(FJsonValueObject(Existing.Baseline),FJsonValueObject(Visible))) break;
				Fresh.Directory = Directory + TEXT(".current") + FString::FromInt(N);
			}
			const uint64 Boundary = AssetEventBoundary();
			FObservation Current;
			if (!Provider->Observe(Fresh.Target,Current,Issue)) return Reject(Issue,Directory);
			if (IFileManager::Get().DirectoryExists(*Fresh.Directory))
			{
				FDraft Existing;
				TSharedPtr<FJsonObject> Visible;
				if (!ReadDraft(Fresh.Directory,Existing,Services,Issue,true) || !ReadProperties(Existing,Services,Visible,Issue) ||
					!SameDocumentValue(FJsonValueObject(Existing.Baseline), FJsonValueObject(Visible)) ||
					!RefreshFiles(Existing,Current,Current.Properties,Services,Issue)) return Reject(Cause,Directory);
			}
			else if (!Publish(Fresh,Current,Services,Issue)) return Reject(Issue,Directory);
			MarkObserved(Package,Fresh.Directory,Boundary);
			auto Result = MakeShared<FJsonObject>();
			Result->SetStringField(TEXT("draft"),Directory);
			Result->SetStringField(TEXT("file"),PropertyFile);
			auto Detail = Diagnostic(Cause,Directory);
			Detail->SetObjectField(TEXT("current"),Location(Fresh.Directory,PropertyFile,{}));
			Result->SetArrayField(TEXT("issues"),{MakeShared<FJsonValueObject>(Detail)});
			return Result;
		}

		TSharedRef<FJsonObject> Open(const FJsonObject& Request, const FLocation& At, const IDraftServices& Codec)
		{
			FDraft Draft;
			FIssue Issue;
			TArray<FIssue> Conflicts;
			if (At.bFolder || At.Root.IsEmpty()) return Reject({TEXT("invalid_location"), TEXT("Choose an asset path or an open draft.")});
			FString Profile;
			const bool bSelectProfile = Request.HasField(TEXT("profile_id"));
			if (bSelectProfile && (!Request.TryGetStringField(TEXT("profile_id"),Profile) || Profile.IsEmpty()))
				return Reject({TEXT("invalid_profile"),TEXT("Supply a draft profile name.")},At.Root);
			if (Profile == TEXT("llm_authoring")) Profile.Reset();
			const TSharedPtr<FJsonObject>* Create = nullptr;
			if (Request.HasField(TEXT("create")) && !Request.TryGetObjectField(TEXT("create"), Create))
				return Reject({TEXT("invalid_factory"), TEXT("Use the creation selection returned by asset.find.")}, At.Root);
			if (Create)
			{
				FString Type;
				if (!(*Create)->TryGetStringField(TEXT("type"), Type) || Type.IsEmpty())
					return Reject({TEXT("missing_creation_input"), TEXT("Select a creation type returned by the content folder query.")}, At.Root);
			}
			FString BoundRoot;
			if (TryResolveDraftPath(At.Root, BoundRoot))
			{
				if (Create) return Reject({TEXT("invalid_location"), TEXT("New asset drafts require a target package path.")}, At.Root);
				if (!ReadDraft(BoundRoot, Draft, Codec, Issue,true)) return MissingBaseline(BoundRoot,{},Issue,Codec);
				if (bSelectProfile && Profile != Draft.Target.ProfileId)
					return Reject({TEXT("draft_profile_mismatch"),TEXT("Select the asset package to open a different profile.")},At.Root);
			}
			else
			{
				if (!ParsePackage(At.Root, Draft.Target.Package)) return Reject({TEXT("invalid_location"), TEXT("Use a valid UE asset package path.")}, At.Root);
				Draft.Directory = DraftPath(Draft.Target.Package);
				Draft.Target.Create = Create ? CreationSelection(*Create) : nullptr;
				Draft.Target.ProfileId = Profile;
				if (!Profile.IsEmpty())
				{
					const auto Provider = Resolve(Draft.Target,Issue);
					if (!Provider) return Reject(Issue,At.Root);
					if (!Provider->OptionalProfiles().Contains(Profile))
						return Reject({TEXT("unsupported_profile"),TEXT("This asset does not support the selected draft profile.")},At.Root);
					Draft.Directory += TEXT(".") + Profile;
				}
				if (Create && Occupied(Draft.Target.Package))
					return Reject({TEXT("already_exists"), TEXT("The target package is already occupied.")}, At.Root);
				if (IFileManager::Get().DirectoryExists(*Draft.Directory))
				{
					const FString BoundDirectory = Draft.Directory, BoundPackage = Draft.Target.Package;
					if (!ReadDraft(BoundDirectory, Draft, Codec, Issue,true)) return MissingBaseline(BoundDirectory,BoundPackage,Issue,Codec);
					if (Draft.Target.Package!=BoundPackage || Draft.Target.ProfileId!=Profile)
						return Reject({TEXT("draft_profile_mismatch"),TEXT("The existing draft is bound to another package or profile.")},BoundDirectory);
					if (!Create && Draft.Target.Create && !Occupied(Draft.Target.Package))
						return Reject({TEXT("not_found"), TEXT("The asset has not been created. Open its existing draft by directory.")}, At.Root);
					if (Create)
					{
						const auto* Recorded = Providers().Find(Draft.Provider);
						if (!Recorded || !Draft.Target.Create || !FJsonValue::CompareEqual(
							FJsonValueObject(CanonicalCreation(*Create, **Recorded)),
							FJsonValueObject(CanonicalCreation(Draft.Target.Create, **Recorded))))
							return Reject({TEXT("draft_exists"), TEXT("A draft for another creation selection occupies this location.")}, Draft.Directory);
					}
				}
				else
				{
					const double Started = FPlatformTime::Seconds();
					const auto Provider = Resolve(Draft.Target, Issue);
					if (!Provider) return Reject(Issue, At.Root);
					Draft.Provider = Provider->TypeId();
					Draft.Target.Create = CanonicalCreation(Draft.Target.Create, *Provider);
					if (Provider->ShardedEntry())
					{
						if (!PublishShards(Draft, *Provider, Codec, Issue)) return Reject(Issue, At.Root);
						Provider->AcceptChanges(Draft.Target,Draft.Directory);
					}
					else
					{
						const uint64 Boundary = AssetEventBoundary();
						FObservation Observation;
						if (!Provider->Observe(Draft.Target, Observation, Issue)) return Reject(Issue, At.Root);
						const double Observed = FPlatformTime::Seconds();
						if (!Publish(Draft, Observation, Codec, Issue)) return Reject(Issue, At.Root);
						if (!Draft.Target.Create) MarkObserved(Draft.Target.Package,Draft.Directory,Boundary);
						UE_LOG(LogTemp, Display, TEXT("Asset edit cold open provider=%s native_and_layout=%.6fs publish=%.6fs"),
							*Draft.Provider, Observed - Started, FPlatformTime::Seconds() - Observed);
					}
				}
			}
			const auto* Provider = Providers().Find(Draft.Provider);
			if (!Provider) return Reject({TEXT("unsupported_asset"), TEXT("The asset editor for this draft is unavailable.")}, Draft.Directory);
			if ((*Provider)->ShardedEntry() && Draft.Baseline && !Draft.Baseline->HasField(TEXT("documents")) &&
				!PublishShards(Draft,**Provider,Codec,Issue)) return Reject(Issue,Draft.Directory);
			const bool bPreview=At.File.StartsWith(TEXT("preview/"));
			TSet<FString> SelectedFiles;
			if ((*Provider)->SupportsDocumentSelection() && !At.File.IsEmpty() && !bPreview)
			{
				const TSharedPtr<FJsonObject>* Known=nullptr;
				if (Draft.Baseline && Draft.Baseline->TryGetObjectField(TEXT("documents"),Known) && (*Known)->HasField(At.File))
					SelectedFiles.Add(At.File);
			}
			if (!Draft.BaselineBytes.IsEmpty() && !SyncExisting(Draft,**Provider,Codec,Conflicts,Issue,true,SelectedFiles)) return Reject(Issue,Draft.Directory,At.File);
			FDraft Preview;
			if (SupportsPreview(Draft.Target) && SelectedFiles.IsEmpty())
			{
				TArray<FIssue> PreviewConflicts;
				if (!OpenPreview(Draft,Codec,Preview,PreviewConflicts,Issue))
				{
					if (bPreview) return Reject(PreviewIssue(Issue),Draft.Directory);
					Conflicts.Add(PreviewIssue(Issue));
					Preview.Directory.Reset();
				}
				for (auto& Conflict:PreviewConflicts) Conflicts.Add(PreviewIssue(MoveTemp(Conflict)));
			}
			if (bPreview && Preview.Directory.IsEmpty())
				return Reject({TEXT("preview_unavailable"),TEXT("The selected asset has no available native preview.")},Draft.Directory,At.File);
			const FDraft& Selected=bPreview ? Preview : Draft;
			FString File;
			if (!SelectDocument(Selected,bPreview ? PreviewProvider->ShardedEntry() : (*Provider)->ShardedEntry(),
				bPreview ? At.File.RightChop(8) : At.File,File,Issue)) return Reject(Issue,Draft.Directory,At.File);
			if (!IFileManager::Get().FileExists(*(Selected.Directory / File)))
				return Reject({TEXT("file_not_found"), TEXT("The selected draft file does not exist.")}, Draft.Directory, At.File);
			if (!At.SourceKey.IsEmpty())
			{
				TSharedPtr<FJsonObject> Document;
				if (!ReadDocument(Selected,File,Codec,Document,Issue)) return Reject(Issue,Draft.Directory,At.File);
				if (!AtKey(Document,At.SourceKey))
				{
					TMap<FString,FEditedDocument> Edited;
					const TSet<FString> Files{File};
					if (bPreview || !(*Provider)->ShardedEntry())
						return Reject({TEXT("location_not_found"),TEXT("The selected key is absent from this draft."),At.Key},Draft.Directory,At.File);
					if (!ReadEditedDocuments(Draft,Codec,Edited,Issue,&Files)) return Reject(Issue,Draft.Directory,At.File);
					auto* SelectedDoc=Edited.Find(File);
					if (!SelectedDoc || !(*Provider)->SeedLocation(Draft.Target,File,At.Key,SelectedDoc->Authored)
						|| !AtKey(SelectedDoc->Authored,At.SourceKey))
						return Reject({TEXT("location_not_found"),TEXT("The selected key is absent from this draft."),At.Key},Draft.Directory,At.File);
					SelectedDoc->bAuthorChanged=true;
					if (!RefreshEditedDocuments(Draft,Edited,Codec,Issue,Files,false)) return Reject(Issue,Draft.Directory,At.File);
				}
			}
			RememberDraftEntry(Draft.Directory, (*Provider)->ShardedEntry());
			RememberOpenedDraft(Draft,true);
			auto Out = Location(Draft.Directory,bPreview ? At.File : File,At.Key);
			if (!Preview.Directory.IsEmpty()) Out->SetStringField(TEXT("preview"),TEXT("preview/index.hjson"));
			if (!At.SourceKey.IsEmpty()) Out->SetArrayField(TEXT("key"), At.SourceKey);
			Out->RemoveField(TEXT("root"));
			Out->SetStringField(TEXT("draft"), Draft.Directory);
			if (!Conflicts.IsEmpty())
			{
				TArray<TSharedPtr<FJsonValue>> Items;
				for (const auto& Conflict : Conflicts) Items.Add(MakeShared<FJsonValueObject>(Diagnostic(Conflict,Draft.Directory)));
				Out->SetArrayField(TEXT("issues"),MoveTemp(Items));
			}
			return Out;
		}

		TSharedRef<FJsonObject> Find(const FJsonObject& Request, FLocation At, const IDraftServices& Codec)
		{
			FString Want = TEXT("existing"), Text, Source;
			Request.TryGetStringField(TEXT("want"), Want);
			Request.TryGetStringField(TEXT("text"), Text);
			Request.TryGetStringField(TEXT("source"),Source);
			if (At.bFolder || At.Root.IsEmpty())
			{
				const UE::UAI::FAssetSearchText SearchText(Text);
				const FString Folder = At.Root.IsEmpty() ? FString(TEXT("/Game")) : At.Root;
				if (!FPackageName::IsValidLongPackageName(Folder / TEXT("Asset")))
					return Reject({TEXT("invalid_folder"), TEXT("Choose a mounted UE content directory.")}, Folder);
				TArray<TSharedPtr<FJsonValue>> Items;
				auto Out = MakeShared<FJsonObject>();
				if (Source==TEXT("draft"))
				{
					if (Want!=TEXT("existing")) return MissingSource({TEXT("draft_location_required"),TEXT("Choose an asset's draft for its native declarations or relationships.")},Folder);
					for (const auto& Pair : OpenDirectories)
						if (Pair.Key.StartsWith(Folder+TEXT("/")) && SearchText.Matches(FPackageName::GetLongPackageAssetName(Pair.Key)))
							for (const auto& Dir : Pair.Value) if (IFileManager::Get().DirectoryExists(*Dir))
							{
								auto Row=MakeShared<FJsonObject>(); Row->SetObjectField(TEXT("at"),Location(Dir,{},{}));
								Items.Add(MakeShared<FJsonValueObject>(Row));
							}
					auto Scope=MakeShared<FJsonObject>(); Scope->SetStringField(TEXT("folder"),Folder);
					Scope->SetStringField(TEXT("source"),TEXT("opened_drafts"));
					Items.Sort([](const auto& A,const auto& B){return A->AsObject()->GetObjectField(TEXT("at"))->GetStringField(TEXT("root"))
						< B->AsObject()->GetObjectField(TEXT("at"))->GetStringField(TEXT("root"));});
					Out->SetObjectField(TEXT("scope"),Scope);
					Out->SetArrayField(TEXT("items"),MoveTemp(Items)); return Out;
				}
				if (Want == TEXT("existing"))
				{
					bool bCollect=false; Request.TryGetBoolField(TEXT("_collect"),bCollect);
					Out->SetBoolField(TEXT("_paged"),!bCollect);
					TArray<FAssetData> Records;
					AssetRegistry().GetAssetsByPath(FName(*Folder), Records, true);
					Records.Sort([](const FAssetData& A, const FAssetData& B) { return A.AssetName == B.AssetName
						? A.PackageName.LexicalLess(B.PackageName) : A.AssetName.LexicalLess(B.AssetName); });
					int32 Page = 1;
					if (Request.HasField(TEXT("page")) && (!Request.TryGetNumberField(TEXT("page"), Page) || Page <= 0))
						return Reject({TEXT("invalid_page"), TEXT("Select a positive result page.")}, Folder);
					constexpr int32 PageSize = 32;
					const int64 First = (int64(Page) - 1) * PageSize;
					int64 Matched = 0;
					for (const FAssetData& Record : Records)
					{
						if (!SearchText.Matches(Record.AssetName.ToString())) continue;
						if (Matched++ < First) continue;
						if (!bCollect && Items.Num() == PageSize) { Out->SetNumberField(TEXT("next_page"), Page + 1); break; }
						auto Item = MakeShared<FJsonObject>();
						Item->SetStringField(TEXT("_kind"),Record.AssetClassPath.GetAssetName().ToString());
						Item->SetObjectField(TEXT("at"), Location(Record.GetSoftObjectPath().ToString(), {}, {}));
						Items.Add(MakeShared<FJsonValueObject>(Item));
					}
				}
				else if (Want == TEXT("addable"))
				{
					TArray<TSharedPtr<FJsonObject>> Menu;
					FIssue MenuIssue;
					if (!Codec.CreationMenu(Folder,Menu,MenuIssue)) return MissingSource(MenuIssue,Folder);
					TMap<FString,TSharedPtr<IRootProvider>> ActiveFactories;
					bool bTemplate=false; Request.TryGetBoolField(TEXT("template"),bTemplate);
					for (const auto& Pair : Providers())
						if (auto Choice=Pair.Value->CreationCandidate(Folder))
						{
							FString Factory;
							if (Choice->TryGetStringField(TEXT("_factory"),Factory))
							{
								ActiveFactories.Add(Factory,Pair.Value);
								FString ContextClass;
								if(Choice->TryGetStringField(TEXT("_context_class"),ContextClass) && !Menu.ContainsByPredicate([&](const auto& R){return R->GetStringField(TEXT("_factory"))==Factory;}))
								{
									auto Row=MakeShared<FJsonObject>();auto Create=MakeShared<FJsonObject>();
									Create->SetStringField(TEXT("type"),Choice->GetStringField(TEXT("type")));
									Row->SetObjectField(TEXT("create"),Create);Row->SetStringField(TEXT("_factory"),Factory);
									Row->SetStringField(TEXT("_kind"),ContextClass);
									if (const auto Path=Choice->TryGetField(TEXT("_class_path")))
										Row->SetField(TEXT("_class_path"),Path);
									Menu.Add(Row);
								}
							}
						}
					// Build the menu once per request. A batch resolves each spelling
					// against the same catalog, keeping every exact homonym.
					const bool bBatch=Request.HasField(TEXT("_candidate_names"));
					auto Lookup=[&](const FJsonObject& QueryRequest)->TSharedRef<FJsonObject>
					{
						const TSharedPtr<FJsonObject>* Selected=nullptr;
						QueryRequest.TryGetObjectField(TEXT("select"),Selected);
						FString RequestedKind, Name;
						QueryRequest.TryGetStringField(TEXT("_kind_filter"),RequestedKind);
						QueryRequest.TryGetStringField(TEXT("text"),Name);
						const FAssetSearchText FilterText(Name);
						TArray<TSharedPtr<FJsonValue>> Exact, Related;
						bool bUnboundMatch=false, bUnboundExact=false;
						for (const auto& Candidate : Menu)
						{
							if (!MatchesSearchKind(*Candidate,RequestedKind)) continue;
							const auto Choice=Candidate->GetObjectField(TEXT("create"));
							const FString ClassName=Candidate->GetStringField(TEXT("_kind"));
							const FString& Type=Choice->GetStringField(TEXT("type"));
							FString Label;
							Candidate->TryGetStringField(TEXT("_source_label"),Label);
							const bool bExact=MatchesSearchKind(*Candidate,Name) || FilterText.Equals(ClassName)
								|| FilterText.Equals(Type) || FilterText.Equals(Label);
							if (!bExact && !FilterText.MatchesAny({Type,Label,ClassName})) continue;
							if (Selected)
							{
								const TSharedPtr<FJsonObject>* Pick=nullptr;
								if (!Choice->TryGetObjectField(TEXT("select"),Pick) ||
									!FJsonValue::CompareEqual(FJsonValueObject(*Pick),FJsonValueObject(*Selected))) continue;
							}
							const auto* Claimed=ActiveFactories.Find(Candidate->GetStringField(TEXT("_factory")));
							if (bTemplate && !Claimed)
							{
								bUnboundMatch=true;
								bUnboundExact|=bExact;
								continue;
							}
							// Search strips private fields on the returned rows. Never
							// mutate the catalog while another name still needs them.
							auto Row=MakeShared<FJsonObject>(*Candidate);
							Row->RemoveField(TEXT("_factory"));
							FString Title=Type;
							FilterText.PreferTitle(Title,Label);
							FilterText.PreferTitle(Title,ClassName);
							if (Title!=Type) Row->SetStringField(TEXT("matched_name"),Title);
							if (!Claimed) Row->SetStringField(TEXT("pending"),TEXT("The native menu offers this factory; its draft creation inputs have not been bound."));
							else if (bTemplate)
							{
								auto Needs=(*Claimed)->CreationInputs();
								if (!Needs.IsEmpty()) Row->SetArrayField(TEXT("needs"),MoveTemp(Needs));
							}
							((bTemplate || bBatch) && !bExact ? Related : Exact).Add(MakeShared<FJsonValueObject>(Row));
						}
						if (!bBatch || (Exact.IsEmpty() && !bUnboundExact)) Exact.Append(MoveTemp(Related));
						auto Result=MakeShared<FJsonObject>();
						if (Exact.IsEmpty())
						{
							auto Scope=MakeShared<FJsonObject>();
							Scope->SetStringField(TEXT("folder"),Folder);
							Result->SetObjectField(TEXT("scope"),Scope);
							if (bUnboundMatch) Result->SetStringField(TEXT("pending"),TEXT("Matching native factories have no draft templates. Omit template to browse them."));
						}
						const bool Suggest=Exact.IsEmpty() && !Selected && !bUnboundMatch && !FilterText.IsEmpty();
						Result->SetArrayField(TEXT("items"),MoveTemp(Exact));
						if (Suggest)
						{
							FAssetNameSuggestions Suggestions(Name);
							for (const auto& Candidate : Menu)
								if (MatchesSearchKind(*Candidate,RequestedKind) &&
									(!bTemplate || ActiveFactories.Contains(Candidate->GetStringField(TEXT("_factory")))))
									Suggestions.Offer(Candidate->GetObjectField(TEXT("create"))->GetStringField(TEXT("type")));
							SuggestCandidateNames(*Result,Suggestions.Names());
						}
						return Result;
					};
					if (bBatch)
						return ResolveCandidateNames(Request,[&](const FJsonObject& Single)->TSharedPtr<FJsonObject>
						{ return Search(Single,Lookup); }).ToSharedRef();
					return Lookup(Request);
				}
				else return Reject({TEXT("unsupported_query"), TEXT("Select an asset field for relationships or filling rules.")}, Folder);
				if (Items.IsEmpty())
				{
					auto Scope = MakeShared<FJsonObject>();
					Scope->SetStringField(TEXT("folder"), Folder);
					Out->SetObjectField(TEXT("scope"), Scope);
				}
				Out->SetArrayField(TEXT("items"), MoveTemp(Items));
				return Out;
			}
			FDraft Draft;
			FIssue Issue;
			TSharedPtr<FJsonObject> Properties;
			FString Dir;
			const bool bPath = TryResolveDraftPath(At.Root, Dir);
			if (!bPath && !ParsePackage(At.Root, Draft.Target.Package))
				return Reject({TEXT("invalid_location"), TEXT("Choose a UE asset or draft.")}, At.Root);
			if (bPath) At.Root = Dir;
			else Dir = DraftPath(Draft.Target.Package);
			if (!bPath && Source!=TEXT("ue"))
			{
				TArray<FString> Choices;
				if (const auto* Known=OpenDirectories.Find(Draft.Target.Package))
					for (const auto& Candidate : *Known) if (IFileManager::Get().DirectoryExists(*Candidate)) Choices.AddUnique(Candidate);
				if (IFileManager::Get().DirectoryExists(*Dir)) Choices.AddUnique(Dir);
				ExistingProfileDrafts(Dir,Choices);
				Choices.Sort();
				if (Choices.Num()>1)
				{
					auto Out=MissingSource({TEXT("draft_ambiguous"),TEXT("Choose one of the opened drafts for this asset.")},At.Root);
					TArray<TSharedPtr<FJsonValue>> Options;
					for (const FString& Candidate : Choices) Options.Add(MakeShared<FJsonValueString>(Candidate));
					Out->SetArrayField(TEXT("drafts"),MoveTemp(Options)); return Out;
				}
				if (!Choices.IsEmpty()) Dir=Choices[0];
			}
			if (bPath || ((Source != TEXT("ue") || !At.File.IsEmpty() || At.bImplicitFile) && IFileManager::Get().DirectoryExists(*Dir)))
			{
				if (!ReadDraft(Dir, Draft, Codec, Issue)) return MissingSource(Issue, Dir);
				RememberOpenedDraft(Draft,false);
				if (Source == TEXT("ue")) Draft.Target.Create.Reset();
			}
			else if (Source == TEXT("draft")) return MissingSource({TEXT("draft_not_found"), TEXT("Open the asset to query its draft.")}, At.Root);
			const bool bPreview=At.File.StartsWith(TEXT("preview/"));
			FString LocalFile=bPreview ? At.File.RightChop(8) : At.File;
			TSharedPtr<IRootProvider> Provider;
			if (bPreview)
			{
				if (!SupportsPreview(Draft.Target)) return MissingSource({TEXT("preview_unavailable"),TEXT("The selected asset has no native preview.")},At.Root,At.File);
				Provider=PreviewProvider;
				if (!Draft.Directory.IsEmpty())
				{
					const FString Directory=Draft.Directory/TEXT("preview");
					if (!ReadDraft(Directory,Draft,Codec,Issue)) return MissingSource(PreviewIssue(Issue),At.Root,At.File);
				}
			}
			else Provider=Resolve(Draft.Target,Issue);
			if (!Provider) return MissingSource(Issue, At.Root);
			const bool bInferOwner=At.bImplicitFile && !At.Key.IsEmpty() && Provider->ShardedEntry();
			auto Routes=(!bPreview && (Want==TEXT("addable") || bInferOwner)) ?
				Provider->Collections() : TArray<FDocumentCollection>{};
			if (bInferOwner && !bPreview && Want==TEXT("addable"))
			{
				const auto ReadIndex=[&](TSharedPtr<FJsonObject>& Index)
				{
					return Draft.Directory.IsEmpty() || Source==TEXT("ue") ||
						ReadDocument(Draft,Provider->ShardedEntry(),Codec,Index,Issue);
				};
				const int32 StaticCount=Routes.Num();
				if (!Provider->AppendInsertionOwners(Draft.Target,At.Key,ReadIndex,Routes,Issue))
					return MissingSource(Issue,Dir,Provider->ShardedEntry());
				if (Routes.Num()>StaticCount && !CreationScope(Routes,Request,{},At.Key))
				{
					// The same choice applies to every slot of a batch. Do not read candidate
					// documents or silently place in the first of several logical owners.
					auto Choices=MakeShared<FJsonObject>();
					Choices->SetArrayField(TEXT("items"),{});
					Choices->SetStringField(TEXT("pending"),TEXT("Choose the destination collection."));
					DescribeCreationOwners(Routes,Request,!bPath && !Draft.Target.ProfileId.IsEmpty() ? Dir : At.Root,{},At.Key,*Choices);
					if (Request.HasField(TEXT("_candidate_names")))
						return ResolveCandidateNames(Request,[&](const FJsonObject&){ return Choices; }).ToSharedRef();
					return Choices;
				}
			}
			if (At.bImplicitFile)
			{
				// A collection may live in a child document. Resolve before selecting
				// the native menu or reading a shard. Never guess a graph, instance or
				// filename from a spelling. Dynamic owners stay with the provider.
				const TCHAR* Entry=Provider->ShardedEntry();
				const FString* Owner=nullptr;
				if (bInferOwner)
				{
					for (const auto& Route : Routes)
					{
						if (Route.Path.IsEmpty() || Route.Path[0]==TEXT("*") || Route.Path[0]!=At.Key[0]) continue;
						if (Route.File.IsEmpty() || Route.File.Contains(TEXT("*")) || (Owner && *Owner!=Route.File))
						{
							Owner=nullptr;
							break;
						}
						Owner=&Route.File;
					}
				}
				At.File=LocalFile=Owner ? *Owner : FString(Entry ? Entry : PropertyFile);
			}
			if (Request.HasField(TEXT("_candidate_names")) && !Provider->SharesCandidateMenu(LocalFile,At.Key))
				return ResolveCandidateNames(Request,[&](const FJsonObject& Single)->TSharedPtr<FJsonObject>
				{ return Search(Single,[&](const FJsonObject& Q){return Find(Q,At,Codec);}); }).ToSharedRef();
			const FString QueryRoot=!bPath && !Draft.Target.ProfileId.IsEmpty() ? Dir : At.Root;
			const auto* Creation=Want==TEXT("addable") ? CreationScope(Routes,Request,LocalFile,At.Key) : nullptr;
			if (Creation && At.Key.Num()<Creation->Path.Num())
			{
				At.File=LocalFile=Creation->File;
				for (int32 I=At.Key.Num(); I<Creation->Path.Num(); ++I)
				{
					At.Key.Add(Creation->Path[I]);
					At.SourceKey.Add(MakeShared<FJsonValueString>(Creation->Path[I]));
				}
			}
			TSharedPtr<FJsonObject> Opened;
			TSharedPtr<FJsonObject> Result;
			const double FileStart=FPlatformTime::Seconds();
			// The entry document is also the index for a name or kind search.
			// Explicit child files and selected keys stay scoped to that location.
			const bool bIndexCollection=Provider->ShardedEntry() && LocalFile==Provider->ShardedEntry() &&
				(Request.HasField(TEXT("_kind_filter")) || !Text.IsEmpty());
			const bool bAcross=!bPreview && (LocalFile.IsEmpty() || bIndexCollection) && At.Key.IsEmpty() &&
				Want==TEXT("existing") && Provider->QueryAcrossDocuments(Request);
			if (!bPreview && !bAcross && Want==TEXT("existing") && Provider->ShardedEntry() &&
				!FindCollections(Draft,*Provider,Codec,Request,QueryRoot,LocalFile,At.Key,Result,Issue))
				return MissingSource(Issue,QueryRoot,Issue.File.IsEmpty() ? At.File : Issue.File);
			if (!Result && !Draft.Directory.IsEmpty() && bAcross)
			{
				if (Source!=TEXT("ue"))
				{
					// File observations cover writes by other tools. Unchanged shards
					// keep their compact bindings, even on a broad text search.
					Properties=MakeShared<FJsonObject>();
					TMap<FString,FEditedDocument> Edited;
					if (!ReadEditedDocuments(Draft,Codec,Edited,Issue) ||
						!GatherDeclaredChildren(Draft,*Provider,Codec,Edited,Issue)) return MissingSource(Issue,Dir,Issue.File);
					if (!Edited.IsEmpty()) Opened=MakeShared<FJsonObject>();
					for (const auto& File:Edited)
					{
						Properties->SetObjectField(File.Key,File.Value.Authored);
						if (File.Value.Opened) Opened->SetObjectField(File.Key,File.Value.Opened);
					}
					const TSharedPtr<FJsonObject>* Files=nullptr;
					if (!Draft.Baseline->TryGetObjectField(TEXT("documents"),Files))
						return MissingSource({TEXT("baseline_invalid"),TEXT("The draft's document index is missing.")},Dir);
					int32 Loaded=0;
					const FString IndexFile=Provider->PreferredSearchFile(Request);
					for (const auto& It:(*Files)->Values)
					{
						const FString& Name=UaiJson::Name(It.Key);
						if (Properties->HasField(Name) || Name==DefinitionFile) continue;
						if (Name!=IndexFile && (Name==Provider->ShardedEntry() ||
							(!Draft.bEngineChanged && Draft.Target.Bindings && Draft.Target.Bindings->HasField(Name)))) continue;
						TSharedPtr<FJsonObject> Document;
						if (!ReadDocument(Draft,Name,Codec,Document,Issue)) return MissingSource(Issue,Dir,Name);
						Properties->SetObjectField(Name,Document);
						++Loaded;
					}
					UE_LOG(LogTemp,Display,TEXT("Asset edit index documents=%d edited=%d missing_or_old=%d"),(*Files)->Values.Num(),Edited.Num(),Loaded);
				}
			}
			else if (!Result && !Draft.Directory.IsEmpty())
			{
				FString File;
				const FString QueryFile = LocalFile.IsEmpty() ? Provider->PreferredSearchFile(Request) : LocalFile;
				if (!SelectDocument(Draft, Provider->ShardedEntry(), QueryFile, File, Issue))
				{
					if (Source==TEXT("ue") || !Provider->ShardedEntry() || QueryFile.IsEmpty() ||
						Issue.Code!=TEXT("file_not_found")) return Reject(Issue,Dir,At.File);
					TMap<FString,FEditedDocument> Pending;
					FIssue ReadIssue;
					const TSet<FString> RootOnly{FString(Provider->ShardedEntry())};
					if (!ReadEditedDocuments(Draft,Codec,Pending,ReadIssue,&RootOnly) ||
						!GatherDeclaredChildren(Draft,*Provider,Codec,Pending,ReadIssue,&QueryFile))
						return Reject(ReadIssue,Dir,At.File);
					const auto* Proposed=Pending.Find(QueryFile);
					if (!Proposed || !Proposed->bNew) return Reject(Issue,Dir,At.File);
					Issue={};
					Properties=Proposed->Authored;
					Opened=Proposed->Opened;
				}
				else if (Source != TEXT("ue"))
				{
				const bool bCompareLocal = Want == TEXT("existing") && Provider->ShardedEntry();
				if (!ReadDocument(Draft, File, Codec, Properties, Issue, bCompareLocal ? &Opened : nullptr))
					return MissingSource(Issue, Dir, File);
				if (!bCompareLocal && File == PropertyFile) Opened = Draft.Baseline;
				}
				else if (Provider->ShardedEntry() && !Draft.Target.Bindings)
				{
					TSharedPtr<FJsonObject> Selected;
					if (!ReadShardBindings(Draft,File,Selected,Issue)) return Reject(Issue,Dir,File);
					Draft.Target.Bindings=MakeShared<FJsonObject>();
					if (Selected) Draft.Target.Bindings->SetObjectField(File,Selected);
				}
			}
			// A candidate produced from live UE also needs the current member names.
			// Capture just the selected document, only for template generation without a draft.
			bool bTemplate=false;
			Request.TryGetBoolField(TEXT("template"),bTemplate);
			if (!Properties && Creation && !Creation->bNativeKeyLookup && !Draft.Target.Create &&
				(bTemplate || Request.HasField(TEXT("select"))))
			{
				TArray<FDocumentEdit> Native{{Creation->File,{}}};
				if (!Provider->ObserveEdits(Draft.Target,Native,Issue))
					return MissingSource(Issue,QueryRoot,Creation->File);
				if (Native[0].Current && Native[0].Current->Type==EJson::Object)
					Properties=Native[0].Current->AsObject();
			}
			const double FileSeconds=FPlatformTime::Seconds()-FileStart;
			FJsonObject Query(Request);
			Query.RemoveField(TEXT("_across_documents"));
			if (bAcross) Query.SetBoolField(TEXT("_across_documents"),true);
			if (bPreview || Creation || At.bImplicitFile || QueryRoot!=At.Root)
			{
				auto Address=Location(QueryRoot,LocalFile,At.Key);
				if (!At.SourceKey.IsEmpty() || At.bImplicitFile) Address->SetArrayField(TEXT("key"),At.SourceKey);
				Query.SetObjectField(TEXT("at"),Address);
			}
			if (!Result && !Provider->Query(Draft.Target,Query,At.Key,Properties.Get(),Result,Issue))
			{
				if (Issue.Key.IsEmpty() && Issue.File.IsEmpty()) Issue.Key=At.Key;
				return Reject(bPreview ? PreviewIssue(Issue) : Issue,QueryRoot,At.File);
			}
			// Dynamic graphs declare the live files, including unsaved additions.
			// Keep the list internal. Only expand the pin channels on demand.
			TArray<FString> NodeFiles;
			if (Result->TryGetStringArrayField(TEXT("_node_files"),NodeFiles))
				Result->RemoveField(TEXT("_node_files"));
			// A provider's compact binding index can omit reflected fields. On a name
			// miss, search only the declared field groups, never every graph value.
			const TArray<TSharedPtr<FJsonValue>>* Named=nullptr;
			if (bAcross && !Request.HasField(TEXT("_kind_filter")) && !Request.HasField(TEXT("_include_relations")) &&
				Request.HasField(TEXT("text")) && Result->TryGetArrayField(TEXT("items"),Named) && Named->IsEmpty() &&
				!Result->HasField(TEXT("pending")) && !Result->HasField(TEXT("unexamined")) && !Result->HasField(TEXT("_paged")))
			{
				FJsonObject Fields(Request);
				Fields.SetStringField(TEXT("_kind_filter"),TEXT("field"));
				if (!FindCollections(Draft,*Provider,Codec,Fields,QueryRoot,LocalFile,At.Key,Result,Issue))
					return MissingSource(Issue,QueryRoot,Issue.File.IsEmpty() ? At.File : Issue.File);
			}
			if (!NodeFiles.IsEmpty() && Result->TryGetArrayField(TEXT("items"),Named) && Named->IsEmpty() &&
				!Result->HasField(TEXT("next_page")) && !Result->HasField(TEXT("miss")))
			{
				FJsonObject Pins(Request);
				Pins.SetStringField(TEXT("_kind_filter"),TEXT("pin"));
				const FJsonObject* Loaded=Properties.Get();
				FJsonObject Single;
				if (!bAcross && Properties)
				{
					Single.SetObjectField(LocalFile,Properties);
					Loaded=&Single;
				}
				if (!FindCollections(Draft,*Provider,Codec,Pins,QueryRoot,LocalFile,At.Key,Result,Issue,NodeFiles,Loaded))
					return MissingSource(Issue,QueryRoot,Issue.File.IsEmpty() ? At.File : Issue.File);
			}
			if (Want==TEXT("addable") && !Creation && !Routes.IsEmpty()) DescribeCreationOwners(Routes,Request,QueryRoot,LocalFile,At.Key,*Result);
			if (Creation)
			{
				const TArray<TSharedPtr<FJsonValue>>* Candidates=nullptr;
				if (Result->TryGetArrayField(TEXT("items"),Candidates)) for (const auto& Item:*Candidates)
				{
					if (!Item || Item->Type!=EJson::Object) continue;
					const auto Row=Item->AsObject();
					if (!Request.HasField(TEXT("_candidate_names")) && !Row->HasField(TEXT("_kind"))) Row->SetStringField(TEXT("_kind"),Creation->Kind);
					if (Row->HasField(TEXT("entry")) && !Row->HasField(TEXT("into")))
						Row->SetField(TEXT("into"),Query.TryGetField(TEXT("at")));
				}
			}
			if (!Draft.Target.ProfileId.IsEmpty())
			{
				const TSharedPtr<FJsonObject>* Prior=nullptr;
				TSharedPtr<FJsonObject> Scope=Result->TryGetObjectField(TEXT("scope"),Prior) ? *Prior : TSharedPtr<FJsonObject>(Location(QueryRoot,At.File,At.Key));
				Scope->SetStringField(TEXT("profile_id"),Draft.Target.ProfileId);
				Result->SetObjectField(TEXT("scope"),Scope);
			}
			const TArray<TSharedPtr<FJsonValue>>* Items=nullptr;
			if (bPreview && Result->TryGetArrayField(TEXT("items"),Items))
				for (const auto& Item:*Items)
				{
					const TSharedPtr<FJsonObject>* Address=nullptr;
					if (Item->AsObject()->TryGetObjectField(TEXT("at"),Address))
						(*Address)->SetStringField(TEXT("file"),TEXT("preview")/(*Address)->GetStringField(TEXT("file")));
				}
			if (Opened && Properties && Want==TEXT("existing") && Result->TryGetArrayField(TEXT("items"),Items))
				for (const auto& Item : *Items)
				{
					const TSharedPtr<FJsonObject>* Address=nullptr;
					const TArray<TSharedPtr<FJsonValue>>* Key=nullptr;
					if (!Item->AsObject()->TryGetObjectField(TEXT("at"),Address) || !(*Address)->TryGetArrayField(TEXT("key"),Key)) continue;
					auto Before=Opened, After=Properties;
					if (bAcross)
					{
						FString MemberFile;
						const TSharedPtr<FJsonObject>* OldDoc=nullptr;
						const TSharedPtr<FJsonObject>* NewDoc=nullptr;
						if (!(*Address)->TryGetStringField(TEXT("file"),MemberFile) ||
							!Opened->TryGetObjectField(MemberFile,OldDoc) ||
							!Properties->TryGetObjectField(MemberFile,NewDoc)) continue;
						Before=*OldDoc;
						After=*NewDoc;
					}
					const auto Base=AtKey(Before,*Key), Local=AtKey(After,*Key);
					if (!Local || (Base && SameDocumentValue(*Local,*Base))) continue;
					bool bDeleted=false;
					if (Local->Type==EJson::Object) Local->AsObject()->TryGetBoolField(TEXT("$delete"),bDeleted);
					Item->AsObject()->SetStringField(TEXT("edit"),bDeleted ? TEXT("deleted") : Base ? TEXT("changed") : TEXT("added"));
				}
			UE_LOG(LogTemp,Display,TEXT("Asset edit find selected_document_s=%.6f"),FileSeconds);
			return Result.ToSharedRef();
		}

		struct FPending
		{
			FDraft Draft;
			TSharedPtr<IRootProvider> Provider;
			TUniquePtr<IPreparedWrite> Write;
			TSharedPtr<FJsonObject> Intent;
			TSharedPtr<FJsonObject> Effective;
			TSet<FName> Fields;
			FDocumentPlan Documents;
			TSet<FName> EffectFields;
			// Refresh can replace field edits with whole-actor observations.
			// Keep just the selected field addresses, never a pre-commit value.
			TArray<TPair<FString,TArray<FString>>> EffectLocations;
		};

		// Do not inspect unrelated fields or build a second asset projection.
		// Hints are collected from the actual reflected preflight. A fresh
		// query is bound to the same document after the native commit.
		void AppendFieldEffects(FJsonObject& Reply,const TArray<FPending>& Plans,bool bSaved)
		{
			TArray<TSharedPtr<FJsonValue>> Effects;
			for (const FPending& Plan : Plans)
			{
				if (Plan.EffectFields.IsEmpty() || !Plan.Provider) continue;
				// Earlier assets might have changed during a later commit. In that
				// case take one new observation per file during this feedback pass.
				TOptional<FScopedNativeRules> Batch;
				if (bSaved && Plan.Provider->ShardedEntry() && !FScopedNativeRules::Find(*Plan.Provider,Plan.Draft.Target))
					Batch.Emplace(*Plan.Provider,Plan.Draft.Target);
				TSet<FString> Seen;
				auto Read = [&](const FString& File,TArray<FString> Key,const FJsonObject* Author)
				{
					if (Key.Num()<2 || (!bSaved && !Author) || !Plan.EffectFields.Contains(FName(*Key.Last()))) return;
					const FString Id=File+TEXT("\x1f")+FString::Join(Key,TEXT("\x1f"));
					if (Seen.Contains(Id)) return;
					Seen.Add(Id);
					FJsonObject Query;
					auto At=Location(Plan.Draft.Target.Package,File,Key);
					Query.SetObjectField(TEXT("at"),At);
					Query.SetStringField(TEXT("want"), TEXT("rules"));
					Query.SetStringField(TEXT("source"), bSaved ? TEXT("ue") : TEXT("draft"));
					FIssue Issue;
					TSharedPtr<FJsonObject> Values;
					const TSharedPtr<FJsonObject>* Rule=nullptr;
					if (!Plan.Provider->Query(Plan.Draft.Target,Query,Key,bSaved ? nullptr : Author,Values,Issue)
						|| !Values || !Values->TryGetObjectField(TEXT("rule"),Rule))
					{
						auto Missing=MakeShared<FJsonObject>();
						Missing->SetObjectField(TEXT("at"),At);
						Missing->SetStringField(TEXT("pending"),Issue.Code.IsEmpty() ? TEXT("rule_unavailable") : Issue.Code);
						Effects.Add(MakeShared<FJsonValueObject>(Missing));
						return;
					}
					if (!(*Rule)->HasField(TEXT("condition")) && !(*Rule)->HasField(TEXT("effective_source"))
						&& !(*Rule)->HasField(TEXT("pending"))) return;
					auto Effect=MakeShared<FJsonObject>();
					Effect->SetObjectField(TEXT("at"),At);
					Effect->SetStringField(TEXT("state"), bSaved ? TEXT("saved") : TEXT("expected"));
					for (auto Name:{TEXT("enabled"),TEXT("pending"),TEXT("effective_value"),TEXT("effective_source"),TEXT("project_mode"),TEXT("compilation")})
						if (auto V=(*Rule)->TryGetField(Name)) Effect->SetField(Name,V);
					if (auto Stored=(*Rule)->TryGetField(TEXT("value")); Stored && (Stored->Type==EJson::Boolean ||
						Stored->Type==EJson::Number || Stored->Type==EJson::Null || (Stored->Type==EJson::String && Stored->AsString().Len()<=128)))
						Effect->SetField(TEXT("stored_value"),Stored);
					bool bEnabled=true;
					if ((!(*Rule)->TryGetBoolField(TEXT("enabled"),bEnabled) || !bEnabled) && (*Rule)->HasField(TEXT("condition")))
					{
						Effect->SetField(TEXT("condition"),(*Rule)->TryGetField(TEXT("condition")));
						if (auto D=(*Rule)->TryGetField(TEXT("depends_on"))) Effect->SetField(TEXT("depends_on"),D);
					}
					Effects.Add(MakeShared<FJsonValueObject>(Effect));
				};
				if (Plan.Provider->ShardedEntry())
				{
					for (const auto& Loc:Plan.EffectLocations)
					{
						const auto* Doc=Plan.Documents.Documents.Find(Loc.Key);
						Read(Loc.Key,Loc.Value,Doc ? Doc->Authored.Get() : nullptr);
					}
				}
				else if (Plan.Effective)
				{
					for (const auto& Group:Plan.Effective->Values)
						for (const auto& P:Group.Value->AsObject()->Values)
							Read(PropertyFile,{UaiJson::Name(Group.Key),UaiJson::Name(P.Key)},Plan.Draft.Authored.Get());
				}
			}
			if (!Effects.IsEmpty()) Reply.SetArrayField(TEXT("effects"),MoveTemp(Effects));
		}



		TSharedRef<FJsonObject> Apply(const FJsonObject& Request,const IDraftServices& Codec,bool bPreview=false,bool bSkipMissingPreview=false);
		struct FApplyState : TSharedFromThis<FApplyState>
		{
			const FJsonObject Request;
			const IDraftServices& Codec;
			bool bPreview,bSkipMissingPreview;
			FString Mode=TEXT("commit");
			TArray<FPending> Plans,Selected;
			// Only populated while deferred work is outstanding, for selections still awaiting native preparation.
			TMap<FString, TOptional<FIoHash>> PendingDocuments;
			FDraftBindings Bindings;
			int32 NextSelected=0;
			FApplyState(const FJsonObject& In,const IDraftServices& Services,bool Preview,bool Skip)
				: Request(In),Codec(Services),bPreview(Preview),bSkipMissingPreview(Skip){Bindings.Detach();}
			TSharedRef<FJsonObject> Start();
			TSharedRef<FJsonObject> Advance();
		TSharedRef<FJsonObject> PreparationIssue(const FIssue& Issue, const FString& Directory = {},
			const FString& File = {}) const;
			bool StillSelected(FIssue& Issue,FString& Directory) const;
		};
		TSharedRef<FJsonObject> Apply(const FJsonObject& Request,const IDraftServices& Codec,bool bPreview,bool bSkipMissingPreview)
		{
			return MakeShared<FApplyState>(Request,Codec,bPreview,bSkipMissingPreview)->Start();
		}
	TSharedRef<FJsonObject> FApplyState::PreparationIssue(const FIssue& Issue, const FString& Directory,
		const FString& File) const
	{
		if (!Issue.bPreparationIncomplete) return Reject(Issue, Directory, File);

		auto Out = State(TEXT("incomplete"));
		auto DiagnosticRow = Diagnostic(Issue, Directory, File);
		DiagnosticRow->SetBoolField(TEXT("retry_safe"), true);
		Out->SetArrayField(TEXT("issues"), {MakeShared<FJsonValueObject>(DiagnosticRow)});
		TArray<TSharedPtr<FJsonValue>> Assets;
		TSet<FString> Recorded;
		for (const TArray<FPending>* Group : {&Plans, &Selected})
			for (const FPending& Item : *Group)
			{
				const FString& Package = Item.Draft.Target.Package;
				if (Package.IsEmpty() || Recorded.Contains(Package)) continue;
				Recorded.Add(Package);
				auto Asset = MakeShared<FJsonObject>();
				Asset->SetStringField(TEXT("asset"), Package);
				Asset->SetStringField(TEXT("state"), TEXT("not_started"));
				Assets.Add(MakeShared<FJsonValueObject>(Asset));
			}
		Out->SetArrayField(TEXT("assets"), MoveTemp(Assets));
		return Out;
	}
		TSharedRef<FJsonObject> FApplyState::Start()
		{
			FDraftBindings::FScope Context(&Bindings);
			TArray<FString> Dirs;
			if (!Request.TryGetStringArrayField(TEXT("drafts"), Dirs) || Dirs.IsEmpty())
				return Reject({TEXT("drafts_required"), TEXT("Select at least one draft directory.")});
			Request.TryGetStringField(TEXT("mode"), Mode);
			if (Mode != TEXT("check") && Mode != TEXT("commit")) return Reject({TEXT("invalid_mode"), TEXT("Use check or commit.")});
			TSet<FString> Targets;
			for (const FString& Selection : Dirs)
			{
				FPending Plan;
				FIssue Issue;
				FString Dir,File;
				if (!ResolveDocumentPath(Selection,Dir,File,Issue)) return Reject(Issue,Selection);
				if (!ReadDraft(Dir,Plan.Draft,Codec,Issue,!bPreview && Mode==TEXT("commit"))) return Reject(Issue,Dir);
				if (!File.IsEmpty() && (bPreview || Plan.Draft.Target.Create))
					return Reject({TEXT("draft_file_required"),TEXT("Choose a saved asset's content document, or select the directory for creation or preview.")},Dir,File);
				if (bPreview)
				{
					const FString PreviewDirectory=Dir/TEXT("preview");
					const bool bAvailable=IFileManager::Get().DirectoryExists(*PreviewDirectory);
					if (!bAvailable && bSkipMissingPreview) continue;
					if (Plan.Draft.Target.Create)
						return Reject({TEXT("preview_target_missing"),TEXT("Create the content asset before applying its preview.")},Dir);
					if (!SupportsPreview(Plan.Draft.Target))
						return Reject({TEXT("preview_unavailable"),TEXT("The selected asset has no available native preview.")},Dir);
					if (!bAvailable) return Reject({TEXT("preview_not_open"),TEXT("Open the asset to obtain its preview documents.")},Dir);
					if (!ReadDraft(PreviewDirectory,Plan.Draft,Codec,Issue,Mode==TEXT("commit"))) return Reject(PreviewIssue(Issue),Dir);
					Plan.Provider=PreviewProvider;
				}
				else Plan.Provider=Resolve(Plan.Draft.Target,Issue);
				if (!Plan.Provider) return Reject(Issue, Dir);
				if (Plan.Provider->TypeId() != Plan.Draft.Provider)
					return Reject({TEXT("target_changed"), TEXT("The bound asset type has changed.")}, Dir);
				// Existing creation drafts can predate object-path normalization.
				Plan.Draft.Target.Create = CanonicalCreation(Plan.Draft.Target.Create, *Plan.Provider);
				if (!File.IsEmpty())
				{
					FString Checked;
					if (!Plan.Provider->SupportsDocumentSelection() || !SelectDocument(Plan.Draft,Plan.Provider->ShardedEntry(),File,Checked,Issue))
						return Reject({TEXT("draft_file_required"),TEXT("Select a registered business document in this workspace.")},Dir,File);
					Plan.Documents.SelectedFiles.Add(File);
				}
				if (Targets.Contains(Plan.Draft.Target.Package))
				{
					auto* Earlier=Selected.FindByPredicate([&](const FPending& P){return P.Draft.Directory==Plan.Draft.Directory;});
					if (Earlier && !Earlier->Documents.SelectedFiles.IsEmpty() && !File.IsEmpty() && !Earlier->Documents.SelectedFiles.Contains(File))
					{ Earlier->Documents.SelectedFiles.Add(File); continue; }
					return Reject({TEXT("duplicate_draft"),TEXT("The batch selects the same target twice.")},Dir);
				}
				Targets.Add(Plan.Draft.Target.Package);
				Bindings.Add(Plan.Draft.Target,Plan.Provider);
				Selected.Add(MoveTemp(Plan));
			}
			Selected.StableSort([](const FPending& A,const FPending& B){return A.Provider->PreparationPhase()<B.Provider->PreparationPhase();});
			return Advance();
		}
		bool FApplyState::StillSelected(FIssue& Issue,FString& Directory) const
		{
			auto Unchanged=[&](const FPending& P)
			{
				if (P.Draft.Directory.IsEmpty()) return true;
				Directory=P.Draft.Directory;
				for(const auto& File:P.Documents.Documents)
				{
					TArray<uint8> Bytes;
					if (!FFileHelper::LoadFileToArray(Bytes,*(Directory/File.Key)) || Bytes!=File.Value.AuthorBytes)
					{
						Issue={TEXT("draft_changed"),TEXT("The selected document changed during native preparation. Reapply its current edit.")};
						Issue.File=File.Key; return false;
					}
				}
				if(P.Draft.Authored && P.Documents.Documents.IsEmpty())
				{
					TArray<uint8> Bytes;
					if(!FFileHelper::LoadFileToArray(Bytes,*(Directory/PropertyFile)) || Bytes!=P.Draft.AuthorBytes)
					{Issue={TEXT("draft_changed"),TEXT("The selected properties changed during native preparation.")};Issue.File=PropertyFile;return false;}
				}
				return true;
			};
			for (const auto& Pending : PendingDocuments)
			{
				TArray<uint8> Bytes;
				const bool Present=FFileHelper::LoadFileToArray(Bytes,*Pending.Key);
				if (Present!=Pending.Value.IsSet() || (Present && FIoHash::HashBuffer(Bytes.GetData(),Bytes.Num())!=*Pending.Value))
				{
					Directory=FPaths::GetPath(Pending.Key);
					Issue={TEXT("draft_changed"),TEXT("A selected document changed while an earlier native participant was preparing.")};
					Issue.File=FPaths::GetCleanFilename(Pending.Key);
					return false;
				}
			}
			for(const auto& P:Plans)if(!Unchanged(P))return false;
			for(const auto& P:Selected)if(!Unchanged(P))return false;
			return true;
		}
		TSharedRef<FJsonObject> FApplyState::Advance()
		{
			FDraftBindings::FScope Context(&Bindings);
			while(NextSelected<Selected.Num())
			{
				FPending& Plan=Selected[NextSelected++];
				FFieldEffectScope FieldScope(Plan.EffectFields);
				FIssue Issue;
				const FString Dir=Plan.Draft.Directory;
				Bindings.Select(Plan.Draft.Target.Package);
				if (Plan.Provider->ShardedEntry())
				{
					if (Plan.Draft.Baseline && !Plan.Draft.Baseline->HasField(TEXT("documents")))
					{
						if (Mode==TEXT("check")) return Reject({TEXT("draft_layout_changed"),TEXT("Open this draft once to add the native business documents.")},Dir);
						if (!PublishShards(Plan.Draft,*Plan.Provider,Codec,Issue)) return Reject(Issue,Dir);
					}
					if (Plan.Draft.SavedIntent)
					{
						TArray<FIssue> Conflicts;
						if (!SyncDocuments(Plan.Draft,*Plan.Provider,Codec,Conflicts,Issue,Mode!=TEXT("check"),Plan.Documents.SelectedFiles)) return Reject(Issue,Dir);
						if (!Conflicts.IsEmpty()) return Reject(Conflicts[0],Dir);
						if (Mode==TEXT("check") && Plan.Documents.SelectedFiles.IsEmpty() && !Plan.Provider->PreparationPhase()) continue;
						if (Mode!=TEXT("check") && !ReadDraft(Dir,Plan.Draft,Codec,Issue)) return Reject(Issue,Dir);
					}
				if (!PlanDocuments(Plan.Draft,*Plan.Provider,Codec,Request,Plan.Documents,Plan.Write,Issue))
					return PreparationIssue(Issue, Dir);
					if (Plan.Write)
					{
						if (!Plan.EffectFields.IsEmpty()) for (const auto& Edit:Plan.Documents.Edits)
						{
							const int32 I=Edit.Key.Find(TEXT("properties"));
							if (I==INDEX_NONE || !Edit.Key.IsValidIndex(I+2) ||
								!Plan.EffectFields.Contains(FName(*Edit.Key[I+2]))) continue;
							auto Key=Edit.Key;
							Key.SetNum(I+3);
							Plan.EffectLocations.Emplace(Edit.File,MoveTemp(Key));
						}
						Plan.Intent=DocumentIntent(Plan.Documents);
						Plans.Add(MoveTemp(Plan));
					}
					if(auto* Deferred=FDeferredDraftApply::Current(); Deferred && Deferred->HasWork())
					{
						auto ObserveSelected=[&](const FPending& Item)
						{
							if(Item.Draft.Target.Package.IsEmpty())return;
							if(auto* Package=FindPackage(nullptr,*Item.Draft.Target.Package))
								if(auto* Object=FindObject<UObject>(Package,*FPackageName::GetShortName(Item.Draft.Target.Package)))
									Deferred->Observe(Object);
						};
						PendingDocuments.Reset();
						for (int32 J=NextSelected;J<Selected.Num();++J)
						{
							const auto& Upcoming=Selected[J];
							TArray<FString> Files=Upcoming.Documents.SelectedFiles.Array();
							if(Files.IsEmpty())
							{
								const TSharedPtr<FJsonObject>* Registered=nullptr;
								if(Upcoming.Draft.Baseline && Upcoming.Draft.Baseline->TryGetObjectField(TEXT("documents"),Registered))
									UaiJson::GetKeys((*Registered)->Values, Files);
								else Files.Add(Upcoming.Provider->ShardedEntry() ? Upcoming.Provider->ShardedEntry() : PropertyFile);
							}
							for(const FString& File:Files)
							{
								const FString Path=Upcoming.Draft.Directory/File;
								TArray<uint8> Bytes;
								auto& Saved=PendingDocuments.Add(Path);
								if(FFileHelper::LoadFileToArray(Bytes,*Path))Saved=FIoHash::HashBuffer(Bytes.GetData(),Bytes.Num());
							}
						}
						for(const auto& Item:Selected)ObserveSelected(Item);
						for(const auto& Item:Plans)ObserveSelected(Item);
						Deferred->ResumeWith([Self=AsShared(),Dir](FIssue Failure)
						{
							FString Directory=Dir;
						if (!Failure.Code.IsEmpty() || !FDeferredDraftApply::Current()->Validate(Failure) ||
							!Self->StillSelected(Failure, Directory))
							return Self->PreparationIssue(Failure, Directory);
							return Self->Advance();
						});
						return State(TEXT("preparing"));
					}
					continue;
				}
				TSharedPtr<FJsonObject> Authored;
				if (Plan.Draft.SavedIntent)
				{
					TArray<FIssue> Conflicts;
					if (!SyncExisting(Plan.Draft,*Plan.Provider,Codec,Conflicts,Issue,Mode != TEXT("check"))) return Reject(Issue,Dir,PropertyFile);
					if (Mode != TEXT("check") && !ReadDraft(Dir,Plan.Draft,Codec,Issue)) return Reject(Issue,Dir);
				}
				if (!Plan.Draft.Authored && !ReadProperties(Plan.Draft, Codec, Authored, Issue)) return Reject(Issue,Dir,PropertyFile);
				if (!LocalIntents(Plan.Draft,Plan.Fields,Issue)) return Reject(Issue,Dir,PropertyFile);
				UE_LOG(LogTemp,Display,TEXT("Asset edit plan provider=%s author_files_read=1 native_field_candidates=%d"),*Plan.Draft.Provider,Plan.Fields.Num());
				if (!Plan.Draft.Target.Create && Plan.Fields.IsEmpty()) continue;
				const auto Events = UnpublishedChanges(Plan.Draft.Target.Package,Dir);
				if (Events.bRootReplaced) return Reject({TEXT("target_replaced"),TEXT("The selected native object has been replaced.")},Dir);
				FObservation Native;
				if (!ReadCurrent(Plan.Draft,*Plan.Provider,Plan.Draft.bEngineChanged ? nullptr : &Plan.Fields,Native,Issue)) return Reject(Issue,Dir,PropertyFile);
				if (!CheckMembers(Plan.Draft,Native,Events,Issue)) return Reject(Issue,Dir,PropertyFile);
				const auto Original=Plan.Draft.Authored;
				if (!RebaseFieldIdentities(Plan.Draft,Native,&Request,Issue)) return Reject(Issue,Dir,PropertyFile);
				if (Original!=Plan.Draft.Authored)
				{
					Plan.Fields.Reset();
					if (!LocalIntents(Plan.Draft,Plan.Fields,Issue)) return Reject(Issue,Dir,PropertyFile);
				}
				auto Merge = MergeFields(Plan.Draft,*Native.Properties,&Request);
				if (!Merge.Issues.IsEmpty()) return Reject(Merge.Issues[0],Dir,PropertyFile);
				if (!Plan.Draft.Target.Create && Merge.Changes->Values.IsEmpty()) continue;
				Plan.Intent = MakeShared<FJsonObject>();
				for (const auto& G : Merge.Changes->Values)
				{
					auto Rows = MakeShared<FJsonObject>();
					for (const auto& P : G.Value->AsObject()->Values) Rows->SetField(P.Key,Plan.Draft.Authored->GetObjectField(G.Key)->TryGetField(P.Key));
					Plan.Intent->SetObjectField(G.Key, Rows);
				}
				Plan.Draft.Target.Bindings = Native.NativeBindings;
				Plan.Effective = Merge.Changes;
				if (!Plan.Provider->Prepare(Plan.Draft.Target, Merge.Changes.ToSharedRef(), Plan.Write, Issue))
				{
					if (!Issue.Key.IsEmpty() && Issue.Root.IsEmpty() && (Issue.File.IsEmpty() || Issue.File==PropertyFile))
						DescribeInvalidField(Issue, ReadDraftValue(Plan.Draft.Authored, Issue.Key));
					return PreparationIssue(Issue, Dir, PropertyFile);
				}
				for (const auto& Group : Plan.Effective->Values)
					for (const auto& Field : Group.Value->AsObject()->Values)
						Plan.Documents.Feedback.Select(PropertyFile, {UaiJson::Name(Group.Key), UaiJson::Name(Field.Key), TEXT("value")});
				Plans.Add(MoveTemp(Plan));
			}
			// An explicitly named, already saved native product has no selected local draft.
			// It participates in the same commit ordering and status reporting without consuming an unselected workspace.
			for (const FString& Package : Bindings.TakeSavedProducts())
			{
				FPending Product;Product.Draft.Target.Package=Package;
				FIssue Issue;Product.Provider=Resolve(Product.Draft.Target,Issue);
				if(!Product.Provider) return Reject(Issue);
				Bindings.Select(Package);
			if (!Product.Provider->PrepareRelated(Product.Draft.Target, {}, Product.Write, Issue))
				return PreparationIssue(Issue);
				if(Product.Write)Plans.Add(MoveTemp(Product));
			}
			Plans.Sort([](const FPending& A,const FPending& B){return A.Draft.Target.Package<B.Draft.Target.Package;});
			TMap<FString,int32> PendingRoots;
			for (int32 I=0;I<Plans.Num();++I) PendingRoots.Add(Plans[I].Draft.Target.Package,I);
			TArray<int32> Order;
	// Run external prerequisites of an indivisible product before any of
	// its packages. Keep package order inside that product for preflight.
	if (Bindings.JointCommit)
	{
		TSet<FString> External;
		for (const FString& Member : Bindings.Joined)
			if (PendingRoots.Contains(Member))
				for (const FString& Dependency : Bindings.Required(Member))
					if (!Bindings.Joined.Contains(Dependency)) External.Add(Dependency);
		for (const FString& Member : Bindings.Joined)
			for (const FString& Dependency : External) Bindings.Require(Member,Dependency);
	}
			auto Depends=[&](const auto& Self,const FString& From,const FString& To,TSet<FString>& Visited)->bool
			{
				if (Visited.Contains(From)) return false;
				Visited.Add(From);
				for (const auto& Other:Bindings.Required(From)) if (PendingRoots.Contains(Other) && (Other==To || Self(Self,Other,To,Visited))) return true;
				return false;
			};
			while (!PendingRoots.IsEmpty())
			{
				int32 Ready=INDEX_NONE;
				for (int32 I=0;I<Plans.Num();++I)
				{
					const auto& Package=Plans[I].Draft.Target.Package;
					if (!PendingRoots.Contains(Package)) continue;
					bool Waiting=false;for (const auto& D:Bindings.Required(Package)) if (PendingRoots.Contains(D)) {Waiting=true;break;}
					if (!Waiting) {Ready=I;break;}
				}
				if (Ready!=INDEX_NONE)
				{Order.Add(Ready);PendingRoots.Remove(Plans[Ready].Draft.Target.Package);continue;}
				// Ordinary UObject references can bind once the referenced factory object exists.
				// A generated parent must itself be constructible before declaring a child.
				for (int32 I=0;I<Plans.Num();++I)
				{
					auto& P=Plans[I];const auto& Package=P.Draft.Target.Package;
					if (!PendingRoots.Contains(Package) || !P.Draft.Target.Create) continue;
					TSet<FString> Visited;if (!Depends(Depends,Package,Package,Visited)) continue;
					bool WaitParent=false;for (const auto& D:Bindings.Parents(Package)) if (PendingRoots.Contains(D)) {WaitParent=true;break;}
					if (!WaitParent) {Ready=I;break;}
				}
				if (Ready==INDEX_NONE) return Reject({TEXT("inheritance_cycle"),TEXT("The selected assets cannot construct their parent chain.")});
				auto& P=Plans[Ready];
				if (Mode==TEXT("check"))
				{PendingRoots.Remove(P.Draft.Target.Package);continue;}
				Bindings.BeginCommit();Bindings.Select(P.Draft.Target.Package);
				TUniquePtr<IPreparedWrite> Declare;FIssue Issue;
				if (!P.Provider->PrepareEdits(P.Draft.Target,{},Declare,Issue) || !Declare) return Reject(Issue,P.Draft.Directory);
				const auto Saved=Declare->Commit();
				if (!Saved.bSaved) return Reject(Saved.Issue,P.Draft.Directory);
				P.Draft.Target.SourcePackages.Add(P.Draft.Target.Package,{});
				TArray<FIssue> Conflicts;
				if (!RecordNativeSave(P.Draft,MakeShared<FJsonObject>(),Codec,Issue,Saved.PackageIdentity) ||
					!SyncDocuments(P.Draft,*P.Provider,Codec,Conflicts,Issue,true)) return Reject(Issue,P.Draft.Directory);
				if (!Conflicts.IsEmpty()) return Reject(Conflicts[0],P.Draft.Directory);
				return Apply(Request,Codec,bPreview,bSkipMissingPreview);
			}
			// The selected plans now own their native transaction objects. A held source package would prevent the
			// existing publisher from unloading it for independent disk readback.
			if(auto* Deferred=FDeferredDraftApply::Current())Deferred->ReleaseObservations();
			if (Mode == TEXT("check"))
			{
				auto Checked=State(TEXT("checked"));
				AppendFieldEffects(*Checked, Plans, false);
				return Checked;
			}
			TArray<FPending> Ordered;for (int32 I:Order) Ordered.Add(MoveTemp(Plans[I]));Plans=MoveTemp(Ordered);
			Bindings.BeginCommit();
			if (Plans.IsEmpty()) return State(TEXT("unchanged"));
			TArray<TSharedPtr<FJsonValue>> Assets, Warnings;
			struct FCommitReport
			{
				const FPending* Plan;
				FString State;
				TFunction<TSharedPtr<FJsonObject>()> Readback;
			};
			TArray<FCommitReport> Reports;
			auto AppendReadback = [&](FJsonObject& Reply)
			{
				TArray<TSharedPtr<FJsonValue>> Rows;
				for (auto& Report : Reports)
				{
					auto Row = MakeShared<FJsonObject>();
					Row->SetStringField(TEXT("asset"), Report.Plan->Draft.Target.Package);
					Row->SetStringField(TEXT("state"), Report.State);
					Report.Plan->Documents.Feedback.Append(*Row, Report.Plan->Provider == PreviewProvider);
					auto Details = Report.Readback ? Report.Readback() : nullptr;
					Row->SetObjectField(TEXT("result"), Details ? Details : TSharedPtr<FJsonObject>(MakeShared<FJsonObject>()));
					Rows.Add(MakeShared<FJsonValueObject>(Row));
				}
				if (!Rows.IsEmpty()) Reply.SetArrayField(TEXT("readback"), MoveTemp(Rows));
			};
			TOptional<FScopedNativeRules> FinalObservation;
	TMap<FString,FWriteResult> JointResults;
	TArray<FString> Joined;
	if (Bindings.JointCommit)
		for (const auto& Plan : Plans)
			if (Bindings.Joined.Contains(Plan.Draft.Target.Package)) Joined.Add(Plan.Draft.Target.Package);
			for (int32 Index = 0; Index < Plans.Num(); ++Index)
			{
				FPending& Plan = Plans[Index];
				const double CommitStart = FPlatformTime::Seconds();
		const bool Grouped=Joined.Contains(Plan.Draft.Target.Package);
		if (Grouped && JointResults.IsEmpty()) Bindings.JointCommit(Joined,JointResults);
		auto Applied = Grouped ? MoveTemp(JointResults.FindChecked(Plan.Draft.Target.Package)) : Plan.Write->Commit();
				const double CommitMs = (FPlatformTime::Seconds() - CommitStart) * 1000.;
				UE_CLOG(CommitMs>100.,LogTemp, Display, TEXT("Asset edit native transaction asset=%s elapsed_ms=%.3f"), *Plan.Draft.Target.Package, CommitMs);
				auto Asset = MakeShared<FJsonObject>();
				Asset->SetStringField(TEXT("asset"), Plan.Draft.Target.Package);
				Asset->SetStringField(TEXT("state"), Applied.State);
		if (Applied.Restoration) Asset->SetObjectField(TEXT("recovery"),Applied.Restoration);
				Assets.Add(MakeShared<FJsonValueObject>(Asset));
				if (!Applied.bSaved)
				{
					for (int32 Next = Index + 1; Next < Plans.Num(); ++Next)
					{
						auto Pending = MakeShared<FJsonObject>();
						Pending->SetStringField(TEXT("asset"), Plans[Next].Draft.Target.Package);
				const auto* Related=JointResults.Find(Plans[Next].Draft.Target.Package);
				Pending->SetStringField(TEXT("state"),Related ? Related->State : FString(TEXT("not_started")));
				if (Related && Related->Restoration) Pending->SetObjectField(TEXT("recovery"),Related->Restoration);
						Assets.Add(MakeShared<FJsonValueObject>(Pending));
					}
					auto Out = State(TEXT("incomplete"));
					Out->SetArrayField(TEXT("assets"), MoveTemp(Assets));
					AppendReadback(*Out);
					if (!Warnings.IsEmpty()) Out->SetArrayField(TEXT("warnings"), MoveTemp(Warnings));
			const auto* Failed=&Plan;
			if (Grouped && !Applied.Issue.Root.IsEmpty())
				for (const auto& Candidate : Plans)
					if (Candidate.Draft.Target.Package==Applied.Issue.Root)
					{
						Failed=&Candidate;
						Applied.Issue.Root=Failed->Draft.Directory;
						break;
					}
			const FString File = !Failed->Documents.Edits.IsEmpty() ? Failed->Documents.Edits[0].File :
				(Failed->Provider->ShardedEntry() ? Failed->Provider->ShardedEntry() : PropertyFile);
			Out->SetArrayField(TEXT("issues"), {MakeShared<FJsonValueObject>(Diagnostic(Applied.Issue, Failed->Draft.Directory, File))});
					return Out;
				}
				Reports.Add({&Plan, Applied.State, MoveTemp(Applied.Readback)});
				Plan.Documents.Feedback.PublishedKeys=MoveTemp(Applied.PublishedKeys);
				FIssue Issue;
				if (Plan.Draft.Directory.IsEmpty()) continue;
				if (Plan.Provider->ShardedEntry())
				{
					TArray<FIssue> Conflicts;
					FJsonObject SavedBindings;
					if (Plan.Draft.Target.Create) Plan.Draft.Target.SourcePackages.Add(Plan.Draft.Target.Package,{});
					for (const auto& Edit : Plan.Documents.Edits)
						if (!Edit.Opened && Edit.Bindings) SavedBindings.SetObjectField(Edit.File, Edit.Bindings);
					for (const auto& File : Applied.DocumentBindings)
					{
						if (!Plan.Draft.Target.Bindings) Plan.Draft.Target.Bindings=MakeShared<FJsonObject>();
						Plan.Draft.Target.Bindings->SetObjectField(File.Key,File.Value);
						SavedBindings.SetObjectField(File.Key,File.Value);
					}
					// Only the last commit's native readback is still current when
					// feedback is collected. Never treat an authored draft as readback.
					if (Index==Plans.Num()-1 && !Plan.EffectFields.IsEmpty())
						FinalObservation.Emplace(*Plan.Provider,Plan.Draft.Target);
					const double RefreshStart = FPlatformTime::Seconds();
					if (!RecordNativeSave(Plan.Draft,Plan.Intent.ToSharedRef(),Codec,Issue,Applied.PackageIdentity,&SavedBindings) ||
						!UpdateDocuments(Plan.Draft,*Plan.Provider,Codec,Plan.Documents,Conflicts,Issue,true))
					{
						Issue.Code=TEXT("draft_refresh_pending");
						Warnings.Add(MakeShared<FJsonValueObject>(Diagnostic(Issue,Plan.Draft.Directory)));
					}
					const double RefreshMs=(FPlatformTime::Seconds() - RefreshStart)*1000.;
					UE_CLOG(RefreshMs>100.,LogTemp, Display, TEXT("Asset edit workspace refresh asset=%s elapsed_ms=%.3f"), *Plan.Draft.Target.Package, RefreshMs);
					for (const auto& C : Conflicts) Warnings.Add(MakeShared<FJsonValueObject>(Diagnostic(C,Plan.Draft.Directory)));
					continue;
				}
				MarkNativeSave(Plan.Draft.Target.Package, Plan.Fields);
				RememberRemovedMembers(Plan.Draft,*Plan.Effective);
				TArray<FIssue> Conflicts;
				if (!RecordNativeSave(Plan.Draft,Plan.Intent.ToSharedRef(),Codec,Issue) ||
					!SyncExisting(Plan.Draft,*Plan.Provider,Codec,Conflicts,Issue,true,{},&Plan.Documents.Feedback))
				{
					Issue.Code = TEXT("draft_refresh_pending");
					Warnings.Add(MakeShared<FJsonValueObject>(Diagnostic(Issue, Plan.Draft.Directory)));
				}
				for (const auto& C : Conflicts) Warnings.Add(MakeShared<FJsonValueObject>(Diagnostic(C,Plan.Draft.Directory)));
			}
			auto Out = State(TEXT("applied"));
			AppendFieldEffects(*Out, Plans, true);
			AppendReadback(*Out);
			if (!Warnings.IsEmpty()) Out->SetArrayField(TEXT("warnings"), MoveTemp(Warnings));
			return Out;
		}
		void PublicPreviewAddresses(FJsonObject& Result)
		{
			for (const TCHAR* Field:{TEXT("issues"),TEXT("warnings")})
			{
				const TArray<TSharedPtr<FJsonValue>>* Items=nullptr;
				if (!Result.TryGetArrayField(Field,Items)) continue;
				for (const auto& Item:*Items)
				{
					const TSharedPtr<FJsonObject>* At=nullptr;
					if (!Item->AsObject()->TryGetObjectField(TEXT("at"),At)) continue;
					FString Root;
					if (!(*At)->TryGetStringField(TEXT("root"),Root) || FPaths::GetCleanFilename(Root)!=TEXT("preview")) continue;
					(*At)->SetStringField(TEXT("root"),FPaths::GetPath(Root));
					FString File;
					if ((*At)->TryGetStringField(TEXT("file"),File)) (*At)->SetStringField(TEXT("file"),TEXT("preview")/File);
				}
			}
		}
		TSharedRef<FJsonObject> ApplyScope(const FJsonObject& Request,const IDraftServices& Codec)
		{
			FString Scope=TEXT("content"),Mode=TEXT("commit");
			Request.TryGetStringField(TEXT("scope"),Scope);
			Request.TryGetStringField(TEXT("mode"),Mode);
			if (Scope==TEXT("content")) return Apply(Request,Codec);
			if (Scope!=TEXT("preview") && Scope!=TEXT("both"))
				return Reject({TEXT("invalid_scope"),TEXT("Choose content, preview or both.")});
			FJsonObject PreviewRequest(Request);
			const TArray<TSharedPtr<FJsonValue>>* Resolutions=nullptr;
			if (Request.TryGetArrayField(TEXT("resolve"),Resolutions))
			{
				TArray<TSharedPtr<FJsonValue>> Local;
				for (const auto& Row:*Resolutions)
				{
					const TSharedPtr<FJsonObject>* At=nullptr;
					FString Root,File;
					if (Row->Type!=EJson::Object || !Row->AsObject()->TryGetObjectField(TEXT("at"),At) ||
						!(*At)->TryGetStringField(TEXT("root"),Root) || !(*At)->TryGetStringField(TEXT("file"),File) || !File.RemoveFromStart(TEXT("preview/"))) continue;
					auto Address=MakeShared<FJsonObject>(**At);
					Address->SetStringField(TEXT("root"),Root/TEXT("preview"));Address->SetStringField(TEXT("file"),File);
					auto Copy=MakeShared<FJsonObject>(*Row->AsObject());Copy->SetObjectField(TEXT("at"),Address);
					Local.Add(MakeShared<FJsonValueObject>(Copy));
				}
				PreviewRequest.SetArrayField(TEXT("resolve"),MoveTemp(Local));
			}
			auto RunPreview=[&Codec,Scope](const FJsonObject& Input){
				auto Out=Apply(Input,Codec,true,Scope==TEXT("both"));PublicPreviewAddresses(*Out);return Out;
			};
			if (Scope==TEXT("preview")) return RunPreview(PreviewRequest);
			auto Out=State(TEXT("rejected"));
			FJsonObject CheckContent(Request),CheckPreview(PreviewRequest);
			CheckContent.SetStringField(TEXT("mode"),TEXT("check"));
			CheckPreview.SetStringField(TEXT("mode"),TEXT("check"));
			return FDeferredDraftApply::Then(Apply(CheckContent,Codec),[Out,Request,CheckPreview,PreviewRequest,Mode,RunPreview,&Codec](auto Content)
			{
				auto Preview=RunPreview(CheckPreview);
				Out->SetObjectField(TEXT("content"),Content);Out->SetObjectField(TEXT("preview"),Preview);
				auto Accepted=[](const auto& R){return R->GetStringField(TEXT("status"))==TEXT("checked");};
			if (!Accepted(Content) || !Accepted(Preview))
			{
				const FString ContentState=Content->GetStringField(TEXT("status"));
				const FString PreviewState=Preview->GetStringField(TEXT("status"));
				if ((ContentState==TEXT("incomplete") && PreviewState!=TEXT("rejected")) ||
					(PreviewState==TEXT("incomplete") && ContentState!=TEXT("rejected")))
					Out->SetStringField(TEXT("status"),TEXT("incomplete"));
				return Out;
			}
				if (Mode==TEXT("check")) {Out->SetStringField(TEXT("status"),TEXT("checked"));return Out;}
				return FDeferredDraftApply::Then(Apply(Request,Codec),[Out,PreviewRequest,RunPreview](auto Saved)
				{
					Out->SetObjectField(TEXT("content"),Saved);
					const FString ContentState=Saved->GetStringField(TEXT("status"));
					if (ContentState!=TEXT("applied") && ContentState!=TEXT("unchanged"))
					{Out->SetStringField(TEXT("status"),ContentState);Out->SetObjectField(TEXT("preview"),State(TEXT("not_started")));return Out;}
					auto Preview=RunPreview(PreviewRequest);Out->SetObjectField(TEXT("preview"),Preview);
					const FString PreviewState=Preview->GetStringField(TEXT("status"));
					Out->SetStringField(TEXT("status"),PreviewState==TEXT("applied") ? PreviewState : PreviewState==TEXT("unchanged") ? ContentState : FString(TEXT("incomplete")));
					return Out;
				});
			});
		}
	}

	void SetPreviewDraftProvider(TSharedPtr<IDocumentProvider> Provider) {PreviewProvider=MoveTemp(Provider);}
	void RegisterProvider(TSharedRef<IRootProvider> Provider) { Providers().Add(Provider->TypeId(), Provider); }
	bool ReadBoundDocumentIntents(const FString& Directory,const FString& Package,const IDraftServices& Services,TArray<FDocumentEdit>& Edits,FIssue& Issue)
	{
		FTarget Target; Target.Package=Package;
		const auto Provider=Resolve(Target,Issue);
		return Provider && ReadDocumentIntents(Directory,Package,*Provider,Services,Target,Edits,Issue);
	}
	void UnregisterProvider(const FString& Type) { Providers().Remove(Type); }

	FString SearchRoot(const FString& Root)
	{
		FString Package;
		if (ParsePackage(Root,Package)) return Package;
		FString Path=Root;
		FPaths::NormalizeDirectoryName(Path);
		const FString Prefix=DraftRoot()+TEXT("/");
		if (!Path.StartsWith(Prefix) || !ParsePackage(TEXT("/")+Path.Mid(Prefix.Len()),Package) ||
			!FPaths::IsSamePath(Path,DraftPath(Package))) return Root;
		const auto* Known=OpenDirectories.Find(Package);
		if (!Known || Known->Num()!=1 || !FPaths::IsSamePath(*Known->CreateConstIterator(),Path)) return Root;
		if (PackagesWithProfileDrafts.Contains(Package)) return Root;
		return Package;
	}
	TSharedRef<FJsonObject> Execute(FName Command, const FJsonObject& Request, const IDraftServices& Codec)
	{
		if (Command == TEXT("asset.apply")) return ApplyScope(Request,Codec);
		FLocation At;
		const bool bFind = Command == TEXT("asset.find");
		if (!ReadLocation(Request, At, bFind)) return Reject({TEXT("invalid_location"), bFind
			? TEXT("Use an asset path, {folder}, or {root, key:[names or indices]}. Specify file for a child document.")
			: TEXT("Select an asset or draft. A key needs both root and file.")});
		if (bFind) return Search(Request,[&](const FJsonObject& Input){
			FLocation Selected;
			if (!ReadLocation(Input,Selected,true)) return Reject({TEXT("invalid_location"),TEXT("Select an asset or a readable file and key.")});
			return Find(Input,Selected,Codec);
		});
		if (Command == TEXT("asset.open")) return Open(Request, At, Codec);
		return Reject({TEXT("unknown_command"), TEXT("The requested asset operation is unknown.")});
	}
}
