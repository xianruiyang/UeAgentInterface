#include "DomainAdapters/WorldSpatial/UeAgentLevelDraftProvider.h"
#include "UeAgentAssetSearchText.h"
#include "UeAgentJsonFields.h"
#include "UObject/LazyObjectPtr.h"

#include "Components/ActorComponent.h"
#include "Components/SceneComponent.h"
#include "AssetSelection.h"
#include "Core/ContentDiscovery/UeAgentNativeTypeDiscovery.h"
#include "UeAgentEditDiscovery.h"
#include "Core/HjsonWorkspace/UeAgentHjsonWorkspace.h"
#include "Core/HjsonWorkspace/UeAgentDraftServices.h"
#include "DomainAdapters/ModelingGeometry/UeAgentModelingSolid.h"
#include "Core/StateSemantic/UeAgentCanonicalValueJson.h"
#include "DomainAdapters/WorldSpatial/UeAgentReadEditorWorld.h"
#include "Domains/Level/Authoring/UeAgentLevelAuthoringAuthorability.h"
#include "Domains/PCG/Authoring/UeAgentPcgComponentAuthoring.h"
#include "Domains/Level/Authoring/UeAgentLevelAuthoringDescriptors.h"
#include "Domains/Level/Authoring/UeAgentLevelAuthoringRegistration.h"
#include "Domains/Level/Authoring/UeAgentLevelAuthoringState.h"
#include "Domains/Level/Authoring/UeAgentLevelAuthoringSpatial.h"
#include "Core/Contract/UeAgentDiagnostic.h"
#include "Domains/Level/Authoring/UeAgentLevelAuthoringApplyProvider.h"
#include "Domains/Level/Authoring/UeAgentLevelPartitionReadScope.h"
#include "Engine/Level.h"
#include "Engine/Engine.h"
#include "Engine/LevelStreaming.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "WorldPartition/WorldPartition.h"
#include "WorldPartition/WorldPartitionActorDescInstance.h"
#include "GameFramework/Actor.h"
#include "GameFramework/WorldSettings.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/TransactionObjectEvent.h"
#include "UeAgentAssetEdit.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringState.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringTypeDescriptors.h"
#include "Utilities/AuthoringCore/UeAgentDraftFieldRule.h"
#include "Utilities/AuthoringCore/UeAgentDetailsAuthoringService.h"
#include "Utilities/AuthoringCore/UeAgentPropertyReadScope.h"
#include "UObject/UnrealType.h"
#include "UObject/Package.h"

namespace UE::UAI::DomainAdapters::WorldSpatial
{
	using namespace AssetEdit;
	using namespace UeAgentLevelAuthoring;
	using namespace UeAgentAuthoringState;
	namespace
	{
		struct FLevelChanges { TMap<FGuid,uint64> Actors; uint64 World = 0; };
		TMap<FString,FLevelChanges> LevelEvents;
		TMap<FString,uint64> WorkspaceEvents;
		TMap<FString,FString> WorkspacePackages;
		TMap<FString,TSharedPtr<FJsonObject>> WorkspaceBindings;
		uint64 EventRevision=0;
		bool bReadingLevel=false;
		FDelegateHandle LevelModified,LevelProperty,LevelTransaction,ActorAdded,ActorDeleted,ActorMoved;

		void OnLevelObject(UObject* Object)
		{
			if (!Object || bReadingLevel || !IsInGameThread() || UE::GetIsEditorLoadingPackage() || Object->HasAnyFlags(RF_ClassDefaultObject|RF_NeedLoad|RF_NeedPostLoad)) return;
			AActor* Actor=Cast<AActor>(Object);
			if (auto* C=Cast<UActorComponent>(Object)) Actor=C->GetOwner();
			const UPackage* Package=Actor && Actor->GetLevel() ? Actor->GetLevel()->GetOutermost() : Object->GetOutermost();
			auto* Events=Package ? LevelEvents.Find(Package->GetName()) : nullptr;
			if (!Events) return;
			if (Actor && Actor->GetActorGuid().IsValid()) Events->Actors.Add(Actor->GetActorGuid(),++EventRevision);
			else if (Object->IsA<UWorld>() || Object->IsA<ULevelStreaming>() || Object->IsA<ULevel>()) Events->World=++EventRevision;
		}
		void BeginWatching()
		{
			if (LevelModified.IsValid()) return;
			LevelModified=FCoreUObjectDelegates::OnObjectModified.AddStatic(&OnLevelObject);
			LevelProperty=FCoreUObjectDelegates::OnObjectPropertyChanged.AddLambda([](UObject* O,FPropertyChangedEvent&){ OnLevelObject(O); });
			LevelTransaction=FCoreUObjectDelegates::OnObjectTransacted.AddLambda([](UObject* O,const FTransactionObjectEvent&){ OnLevelObject(O); });
			if (GEngine)
			{
				ActorAdded=GEngine->OnLevelActorAdded().AddLambda([](AActor* A){ OnLevelObject(A); });
				ActorDeleted=GEngine->OnLevelActorDeleted().AddLambda([](AActor* A){ OnLevelObject(A); });
				ActorMoved=GEngine->OnActorMoved().AddLambda([](AActor* A){ OnLevelObject(A); });
			}
		}
		void EndWatching()
		{
			FCoreUObjectDelegates::OnObjectModified.Remove(LevelModified); LevelModified.Reset();
			FCoreUObjectDelegates::OnObjectPropertyChanged.Remove(LevelProperty);
			FCoreUObjectDelegates::OnObjectTransacted.Remove(LevelTransaction);
			if (GEngine)
			{
				GEngine->OnLevelActorAdded().Remove(ActorAdded);
				GEngine->OnLevelActorDeleted().Remove(ActorDeleted);
				GEngine->OnActorMoved().Remove(ActorMoved);
			}
			LevelEvents.Reset(); WorkspaceEvents.Reset(); WorkspacePackages.Reset(); WorkspaceBindings.Reset();
		}
		struct FMember
		{
			AActor* Actor;
			FString Key;
			FString File;
			TArray<UActorComponent*> Components;
			bool bPreviouslyBound = false;
		};

		struct FLayout
		{
			TArray<FMember> Actors;
			TMap<FString,FString> PackageByFile;
			TArray<FString> EmptyFiles;
			TMap<FString,TSharedPtr<FJsonObject>> LocalObjects;
			TMap<FString,FString> GuidKeys;
			TSharedRef<FJsonObject> Sections = MakeShared<FJsonObject>();

			// Build only for edit/resolve paths. The cold writer visits members in order.
			mutable TMap<FString,TMap<FString,int32>> ByAddress;
			const FMember* FindMember(const FString& File, const FString& Key) const
			{
				if (ByAddress.IsEmpty())
					for (int32 I = Actors.Num() - 1; I >= 0; --I)
						ByAddress.FindOrAdd(Actors[I].File).Add(Actors[I].Key, I);
				const auto* InFile = ByAddress.Find(File);
				const int32* Index = InFile ? InFile->Find(Key) : nullptr;
				return Index ? &Actors[*Index] : nullptr;
			}
		};

		bool Fail(FIssue& Issue, const Contract::FDiagnostic& Error)
		{
			Issue = {Error.Code, Error.PublicMessage};
			return false;
		}

		struct FDistinctNames
		{
			TSet<FString> Taken;
			TMap<FString, int32> Next;

			FString Claim(const FString& Base)
			{
				const FString Folded = Base.ToLower();
				if (!Taken.Contains(Folded)) { Taken.Add(Folded); return Base; }
				int32& Suffix = Next.FindOrAdd(Folded, 2);
				FString Key;
				do { Key = Base + TEXT("#") + FString::FromInt(Suffix++); } while (Taken.Contains(Key.ToLower()));
				Taken.Add(Key.ToLower());
				return Key;
			}
		};

		TSharedRef<FJsonObject> Address(const FMember& Member, const UObject* Component = nullptr)
		{
			auto At = MakeShared<FJsonObject>();
			At->SetStringField(TEXT("file"), Member.File);
			TArray<TSharedPtr<FJsonValue>> Key{MakeShared<FJsonValueString>(TEXT("actors")), MakeShared<FJsonValueString>(Member.Key)};
			if (Component) { Key.Add(MakeShared<FJsonValueString>(TEXT("components"))); Key.Add(MakeShared<FJsonValueString>(Component->GetName())); }
			At->SetArrayField(TEXT("key"), MoveTemp(Key));
			return At;
		}

		FString ActorId(const TSharedPtr<FJsonValue>& Bound)
		{
			FString Id;
			if (Bound && Bound->Type==EJson::Object) Bound->AsObject()->TryGetStringField(TEXT("actor"),Id);
			else if (Bound) Bound->TryGetString(Id);
			return Id;
		}
		TSharedPtr<FJsonObject> InstanceIds(const TSharedPtr<FJsonValue>& Bound)
		{
			const TSharedPtr<FJsonObject>* Ids=nullptr;
			return Bound && Bound->Type==EJson::Object && Bound->AsObject()->TryGetObjectField(TEXT("instances"),Ids) ? *Ids : nullptr;
		}
		void BindActor(FJsonObject& Ids,const FMember& Member)
		{
			const FString Id=Member.Actor->GetActorGuid().ToString(EGuidFormats::Digits);
			auto Instances=MakeShared<FJsonObject>();
			for (auto* Component : Member.Components)
			{
				const FUniqueObjectGuid Existing(Component);
				if (Existing.IsValid()) Instances->SetStringField(Component->GetName(),Existing.ToString());
			}
			const FString Label=Member.Actor->GetActorLabel();
			if (Instances->Values.IsEmpty() && Label==Member.Key) { Ids.SetStringField(Member.Key,Id); return; }
			auto Row=MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("actor"),Id);
			if (!Instances->Values.IsEmpty()) Row->SetObjectField(TEXT("instances"),Instances);
			if (Label!=Member.Key) Row->SetStringField(TEXT("label"),Label);
			Ids.SetObjectField(Member.Key,Row);
		}
		FLayout Layout(UWorld& World, const FJsonObject* SavedBindings = nullptr,bool bNamesOnly=false)
		{
			FLayout Out;
			TMap<FGuid,TPair<FString,FString>> Prior;
			TMap<FString,TSet<FString>> Reserved;
			TMap<FString, TArray<FString>> PriorFiles;
			if (SavedBindings) for (const auto& File : SavedBindings->Values)
			{
				const FString& FileName = UaiJson::Name(File.Key);
				if (File.Value->Type!=EJson::Object) continue;
				if (FileName.StartsWith(TEXT("actors/")) && FileName.EndsWith(TEXT(".hjson")))
					PriorFiles.FindOrAdd(FPaths::GetPath(FileName)).Add(FileName);
				for (const auto& Actor : File.Value->AsObject()->Values)
				{
					const FString& ActorName = UaiJson::Name(Actor.Key);
					FGuid Guid;
					if (FGuid::Parse(ActorId(Actor.Value),Guid))
					{
						Prior.Add(Guid,{FileName,ActorName});
						Reserved.FindOrAdd(FPaths::GetPath(FileName)).Add(ActorName.ToLower());
					}
				}
			}
			TMap<FString,TArray<AActor*>> Levels;
			// Membership belongs to loaded levels. The set of editable actors
			// can be empty on a new map or after removing its last member.
			for (const ULevel* Level : World.GetLevels())
			{
				if (!Level || Level->GetWorld() != &World) continue;
				const UPackage* Owner = Level->GetOutermost();
				if (Owner && !Owner->HasAnyPackageFlags(PKG_PlayInEditor) && !Owner->HasAnyFlags(RF_Transient))
					Levels.FindOrAdd(Owner->GetName());
			}
			for (TActorIterator<AActor> It(&World, AActor::StaticClass(), EActorIteratorFlags::SkipPendingKill); It; ++It)
				if (EvaluateActorAuthorability(World, **It).bAuthorable)
					Levels.FindOrAdd(It->GetLevel()->GetOutermost()->GetName()).Add(*It);
			TArray<FString> Packages;
			Levels.GetKeys(Packages);
			Packages.Sort();
			FDistinctNames Subdirectories;
			for (const FString& Package : Packages)
			{
				auto& Actors = Levels.FindChecked(Package);
				Actors.Sort([](const AActor& A, const AActor& B)
				{
					const int32 Order = A.GetActorLabel().Compare(B.GetActorLabel());
					return Order == 0 ? A.GetActorGuid() < B.GetActorGuid() : Order < 0;
				});
				const FString Section = Subdirectories.Claim(FPackageName::GetShortName(Package));
				const FString Directory = TEXT("actors") / Section;
				FDistinctNames Labels, Filenames;
				Labels.Taken = Reserved.FindRef(Directory);
				TArray<TSharedPtr<FJsonValue>> Files;
				TSet<FString> Listed;
				auto ListFile = [&](const FString& Path)
				{
					if (Listed.Contains(Path)) return;
					Listed.Add(Path);
					Out.PackageByFile.Add(Path, Package);
					Files.Add(MakeShared<FJsonValueString>(Path));
				};
				// The first shard is the insertion address, even before spawning
				// the first actor. A live member disappearing doesn't imply that
				// its document is empty: it can contain uncommitted additions.
				FString File = Directory / TEXT("Actors.hjson");
				if (auto* Previous = PriorFiles.Find(Directory); Previous && !Previous->IsEmpty())
				{
					Previous->Sort();
					if (!Previous->Contains(File)) File = (*Previous)[0];
					ListFile(File);
					for (const auto& Path : *Previous) ListFile(Path);
				}
				else ListFile(File);
				Filenames.Claim(FPaths::GetBaseFilename(File));
				if (Actors.IsEmpty()) Out.EmptyFiles.Add(File);
				for (int32 Index = 0; Index < Actors.Num(); ++Index)
				{
					AActor* Actor = Actors[Index];
					FString Label = Actor->GetActorLabel();
					if (Label.IsEmpty()) Label = Actor->GetClass()->GetName();
					FMember& Member = Out.Actors.AddDefaulted_GetRef();
					Member.Actor = Actor;
					const auto* Old=Prior.Find(Actor->GetActorGuid());
					Member.bPreviouslyBound = Old != nullptr;
					Member.Key = Old ? Old->Value : Labels.Claim(Label);
					// Keep a natural range of neighboring labels together. Each member still
					// has its own readable key and a persistent native binding.
					if (Index > 0 && Index % 24 == 0)
					{
						FString Name = FPaths::MakeValidFileName(Label, TEXT('_')).Left(64).TrimEnd();
						if (Name.IsEmpty()) Name = TEXT("Actors");
						File = TEXT("actors") / Section / (Filenames.Claim(Name) + TEXT(".hjson"));
					}
					Member.File = Old ? Old->Key : File;
					ListFile(Member.File);
					if (bNamesOnly) continue;
					Out.GuidKeys.Add(Actor->GetActorGuid().ToString(EGuidFormats::DigitsWithHyphensLower), Member.Key);
					Out.LocalObjects.Add(Actor->GetPathName(), Address(Member));
					Actor->GetComponents(Member.Components);
					Member.Components.RemoveAll([&](UActorComponent* C){ return !C || !EvaluateComponentAuthorability(World,*C).bAuthorable; });
					Member.Components.Sort([](const UActorComponent& A,const UActorComponent& B){ return A.GetName() < B.GetName(); });
					for (const auto* C : Member.Components) Out.LocalObjects.Add(C->GetPathName(), Address(Member,C));
				}
				auto Level = MakeShared<FJsonObject>();
				Level->SetStringField(TEXT("package"), Package);
				Level->SetArrayField(TEXT("actor_files"), MoveTemp(Files));
				Out.Sections->SetObjectField(Section, Level);
			}
			return Out;
		}

		using FType = UeAgentAuthoringTypeDescriptors::FDescriptor;

		FString Kind(const FType& Type)
		{
			if (Type.ElementType && (Type.Kind == TEXT("array") || Type.Kind == TEXT("fixed_array"))) return Kind(*Type.ElementType) + TEXT("[]");
			if (!Type.EnumPath.IsEmpty()) return Type.Kind == TEXT("bitmask") ? TEXT("bitmask<") + Type.EnumPath + TEXT(">") : Type.EnumPath;
			return Type.StructPath.IsEmpty() ? Type.Kind : Type.StructPath;
		}

		TSharedPtr<FJsonValue> Readable(TSharedPtr<FJsonValue> Value, const FLayout& Layout, const FType* Type = nullptr);

		// Inside a native structure each member has its own codec value. Only unwrap at
		// that boundary, so a user's struct with a member named "fields" stays intact.
		TSharedPtr<FJsonValue> StructMember(const TSharedPtr<FJsonValue>& Value, const FLayout& Layout)
		{
			if (Value->Type != EJson::Object || Value->AsObject()->Values.Num() != 1) return Readable(Value, Layout);
			const auto& Entry = *Value->AsObject()->Values.CreateConstIterator();
			if (Entry.Key == TEXT("fields")) return Readable(Value, Layout);
			if (Entry.Key == TEXT("items") && Entry.Value->Type == EJson::Array)
			{
				TArray<TSharedPtr<FJsonValue>> Items;
				for (const auto& Item : Entry.Value->AsArray()) Items.Add(StructMember(Item, Layout));
				return MakeShared<FJsonValueArray>(MoveTemp(Items));
			}
			if (Entry.Key == TEXT("literal") || Entry.Key == TEXT("selected") || Entry.Key == TEXT("components") || Entry.Key == TEXT("path"))
				return Readable(Entry.Value, Layout);
			return Readable(Value, Layout);
		}

		TSharedPtr<FJsonValue> Readable(TSharedPtr<FJsonValue> Value, const FLayout& Layout, const FType* Type)
		{
			if (Type && Value->Type == EJson::Object)
			{
				const FString Wrapper = UeAgentAuthoringTypeDescriptors::NativeCodecValueWrapper(Type->Kind);
				if (!Wrapper.IsEmpty() && Value->AsObject()->Values.Num() == 1)
					if (const auto Inner = Value->AsObject()->TryGetField(Wrapper)) Value = Inner;
			}
			if (Value->Type == EJson::String)
			{
				const FString Raw = Value->AsString();
				if (const auto* At = Layout.LocalObjects.Find(Raw))
				{
					auto Reference = MakeShared<FJsonObject>();
					Reference->SetObjectField(TEXT("at"), *At);
					return MakeShared<FJsonValueObject>(Reference);
				}
				if (const auto* Key = Layout.GuidKeys.Find(Raw)) return MakeShared<FJsonValueString>(*Key);
			}
			else if (Value->Type == EJson::Array)
			{
				auto Items = Value->AsArray();
				for (auto& Item : Items) Item = Readable(Item, Layout, Type ? Type->ElementType.Get() : nullptr);
				return MakeShared<FJsonValueArray>(MoveTemp(Items));
			}
			else if (Value->Type == EJson::Object)
			{
				auto Out = MakeShared<FJsonObject>();
				const TSharedPtr<FJsonObject>* Fields;
				if (Value->AsObject()->Values.Num() == 1 && Value->AsObject()->TryGetObjectField(TEXT("fields"), Fields))
				{
					for (const auto& Field : (*Fields)->Values) Out->SetField(Field.Key, StructMember(Field.Value, Layout));
					return MakeShared<FJsonValueObject>(Out);
				}
				for (const auto& Field : Value->AsObject()->Values) Out->SetField(Field.Key, Readable(Field.Value, Layout));
				return MakeShared<FJsonValueObject>(Out);
			}
			return Value;
		}

		TSharedPtr<FJsonValue> PlacementState(const TSharedPtr<FJsonValue>& Value, const FLayout& Layout, const UObject* Parent)
		{
			const auto State = Readable(Value, Layout);
			const TSharedPtr<FJsonObject>* Attachment;
			if (State->Type == EJson::Object && State->AsObject()->TryGetObjectField(TEXT("attachment"), Attachment))
			{
				(*Attachment)->RemoveField(TEXT("parent_managed_id"));
				(*Attachment)->RemoveField(TEXT("parent_actor_guid"));
				(*Attachment)->RemoveField(TEXT("parent_component"));
				if (Parent) (*Attachment)->SetField(TEXT("parent"), Readable(MakeShared<FJsonValueString>(Parent->GetPathName()), Layout));
				else (*Attachment)->SetField(TEXT("parent"), MakeShared<FJsonValueNull>());
			}
			return State;
		}

		struct FNativeRead
		{
			const FLayout& Layout;
			bool bSceneEditing;
			TSharedRef<FJsonObject> Definitions = MakeShared<FJsonObject>();
			double Native = 0, Projection = 0;
			int32 Requests = 0, Fields = 0, Components = 0;

			bool Owner(TFunctionRef<bool(TArray<FReadRequest>&,Contract::FDiagnostic&)> Build,
				const TSharedRef<FJsonObject>& Document, FIssue& Issue, const UObject* Parent = nullptr)
			{
				const double Started = FPlatformTime::Seconds();
				FCaptureResult Capture;
				int32 Count = 0;
				if (!CaptureSnapshotOwned([&](FOwnedReadRequestConsumer Consume, Contract::FDiagnostic& Error)
					{
						TArray<FReadRequest> Group;
						if (!Build(Group,Error)) return false;
						for (auto& R : Group) if (!Consume(MoveTemp(R))) break;
						return true;
					}, Capture, ECaptureValueMode::AuthoringExportLiterals, nullptr, &Count)) return Fail(Issue, Capture.Diagnostic);
				const double Captured = FPlatformTime::Seconds();
				Native += Captured - Started;
				Requests += Count;
				auto Categories = MakeShared<FJsonObject>();
				for (const auto& Field : Capture.Snapshot.ReadAuthoringEntries())
				{
					if (!Field.bAuthoringVisible || !Field.bAvailable) continue;
					if (Field.SemanticId == ActorTargetSemanticId || Field.SemanticId == ComponentTargetSemanticId || Field.SemanticId == WorldTargetSemanticId) continue;
					TSharedPtr<FJsonValue> Value = Field.Value;
					Contract::FDiagnostic Error;
					if (Field.DirectAuthoringValue && !StateSemantic::CanonicalJson::TryToJsonValue(*Field.DirectAuthoringValue,Value,Error)) return Fail(Issue, Error);
					if (!Value)
					{ Issue = {TEXT("unobserved_field"), TEXT("A visible native field has no observed value.")}; return false; }
					if (Field.SemanticId == ActorStateSemanticId || Field.SemanticId == ComponentStateSemanticId || Field.SemanticId == WorldStateSemanticId)
					{
						Document->SetField(TEXT("state"), PlacementState(Value, Layout, Parent));
						continue;
					}
					const FString Name = Field.TargetIdentity.GetSelector(TEXT("property_path"));
					const FString CategoryName = Field.GetCategoryPath().IsEmpty() ? FString(TEXT("General")) : FString::Join(Field.GetCategoryPath(), TEXT("|"));
					const TSharedPtr<FJsonObject>* Existing = nullptr;
					auto Category = Categories->TryGetObjectField(CategoryName,Existing) ? (*Existing).ToSharedRef() : MakeShared<FJsonObject>();
					if (!Existing) Categories->SetObjectField(CategoryName, Category);
					if (Name.IsEmpty() || Category->HasField(Name))
					{ Issue = {TEXT("ambiguous_field"), TEXT("A captured native field does not have a unique category and name."), {CategoryName,Name}}; return false; }
					auto Row = MakeShared<FJsonObject>();
					const FType& Type = Field.GetType();
					Row->SetStringField(TEXT("kind"), Kind(Type));
					if (!Field.bEditable) Row->SetBoolField(TEXT("editable"), false);
					Row->SetField(TEXT("value"), Readable(Value, Layout, &Type));
					Category->SetObjectField(Name, Row);
					if (!Type.EnumPath.IsEmpty() && !Definitions->HasField(Type.EnumPath))
					{
						const auto* Enum = FindObject<UEnum>(nullptr,*Type.EnumPath);
						TArray<TSharedPtr<FJsonValue>> Choices;
						if (Enum) for (const auto& Choice : UeAgentAuthoringTypeDescriptors::ReadEnumCandidateNames(Enum,nullptr))
							Choices.Add(MakeShared<FJsonValueString>(Choice));
						if (!Choices.IsEmpty()) Definitions->SetArrayField(Type.EnumPath, MoveTemp(Choices));
					}
					++Fields;
				}
				if (!Categories->Values.IsEmpty()) Document->SetObjectField(TEXT("properties"), Categories);
				Projection += FPlatformTime::Seconds() - Captured;
				return true;
			}
		};

		bool ActorDocument(FNativeRead& Capture,const FMember& Member,const TSharedRef<FJsonObject>& Actor,FIssue& Issue)
		{
			Actor->SetStringField(TEXT("class"), Member.Actor->GetClass()->GetPathName());
			if (!Capture.Owner([&](auto& Group,auto& Cause){ return BuildActorExportReadRequests(*Member.Actor,Group,Cause,Capture.bSceneEditing); }, Actor,Issue,Member.Actor->GetAttachParentActor())) return false;
			auto Components = MakeShared<FJsonObject>();
			for (UActorComponent* Component : Member.Components)
			{
				auto Record = MakeShared<FJsonObject>();
				Record->SetStringField(TEXT("class"), Component->GetClass()->GetPathName());
				const auto* Scene = Cast<USceneComponent>(Component);
				if (!Capture.Owner([&](auto& Group,auto& Cause){ return BuildComponentExportReadRequests(*Component,Group,Cause,Capture.bSceneEditing); }, Record,Issue,Scene ? Scene->GetAttachParent() : nullptr)) return false;
				Components->SetObjectField(Component->GetName(),Record);
				if (!Capture.bSceneEditing)
					if (auto Geometry=ModelingGeometry::Solid::DescribeComponent(*Component)) Record->SetObjectField(TEXT("geometry"),Geometry);
				++Capture.Components;
			}
			// Keep an addressable collection for the first insertion on an empty owner.
			Actor->SetObjectField(TEXT("components"),Components);
			return true;
		}

		bool ObserveWorld(UWorld& World, IShardWriter& Writer, bool bSceneEditing, FIssue& Issue)
		{
			Contract::FDiagnostic Error;
			if (!UeAgentLevelAuthoring::RegisterAuthoring(Error)) return Fail(Issue,Error);
			const bool bDirty = World.GetOutermost()->IsDirty();
			FLevelPartitionReadScope Partition(World);
			FScopedPropertyReadCandidates PropertyCandidates;
			const double Started = FPlatformTime::Seconds();
			const auto Members = Layout(World);
			Writer.TrackPackage(World.GetOutermost()->GetName());
			for (const auto& Section : Members.Sections->Values) Writer.TrackPackage(Section.Value->AsObject()->GetStringField(TEXT("package")));
			const double Located = FPlatformTime::Seconds();
			FNativeRead Capture{Members,bSceneEditing};
			auto Root = MakeShared<FJsonObject>();
			Root->SetObjectField(TEXT("levels"), Members.Sections);
			if (!Capture.Owner([&](auto& Group,auto& Cause){ return BuildWorldExportReadRequests(World,Group,Cause); }, Root,Issue)) return false;
			if (!Writer.Put(TEXT("level.hjson"),Root,nullptr,Issue)) return false;
			TSharedRef<FJsonObject> Actors = MakeShared<FJsonObject>(), Bindings = MakeShared<FJsonObject>();
			FString File;
			auto Flush = [&]()
			{
				if (File.IsEmpty()) return true;
				auto Document = MakeShared<FJsonObject>();
				Document->SetObjectField(TEXT("actors"), Actors);
				if (!Writer.PutOwned(File, MoveTemp(Document), Bindings, Issue)) return false;
				Actors = MakeShared<FJsonObject>(); Bindings = MakeShared<FJsonObject>();
				return true;
			};
			for (const FString& EmptyFile : Members.EmptyFiles)
			{
				File = EmptyFile;
				if (!Flush()) return false;
			}
			File.Reset();
			for (const FMember& Member : Members.Actors)
			{
				if (Member.File != File) { if (!Flush()) return false; File = Member.File; }
				auto Actor = MakeShared<FJsonObject>();
				BindActor(*Bindings, Member);
				if (!ActorDocument(Capture,Member,Actor,Issue)) return false;
				Actors->SetObjectField(Member.Key,Actor);
			}
			if (!Flush() || (!Capture.Definitions->Values.IsEmpty() && !Writer.Put(TEXT("definitions.hjson"),Capture.Definitions,nullptr,Issue))) return false;
			if (World.GetOutermost()->IsDirty() != bDirty)
			{ Issue = {TEXT("level_capture_mutated_package_dirty_state"),TEXT("The native level's dirty state changed during observation.")}; return false; }
			UE_LOG(LogTemp,Display,TEXT("Asset edit level cold actors=%d components=%d fields=%d requests=%d level_packages=%d layout_s=%.6f native_s=%.6f projection_s=%.6f"),
				Members.Actors.Num(),Capture.Components,Capture.Fields,Capture.Requests,Members.Sections->Values.Num(),Located-Started,Capture.Native,Capture.Projection);
			return true;
		}

		TSharedPtr<FJsonValue> Child(const TSharedPtr<FJsonValue>& Parent, const FString& Name)
		{
			if (!Parent) return nullptr;
			if (Parent->Type == EJson::Object) return Parent->AsObject()->TryGetField(Name);
			int32 Index = INDEX_NONE;
			if (Parent->Type == EJson::Array && LexTryParseString(Index, *Name) && Parent->AsArray().IsValidIndex(Index))
				return Parent->AsArray()[Index];
			return nullptr;
		}

		struct FLevelClassName
		{
			FString Path, Native, Base, Display;
		};

		bool LevelClassRows(const FJsonObject& Request, const FJsonObject& Members, const FString& Text,
			FJsonObject& Result, FIssue& Issue, const UClass* ComponentOwner, TConstArrayView<FLevelClassName> Menu)
		{
			Contract::FDiagnostic Error;
			bool bTemplate = false;
			Request.TryGetBoolField(TEXT("template"), bTemplate);
			TArray<const FLevelClassName*> Matches;
			const UE::UAI::FAssetSearchText SearchText(Text);
			if (bTemplate && !SearchText.IsEmpty())
				for (const auto& ClassName : Menu)
					if (SearchText.Equals(ClassName.Base) || SearchText.Equals(ClassName.Native) ||
						SearchText.Equals(ClassName.Path) || SearchText.Equals(ClassName.Display))
						Matches.Add(&ClassName);
			if (Matches.IsEmpty())
				for (const auto& ClassName : Menu)
					if (SearchText.Matches(ClassName.Path) || SearchText.Matches(ClassName.Display))
						Matches.Add(&ClassName);
			Matches.Sort([](const FLevelClassName& A,const FLevelClassName& B){return A.Path<B.Path;});
			TArray<TSharedPtr<FJsonValue>> Items;
			int32 Page = 1;
			if (Request.HasField(TEXT("page")) && (!Request.TryGetNumberField(TEXT("page"), Page) || Page <= 0))
			{ Issue = {TEXT("invalid_page"), TEXT("Select a positive result page.")}; return false; }
			bool bCollect = false;
			Request.TryGetBoolField(TEXT("_collect"), bCollect);
			Result.SetBoolField(TEXT("_paged"), !bCollect);
			int64 Eligible = 0;
			TSet<FTopLevelAssetPath> SettingsClasses;
			bool bHaveSettingsClasses = false;
			for (const FLevelClassName* ClassName : Matches)
			{
				const FString& Path=ClassName->Path;
				if (const UClass* Class = FindObject<UClass>(nullptr, *Path))
				{
					if (Class->HasAnyClassFlags(CLASS_NewerVersionExists) || Class->GetOutermost() == GetTransientPackage()) continue;
					if (ComponentOwner)
					{
						if (Class->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated)
							|| !ComponentOwner->IsChildOf(Class->ClassWithin)
							|| !EvaluateComponentClassAuthorability(*Class).bAuthorable) continue;
					}
					else if (!AssetSelectionUtils::IsClassPlaceable(Class) || !EvaluateActorClassAuthorability(*Class).bAuthorable) continue;
				}
				else
				{
					// Matches came from the requested ancestry index. Keep paging and
					// template discovery independent of loading the skipped classes.
					const FTopLevelAssetPath ClassPath(Path);
					if (!ComponentOwner && !bHaveSettingsClasses)
					{
						if (!ContentDiscovery::TryCollectDerivedClassPaths(*AWorldSettings::StaticClass(), SettingsClasses, Error))
							return Fail(Issue, Error);
						bHaveSettingsClasses = true;
					}
					if (SettingsClasses.Contains(ClassPath) || ClassPath.GetPackageName() == GetTransientPackage()->GetFName()
						|| !ContentDiscovery::ReadClassMetadata(ClassPath).MatchesFlags(
							(ComponentOwner ? CLASS_None : CLASS_NotPlaceable) | CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists | CLASS_Transient)) continue;
				}
				if (Eligible++ < (int64(Page)-1)*32) continue;
				if (!bCollect && Items.Num() == 32) { Result.SetNumberField(TEXT("next_page"), Page+1); break; }
				auto Row = MakeShared<FJsonObject>();
				Row->SetStringField(TEXT("_kind"), ComponentOwner ? TEXT("component") : TEXT("actor"));
				Row->SetStringField(TEXT("name"), Path);
				if (!SearchText.IsEmpty())
				{
					FString Title=ClassName->Display;
					SearchText.PreferTitle(Title,ClassName->Base);
					SearchText.PreferTitle(Title,ClassName->Native);
					SearchText.PreferTitle(Title,Path);
					if (Title!=Path || bTemplate) Row->SetStringField(TEXT("matched_name"),Title);
				}
				Items.Add(MakeShared<FJsonValueObject>(Row));
			}
			const TSharedPtr<FJsonObject>* At = nullptr;
			if (bTemplate && Eligible == 1 && Items.Num() == 1 && Request.TryGetObjectField(TEXT("at"), At))
			{
				const auto& Row = Items[0]->AsObject();
				const FString Path = Row->GetStringField(TEXT("name"));
				FString Base = FPackageName::ObjectPathToObjectName(Path);
				Base.RemoveFromEnd(TEXT("_C"), ESearchCase::CaseSensitive);
				const auto Key = AvailableKey(Base, TEXT("#"), [&](const FString& Name){ return Members.HasField(Name); });
				auto Declaration = MakeShared<FJsonObject>();
				Declaration->SetStringField(TEXT("class"), Path);
				Row->RemoveField(TEXT("name"));
				SetCandidateEntry(*Row, *At, Key, Declaration);
			}
			else AssetEdit::DisambiguateCandidateTitles(Items);
			Result.SetArrayField(TEXT("items"), MoveTemp(Items));
			return true;
		}

		// A class-backed declaration spawns directly. Share the ancestry index and UE
		// spellings within this request, without loading the asset placement factory menu.
		bool LevelClassEntries(const FJsonObject& Request, const FJsonObject& Members, const FString& Text,
			TSharedPtr<FJsonObject>& Result, FIssue& Issue, const UClass* ComponentOwner = nullptr)
		{
			TSet<FTopLevelAssetPath> Paths;
			Contract::FDiagnostic Error;
			UClass* BaseClass = ComponentOwner ? UActorComponent::StaticClass() : AActor::StaticClass();
			if (!UE::UAI::ContentDiscovery::TryCollectDerivedClassPaths(*BaseClass, Paths, Error))
				return Fail(Issue, Error);
			TArray<FLevelClassName> Menu;
			Menu.Reserve(Paths.Num());
			for (const auto& Path : Paths)
			{
				auto& Item=Menu.AddDefaulted_GetRef();
				Item.Path=Path.ToString();
				Item.Native=Path.GetAssetName().ToString();
				Item.Base=Item.Native;
				Item.Base.RemoveFromEnd(TEXT("_C"),ESearchCase::CaseSensitive);
				Item.Display=FName::NameToDisplayString(Item.Base,false);
			}
			if (!Request.HasField(TEXT("_candidate_names")))
				return LevelClassRows(Request,Members,Text,*Result,Issue,ComponentOwner,Menu);
			Result=ResolveCandidateNames(Request,[&](const FJsonObject& Single)->TSharedPtr<FJsonObject>
			{
				auto Row=MakeShared<FJsonObject>();
				if (!LevelClassRows(Single,Members,Single.GetStringField(TEXT("text")),*Row,Issue,ComponentOwner,Menu)) return nullptr;
				return Row;
			});
			return Result.IsValid();
		}

		bool PlacementRule(const TArray<FString>& Key, int32 Depth, TSharedPtr<FJsonValue> State,
			bool bExample, TSharedPtr<FJsonObject>& Result, FIssue& Issue)
		{
			for (int32 I = Depth + 1; I < Key.Num(); ++I) State = Child(State, Key[I]);
			if (!State)
			{
				Issue = {TEXT("location_not_found"), TEXT("Select a field from the placement state of this owner."), Key};
				return false;
			}
			auto Rule = MakeShared<FJsonObject>();
			Rule->SetField(bExample ? TEXT("example") : TEXT("value"), State);
			if (Key.Num() == Depth + 1 || Key.Contains(TEXT("transform")) || Key.Last() == TEXT("attachment"))
			{
				Rule->SetStringField(TEXT("space"), Depth == 2 ? TEXT("world") : TEXT("parent_relative"));
				Rule->SetStringField(TEXT("components"), TEXT("translation XYZ cm, rotation pitch/yaw/roll degrees, scale XYZ"));
			}
			Result = MakeShared<FJsonObject>();
			Result->SetObjectField(TEXT("rule"), Rule);
			return true;
		}

		bool QueryDocument(const FString& Root, const FString& File, const FJsonObject& Request, const TArray<FString>& Key,
			const FJsonObject& Document, TSharedPtr<FJsonObject>& Result, FIssue& Issue, const int32 Start = 0, const UObject* NativeOwner = nullptr)
		{
			FString Want = TEXT("existing"), Text;
			Request.TryGetStringField(TEXT("want"), Want);
			Request.TryGetStringField(TEXT("text"), Text);
			if (Want == TEXT("rules") && (Start == 2 || Start == 4) && Key.IsValidIndex(Start)
				&& Key[Start] == TEXT("state") && Key[0] == TEXT("actors"))
				return PlacementRule(Key, Start, Document.TryGetField(TEXT("state")), false, Result, Issue);
			TSharedPtr<FJsonValue> Item;
			const FJsonObject* Owner = &Document;
			const FJsonObject* Row = nullptr;
			FString Name;
			for (int32 I = Start; I < Key.Num(); ++I)
			{
				if (I == 2 && Key.Num() == 3 && Key[0] == TEXT("actors") && Key[2] == TEXT("components")
					&& Want == TEXT("addable"))
				{
					const FJsonObject* Actor = Start == I ? &Document :
						(Item && Item->Type == EJson::Object ? Item->AsObject().Get() : nullptr);
					FString ClassPath;
					const UClass* OwnerClass = Actor && Actor->TryGetStringField(TEXT("class"),ClassPath)
						? StaticLoadClass(AActor::StaticClass(),nullptr,*ClassPath) : nullptr;
					if (!OwnerClass)
					{ Issue = {TEXT("missing_class"), TEXT("Choose the owning actor class first."), Key}; return false; }
					const TSharedPtr<FJsonObject>* Components = nullptr;
					Actor->TryGetObjectField(TEXT("components"), Components);
					const FJsonObject Empty;
					Result = MakeShared<FJsonObject>();
					return LevelClassEntries(Request, Components ? **Components : Empty, Text, Result, Issue, OwnerClass);
				}
				if (Key[I] == TEXT("properties") && I + 2 < Key.Num())
				{
					if (Item && Item->Type == EJson::Object) Owner = Item->AsObject().Get();
					Name = Key[I+2];
				}
				Item = I == Start ? Document.TryGetField(Key[I]) : Child(Item, Key[I]);
				if (!Item) { Issue = {TEXT("location_not_found"), TEXT("The selected entry is absent at this location."), Key}; return false; }
				if (Item->Type == EJson::Object && Item->AsObject()->HasField(TEXT("kind")) && Item->AsObject()->HasField(TEXT("value")))
					Row = Item->AsObject().Get();
			}
			Result = MakeShared<FJsonObject>();
			if (Want == TEXT("addable") && Key.Num() == 1 && Key[0] == TEXT("actors")
				&& Item && Item->Type == EJson::Object)
				return LevelClassEntries(Request, *Item->AsObject(), Text, Result, Issue);
			if (Want == TEXT("rules"))
			{
				FString ClassPath;
				Owner->TryGetStringField(TEXT("class"), ClassPath);
				UClass* Class = ClassPath.IsEmpty() && File == TEXT("level.hjson") ? AWorldSettings::StaticClass()
					: FindObject<UClass>(nullptr, *ClassPath);
				if (!Class && !ClassPath.IsEmpty()) Class = LoadObject<UClass>(nullptr, *ClassPath);
				const FProperty* Property = Class && !Name.IsEmpty() ? FindFProperty<FProperty>(Class, FName(*Name)) : nullptr;
				if (!Row || !Property)
				{ Issue = {TEXT("field_not_found"), TEXT("Select a reflected level field to inspect its declaration."), Key}; return false; }
				bool bEditable = true;
				Row->TryGetBoolField(TEXT("editable"), bEditable);
				const TSharedPtr<FJsonObject>* Groups = nullptr;
				Owner->TryGetObjectField(TEXT("properties"), Groups);
				Result->SetObjectField(TEXT("rule"), ReflectedFieldRule(*Property, *Row, bEditable,
					{Class, Groups ? Groups->Get() : nullptr, NativeOwner, &Request, &Key, !NativeOwner}));
				return true;
			}
			TArray<TSharedPtr<FJsonValue>> Items;
			if (Want == TEXT("relations"))
			{
				const auto Add = [&](auto&& Self, const TSharedPtr<FJsonValue>& V, const FString& Via) -> void
				{
					if (!V) return;
					if (V->Type == EJson::Array) { for (const auto& E : V->AsArray()) Self(Self, E, Via); return; }
					auto Address = MakeShared<FJsonObject>();
					if (V->Type == EJson::Object)
					{
						const TSharedPtr<FJsonObject>* Local = nullptr;
						if (!V->AsObject()->TryGetObjectField(TEXT("at"), Local))
						{
							for (const auto& P : V->AsObject()->Values)
							{
								// A component's native attachment belongs to the component, not its containing actor.
								if (P.Key==TEXT("components") && Key.Num()==2 && Key[0]==TEXT("actors")) continue;
								Self(Self, P.Value, P.Key == TEXT("parent") ? FString(TEXT("parent")) : Via);
							}
							return;
						}
						Address = MakeShared<FJsonObject>(**Local);
						Address->SetStringField(TEXT("root"), Root);
					}
					else if (V->Type == EJson::String && (FPackageName::IsValidObjectPath(V->AsString()) ||
						(!Key.IsEmpty() && (Key.Last()==TEXT("level") || Key.Last()==TEXT("package")) && FPackageName::IsValidLongPackageName(V->AsString()))))
						Address->SetStringField(TEXT("root"), V->AsString());
					else return;
					auto Relation = MakeShared<FJsonObject>();
					Relation->SetObjectField(TEXT("at"), Address);
					Relation->SetStringField(TEXT("via"), Via);
					Items.Add(MakeShared<FJsonValueObject>(Relation));
				};
				if (!Item && Start>0) Item=MakeShared<FJsonValueObject>(MakeShared<FJsonObject>(Document));
				if (!Item) { Issue = {TEXT("location_required"), TEXT("Select a field or attachment to inspect its references."), Key}; return false; }
				// A field's type is declaration metadata, never a referenced asset in its value.
				Add(Add, Row && Item->Type == EJson::Object && Item->AsObject().Get() == Row ? Row->TryGetField(TEXT("value")) : Item,
					!Key.IsEmpty() && Key.Last() == TEXT("parent") ? FString(TEXT("parent")) : FString(TEXT("uses")));
			}
			else if (Want == TEXT("existing"))
			{
				const FJsonObject* Container = !Item ? &Document : Item->Type == EJson::Object ? Item->AsObject().Get() : nullptr;
				TArray<FString> Names;
				if (Container) UaiJson::GetKeys(Container->Values, Names);
				Names.Sort();
				const bool bArray=Item && Item->Type==EJson::Array;
				const bool bLeaf=Item && !Container && !bArray;
				if (bArray) for (int32 I=0;I<Item->AsArray().Num();++I) Names.Add(FString::FromInt(I));
				if (bLeaf && !Key.IsEmpty()) Names.Add(Key.Last());
				int32 Page = 1;
				bool bCollect=false; Request.TryGetBoolField(TEXT("_collect"),bCollect); Result->SetBoolField(TEXT("_paged"),!bCollect);
				if (Request.HasField(TEXT("page")) && (!Request.TryGetNumberField(TEXT("page"), Page) || Page <= 0))
				{ Issue = {TEXT("invalid_page"), TEXT("Select a positive result page."), Key}; return false; }
				int64 Match = 0;
				const UE::UAI::FAssetSearchText SearchText(Text);
				for (const auto& ChildName : Names)
				{
					if (!SearchText.Matches(ChildName) || Match++ < (int64(Page)-1)*32) continue;
					if (!bCollect && Items.Num() == 32) { Result->SetNumberField(TEXT("next_page"), Page+1); break; }
					auto Address = MakeShared<FJsonObject>();
					Address->SetStringField(TEXT("root"), Root);
					Address->SetStringField(TEXT("file"), File);
					TArray<TSharedPtr<FJsonValue>> Path;
					const TSharedPtr<FJsonObject>* SourceAt=nullptr;
					const TArray<TSharedPtr<FJsonValue>>* SourcePath=nullptr;
					if (Request.TryGetObjectField(TEXT("at"),SourceAt) && (*SourceAt)->TryGetArrayField(TEXT("key"),SourcePath)) Path=*SourcePath;
					else for (const auto& Part : Key) Path.Add(MakeShared<FJsonValueString>(Part));
					if (bArray) Path.Add(MakeShared<FJsonValueNumber>(FCString::Atoi(*ChildName)));
					else if (!bLeaf) Path.Add(MakeShared<FJsonValueString>(ChildName));
					Address->SetArrayField(TEXT("key"), MoveTemp(Path));
					auto Entry = MakeShared<FJsonObject>();
					Entry->SetStringField(TEXT("_kind"),Key.IsEmpty()?TEXT("section"):Key.Last()==TEXT("actors")?TEXT("actor"):
						Key.Last()==TEXT("components")?TEXT("component"):Key.Last()==TEXT("properties")?TEXT("category"):TEXT("field"));
					if (Key.Num()>=2 && Key[Key.Num()-2]==TEXT("properties")) Entry->SetStringField(TEXT("_category"),Key.Last());
					Entry->SetObjectField(TEXT("at"), Address);
					Items.Add(MakeShared<FJsonValueObject>(Entry));
				}
			}
			else { Issue = {TEXT("unsupported_query"), TEXT("This level location does not supply that query."), Key}; return false; }
			Result->SetArrayField(TEXT("items"), MoveTemp(Items));
			return true;
		}

		bool WithWorld(const FTarget& Target, TFunctionRef<bool(UWorld&)> Work, FIssue& Issue)
		{
			TGuardValue<bool> Quiet(bReadingLevel,true);
			HjsonWorkspace::FWorkspaceError Error;
			const bool bOk=ReadEditorWorld(Target.Package,FPackageName::GetLongPackageAssetName(Target.Package),Work,Error,false);
			return Error.HasErrors() ? Fail(Issue,Error.GetDiagnostic()) : bOk;
		}
		bool EditError(FIssue& Issue,const FDocumentEdit& Edit,const TCHAR* Code,const TCHAR* Message)
		{
			Issue={Code,Message,Edit.Key}; Issue.File=Edit.File; return false;
		}
		bool SceneProperty(const FString& Name,bool bComponent,const UClass* Class,const TArray<FString>& Key,FIssue& Issue)
		{
			if (IsSceneEditingProperty(Name,bComponent,Class)) return true;
			Issue={TEXT("level_scene_editing_property_unsupported"),TEXT("Open the full Level draft to edit this property."),Key};
			return false;
		}
		bool SceneState(const FString& Name,const TArray<FString>& Key,FIssue& Issue)
		{
			if (Name!=TEXT("pcg") && Name!=TEXT("geometry")) return true;
			Issue={TEXT("level_scene_editing_state_unsupported"),TEXT("Open the full Level draft to edit this component state."),Key};
			return false;
		}
		void DescribeActorDefaults(AActor& Actor, FJsonObject& Rule)
		{
			// Report names without expanding components or populating the editable draft.
			TArray<UObject*> Defaults;
			Actor.GetDefaultSubobjects(Defaults);
			auto Components = MakeShared<FJsonObject>();
			for (auto* Object : Defaults)
			{
				auto* C = Cast<UActorComponent>(Object);
				if (!C || C->HasAnyFlags(RF_Transient) || C->IsEditorOnly()
					|| !EvaluateComponentClassAuthorability(*C->GetClass()).bAuthorable) continue;
				Components->SetStringField(C->GetName(), C->GetClass()->GetPathName());
				if (C == Actor.GetRootComponent()) Rule.SetStringField(TEXT("root_component"), C->GetName());
			}
			Rule.SetObjectField(TEXT("default_components"), Components);
		}

		TSharedPtr<FJsonObject> WithActorDefaultClass(const FJsonObject& Actor, const FString& Name,
			const TSharedPtr<FJsonObject>& Component)
		{
			// Resolve only a selected component. Listing placeable classes must stay load-free.
			FString Path;
			if (Component && !Component->HasField(TEXT("class")) && !Component->HasField(TEXT("$delete"))
				&& Actor.TryGetStringField(TEXT("class"), Path))
			{
				if (const auto* Default = FindActorDefaultComponent(Path, Name))
				{
					auto Resolved = MakeShared<FJsonObject>(*Component);
					Resolved->SetStringField(TEXT("class"), Default->GetClass()->GetPathName());
					return Resolved;
				}
			}
			return Component;
		}

		bool CheckSceneOwner(const FJsonObject& Owner,bool bComponent,const TArray<FString>& Prefix,FIssue& Issue,
			const TArray<FString>* Selection=nullptr)
		{
			auto InSelection=[&](const TArray<FString>& Path)
			{
				if (Selection)
					for (int32 I=0;I<FMath::Min(Path.Num(),Selection->Num());++I)
						if (Path[I]!=(*Selection)[I]) return false;
				return true;
			};
			const TSharedPtr<FJsonObject>* State=nullptr;
			if (bComponent && Owner.TryGetObjectField(TEXT("state"),State) && (*State)->HasField(TEXT("pcg")))
			{
				auto Key=Prefix; Key.Append({TEXT("state"),TEXT("pcg")});
				if (InSelection(Key)) return SceneState(TEXT("pcg"),Key,Issue);
			}
			if (bComponent && Owner.HasField(TEXT("geometry")))
			{
				auto Key=Prefix; Key.Add(TEXT("geometry"));
				if (InSelection(Key)) return SceneState(TEXT("geometry"),Key,Issue);
			}
			const TSharedPtr<FJsonObject>* Properties=nullptr;
			if (!Owner.TryGetObjectField(TEXT("properties"),Properties)) return true;
			FString ClassPath;
			Owner.TryGetStringField(TEXT("class"),ClassPath);
			const UClass* Class=nullptr;
			for (const auto& Group : (*Properties)->Values)
				if (Group.Value->Type==EJson::Object)
					for (const auto& P : Group.Value->AsObject()->Values)
					{
						const FString& PFieldName = UaiJson::Name(P.Key);
						if (RequiresSceneEditingClassCheck(PFieldName,bComponent) && !Class && !ClassPath.IsEmpty())
							Class=LoadObject<UClass>(nullptr,*ClassPath);
						if (IsSceneEditingProperty(PFieldName,bComponent,Class)) continue;
						auto Key=Prefix; Key.Append({TEXT("properties"),UaiJson::Name(Group.Key),PFieldName});
						if (InSelection(Key)) return SceneProperty(PFieldName,bComponent,Class,Key,Issue);
					}
			return true;
		}
		bool CheckSceneEdit(const FDocumentEdit& Edit,int32 Offset,const UClass* Class,FIssue& Issue)
		{
			if (!Edit.Key.IsValidIndex(Offset)) return true;
			const auto& Key=Edit.Key;
			const bool bComponent=Offset==4;
			if (bComponent && (Key[Offset]==TEXT("geometry") ||
				(Key[Offset]==TEXT("state") && Key.IsValidIndex(Offset+1) && Key[Offset+1]==TEXT("pcg"))))
				return SceneState(Key[Offset]==TEXT("geometry") ? Key[Offset] : Key[Offset+1],Key,Issue);
			if (Key[Offset]!=TEXT("properties")) return true;
			if (Key.IsValidIndex(Offset+2)) return SceneProperty(Key[Offset+2],bComponent,Class,Key,Issue);
			// A newly hand-written category can enter the document diff as one object.
			auto CheckCategory=[&](const TSharedPtr<FJsonValue>& Value,TArray<FString> Prefix)
			{
				if (!Value || Value->Type!=EJson::Object) return true;
				for (const auto& Field : Value->AsObject()->Values)
				{
					const FString& FieldName = UaiJson::Name(Field.Key);
					Prefix.Add(FieldName);
					if (!SceneProperty(FieldName,bComponent,Class,Prefix,Issue)) return false;
					Prefix.Pop(EAllowShrinking::No);
				}
				return true;
			};
			if (Key.IsValidIndex(Offset+1)) return CheckCategory(Edit.Desired,Key);
			if (Edit.Desired && Edit.Desired->Type==EJson::Object)
				for (const auto& Category : Edit.Desired->AsObject()->Values)
				{
					auto Path=Key; Path.Add(UaiJson::Name(Category.Key));
					if (!CheckCategory(Category.Value,MoveTemp(Path))) return false;
				}
			return true;
		}
		TSharedPtr<FJsonObject> BoundFiles(const FTarget& Target,const TArray<FDocumentEdit>& Edits)
		{
			auto Bound=Target.Bindings ? MakeShared<FJsonObject>(*Target.Bindings) : MakeShared<FJsonObject>();
			for (const auto& E : Edits) if (E.Bindings) Bound->SetObjectField(E.File,E.Bindings);
			return Bound;
		}
		const FMember* BoundActor(const FLayout& Members,const FDocumentEdit& Edit)
		{
			if (Edit.Key.Num()<2 || Edit.Key[0]!=TEXT("actors")) return nullptr;
			return Members.FindMember(Edit.File, Edit.Key[1]);
		}
		bool ObserveNativeEdits(UWorld& World,const FTarget& Target,TArray<FDocumentEdit>& Edits,bool bAffected,FIssue& Issue)
		{
			Contract::FDiagnostic Cause;
			if (!RegisterAuthoring(Cause)) return Fail(Issue,Cause);
			FLevelPartitionReadScope Partition(World);
			FScopedPropertyReadCandidates Candidates;
			const auto Bound=BoundFiles(Target,Edits);
			const auto Members=Layout(World,Bound.Get());
			FNativeRead Reader{Members,Target.ProfileId==SceneEditingProfileId};
			TSet<FString> Observed;
			TArray<FDocumentEdit> Effects;
			bool bLayoutChanged=false;
			TMap<FString,TSharedPtr<FJsonObject>> UpdatedBindings;
			auto GetBindings=[&](const FString& File){
				auto& Ids=UpdatedBindings.FindOrAdd(File);
				if (!Ids)
				{
					const TSharedPtr<FJsonObject>* Previous=nullptr;
					Ids=Bound->TryGetObjectField(File,Previous) ? MakeShared<FJsonObject>(**Previous) : MakeShared<FJsonObject>();
				}
				return Ids;
			};
			for (auto& Edit : Edits)
			{
				const bool bWorld=Edit.File==TEXT("level.hjson");
				if (bAffected && bWorld && Edit.Key.Num()==1 && Edit.Key[0]==TEXT("levels"))
				{
					bLayoutChanged=true;
					continue;
				}
				const FMember* Actor=bWorld ? nullptr : BoundActor(Members,Edit);
				if (!bWorld && !Actor)
				{
					if (!bAffected && Edit.Key.Num()==2 && Edit.Key[0]==TEXT("actors") && !Edit.Opened && Edit.Desired && Edit.Desired->Type==EJson::Object)
					{
						if (!Edit.Bindings) Edit.Bindings=MakeShared<FJsonObject>();
						if (Edit.Bindings->HasField(Edit.Key[1])) return EditError(Issue,Edit,TEXT("member_replaced"),TEXT("An existing actor's binding cannot be reused for creation."));
						const FString Identity=Target.Package / Edit.File / Edit.Key[1] + TEXT("|") + LexToString(Target.SourcePackages.FindRef(Target.Package));
						Edit.Bindings->SetStringField(Edit.Key[1],FGuid::NewDeterministicGuid(Identity).ToString(EGuidFormats::Digits));
						Edit.Current.Reset(); continue;
					}
					if (bAffected && Edit.Key.Num()>=2) {
						auto Ids=GetBindings(Edit.File); Ids->RemoveField(Edit.Key[1]);
						Effects.Add({Edit.File,{TEXT("actors"),Edit.Key[1]},nullptr,nullptr,nullptr,Ids}); bLayoutChanged=true; continue;
					}
					return EditError(Issue,Edit,TEXT("member_replaced"),TEXT("The bound actor is absent. Select the current actor before applying this change."));
				}
				if (Actor && Edit.Bindings)
				{
					const FString Stored=ActorId(Edit.Bindings->TryGetField(Edit.Key[1]));
					if ((Stored.IsEmpty() && !bAffected) || (!Stored.IsEmpty() && Stored!=Actor->Actor->GetActorGuid().ToString(EGuidFormats::Digits)))
						return EditError(Issue,Edit,TEXT("member_replaced"),TEXT("The actor at this address has a different native identity."));
				}
				const bool bComponent=Actor && Edit.Key.Num()>=4 && Edit.Key[2]==TEXT("components");
				if (!bAffected && bComponent && Edit.Opened && Edit.Bindings)
				{
					const auto Previous=InstanceIds(Edit.Bindings->TryGetField(Edit.Key[1]));
					FString Expected;
					if (Previous) Previous->TryGetStringField(Edit.Key[3],Expected);
					auto* const* Component=Actor->Components.FindByPredicate([&](auto* C){return C->GetName()==Edit.Key[3];});
					if (Component)
					{
						const FUniqueObjectGuid Existing(*Component);
						if (!Existing.IsValid() && Expected.IsEmpty() && (*Component)->CreationMethod==EComponentCreationMethod::Instance &&
							Target.ChangedSourcePackages.Contains(Actor->Actor->GetLevel()->GetOutermost()->GetName()))
							return EditError(Issue,Edit,TEXT("member_lifetime_unverified"),TEXT("The owning package changed and this instance has no durable native identity. Re-select its current component before writing."));
						if ((Existing.IsValid() ? Existing.ToString() : FString())!=Expected)
							return EditError(Issue,Edit,TEXT("member_replaced"),TEXT("The component at this address has a different native identity."));
					}
				}
				auto Document=MakeShared<FJsonObject>();
				int32 Offset=bWorld ? 0 : bComponent ? 4 : 2;
				if (Reader.bSceneEditing && !bAffected && Actor)
				{
					const UClass* Class=Actor->Actor->GetClass();
					if (bComponent)
					{
						auto* const* C=Actor->Components.FindByPredicate([&](auto* Candidate){return Candidate->GetName()==Edit.Key[3];});
						Class=C ? (*C)->GetClass() : nullptr;
					}
					if (!CheckSceneEdit(Edit,Offset,Class,Issue)) {Issue.File=Edit.File; return false;}
				}
				if (!bAffected && bComponent && Edit.Key.Num()==Offset+2 && Edit.Key[Offset]==TEXT("geometry") && Edit.Key.Last()==TEXT("recipe"))
				{
					auto* const* C=Actor->Components.FindByPredicate([&](auto* Candidate){return Candidate->GetName()==Edit.Key[3];});
					auto Geometry=C ? ModelingGeometry::Solid::DescribeComponent(**C) : nullptr;
					if (!Geometry || !(Edit.Current=Geometry->TryGetField(TEXT("recipe"))))
						return EditError(Issue,Edit,TEXT("recipe_unavailable"),TEXT("This component no longer has an editable solid recipe."));
					continue;
				}
				if (!bAffected && Actor && Edit.Key.Num()==Offset)
				{
					auto Complete=MakeShared<FJsonObject>();
					if (!ActorDocument(Reader,*Actor,Complete,Issue)) return false;
					Edit.Current=bComponent ? Child(Complete->TryGetField(TEXT("components")),Edit.Key[3]) : MakeShared<FJsonValueObject>(Complete);
					continue;
				}
				if (bAffected && Actor)
				{
					const FString Identity=Actor->Actor->GetPathName();
					if (Observed.Contains(Identity)) continue;
					Observed.Add(Identity);
					if (!ActorDocument(Reader,*Actor,Document,Issue)) return false;
					auto Ids=GetBindings(Edit.File);
					bLayoutChanged|=!Ids->HasField(Actor->Key);
					const auto Before=InstanceIds(Ids->TryGetField(Actor->Key));
					BindActor(*Ids,*Actor);
					const auto After=InstanceIds(Ids->TryGetField(Actor->Key));
					Effects.Add({Edit.File,{TEXT("actors"),Actor->Key},nullptr,nullptr,MakeShared<FJsonValueObject>(Document),Ids});
					for (const auto* C : Actor->Components)
					{
						FString OldId,NewId;
						if (Before) Before->TryGetStringField(C->GetName(),OldId);
						if (After) After->TryGetStringField(C->GetName(),NewId);
						if (OldId.IsEmpty() && NewId.IsEmpty() && C->CreationMethod==EComponentCreationMethod::Instance &&
							Target.ChangedSourcePackages.Contains(Actor->Actor->GetLevel()->GetOutermost()->GetName()))
						{
							const auto Base=Child(Child(Edit.Opened,TEXT("components")),C->GetName());
							const auto Local=Child(Child(Edit.Desired,TEXT("components")),C->GetName());
							if (Base && Local && !FJsonValue::CompareEqual(*Base,*Local))
								return EditError(Issue,Edit,TEXT("member_lifetime_unverified"),TEXT("The pending change belongs to an instance whose lifetime cannot be confirmed after the package changed."));
						}
						if (OldId!=NewId) Effects.Last().Replaced.Add({TEXT("actors"),Actor->Key,TEXT("components"),C->GetName()});
					}
					continue;
				}
				if (!Edit.Key.IsValidIndex(Offset)) return EditError(Issue,Edit,TEXT("member_operation_required"),TEXT("Select a member field or an explicit member operation."));
				const bool bState=Edit.Key[Offset]==TEXT("state");
				const bool bProperty=Edit.Key[Offset]==TEXT("properties") && Edit.Key.Num()==Offset+4 && Edit.Key.Last()==TEXT("value");
				if (!bState && !bProperty) return EditError(Issue,Edit,TEXT("immutable_field"),TEXT("The selected location is derived from the native object."));
				TSet<FString> Names;
				if (bProperty) Names.Add(Edit.Key[Offset+2]);
				auto Select=[&](TArray<FReadRequest>& Group) {
					Group.RemoveAll([&](const FReadRequest& R){
						if (bProperty) return R.PropertyPath!=Edit.Key[Offset+2];
						return R.SemanticId!=ActorStateSemanticId && R.SemanticId!=ComponentStateSemanticId && R.SemanticId!=WorldStateSemanticId;
					});
				};
				if (bWorld)
				{
					if (!Reader.Owner([&](auto& G,auto& C){ if (!BuildWorldExportReadRequests(World,G,C,&Names,bState)) return false; Select(G); return true; },Document,Issue)) return false;
				}
				else if (bComponent)
				{
					auto* const* Found=Actor->Components.FindByPredicate([&](auto* C){ return C->GetName()==Edit.Key[3]; });
					if (!Found) return EditError(Issue,Edit,TEXT("member_replaced"),TEXT("The native component no longer exists on its bound actor."));
					auto* Scene=Cast<USceneComponent>(*Found);
					if (!Reader.Owner([&](auto& G,auto& C){ if (!BuildComponentExportReadRequests(**Found,G,C,Reader.bSceneEditing,bProperty,&Names)) return false; Select(G); return true; },
						Document,Issue,Scene ? Scene->GetAttachParent() : nullptr)) return false;
				}
				else if (!Reader.Owner([&](auto& G,auto& C){ if (!BuildActorExportScopedReadRequests(*Actor->Actor,G,C,Reader.bSceneEditing,bState,bProperty,&Names)) return false; Select(G); return true; },
					Document,Issue,Actor->Actor->GetAttachParentActor())) return false;
				TSharedPtr<FJsonValue> V=MakeShared<FJsonValueObject>(Document);
				for (int32 I=Offset; I<Edit.Key.Num(); ++I) V=Child(V,Edit.Key[I]);
				if (!V) return EditError(Issue,Edit,TEXT("field_unavailable"),TEXT("The native field is unavailable on the selected owner."));
				Edit.Current=V;
				if (bAffected)
				{
					Effects.Add(Edit);
					if (bWorld && Edit.Key.Num()==2 && Edit.Key[1]==TEXT("streaming_levels"))
					{
						bLayoutChanged=true;
						TSet<FString> Before,After;
						if (Edit.Opened && Edit.Opened->Type==EJson::Object) for (const auto& P : Edit.Opened->AsObject()->Values) Before.Add(UaiJson::Name(P.Key));
						else for (const auto& P : Target.SourcePackages) if (P.Key!=Target.Package) Before.Add(P.Key);
						for (const auto& P : V->AsObject()->Values) After.Add(UaiJson::Name(P.Key));
					if (Target.Bindings && !Before.Difference(After).IsEmpty())
					{
						TSet<FGuid> CurrentMembers;
						for (const auto& Member : Members.Actors) CurrentMembers.Add(Member.Actor->GetActorGuid());
						for (const auto& F : Target.Bindings->Values)
						{
							const FString& FFieldName = UaiJson::Name(F.Key);
							if (F.Value->Type!=EJson::Object) continue;
							for (const auto& A : F.Value->AsObject()->Values)
							{
								FGuid Id;
								if (!FGuid::Parse(ActorId(A.Value),Id) || CurrentMembers.Contains(Id)) continue;
								auto Ids=GetBindings(FFieldName); Ids->RemoveField(A.Key);
								Effects.Add({FFieldName,{TEXT("actors"),UaiJson::Name(A.Key)},nullptr,nullptr,nullptr,Ids});
							}
						}
					}
						for (const auto& M : Members.Actors)
						{
							const FString Package=M.Actor->GetLevel()->GetOutermost()->GetName();
							if (!After.Contains(Package) || Before.Contains(Package) || Observed.Contains(M.Actor->GetPathName())) continue;
							Observed.Add(M.Actor->GetPathName());
							auto Current=MakeShared<FJsonObject>();
							if (!ActorDocument(Reader,M,Current,Issue)) return false;
							auto Ids=GetBindings(M.File); BindActor(*Ids,M);
							Effects.Add({M.File,{TEXT("actors"),M.Key},nullptr,nullptr,MakeShared<FJsonValueObject>(Current),Ids});
						}
					}
				}
			}
			if (bAffected && bLayoutChanged)
			{
				for (const FString& File : Members.EmptyFiles)
				{
					if (Bound->HasField(File)) continue;
					Effects.Add({File,{TEXT("actors")},nullptr,nullptr,
						MakeShared<FJsonValueObject>(MakeShared<FJsonObject>()),GetBindings(File)});
				}
				Effects.Add({TEXT("level.hjson"),{TEXT("levels")},nullptr,nullptr,MakeShared<FJsonValueObject>(Members.Sections)});
			}
			if (bAffected) Edits=MoveTemp(Effects);
			UE_LOG(LogTemp,Display,TEXT("Asset edit level observation affected=%d owners=%d edits=%d requests=%d fields=%d native_s=%.6f"),bAffected,Observed.Num(),Edits.Num(),Reader.Requests,Reader.Fields,Reader.Native);
			return true;
		}

		TSharedPtr<FJsonValue> NativeReference(const TSharedPtr<FJsonValue>& Value,const FLayout& Members,FIssue& Issue)
		{
			if (!Value || Value->Type!=EJson::Object) return Value;
			const TSharedPtr<FJsonObject>* At=nullptr;
			if (!Value->AsObject()->TryGetObjectField(TEXT("at"),At)) return Value;
			FString File; TArray<FString> Key;
			if ((*At)->TryGetStringField(TEXT("file"),File) && (*At)->TryGetStringArrayField(TEXT("key"),Key))
			{
				const auto* M=Key.Num()>=2 && Key[0]==TEXT("actors") ? Members.FindMember(File, Key[1]) : nullptr;
				if (M && Key.Num()==2) return MakeShared<FJsonValueString>(M->Actor->GetPathName());
				if (M && Key.Num()==4 && Key[2]==TEXT("components"))
					for (auto* C : M->Components) if (C->GetName()==Key[3]) return MakeShared<FJsonValueString>(C->GetPathName());
			}
			Issue={TEXT("unbound_reference"),TEXT("The local reference does not identify a current native object.")};
			return nullptr;
		}
		TSharedRef<FJsonObject> Unit(const FString& WorldPath)
		{
			auto Identity=MakeShared<FJsonObject>(), Doc=MakeShared<FJsonObject>();
			Identity->SetStringField(TEXT("world_path"),WorldPath);
			Doc->SetObjectField(TEXT("target"),Identity);
			Doc->SetStringField(TEXT("operation"),TEXT("update"));
			return Doc;
		}
		// Creation and editing both consume the same public attachment projection.
		// A component of a pending actor has no live UObject in the layout yet.
		bool ProjectAttachment(const FDocumentEdit& E,const FLayout& Members,bool bComp,
			TSharedPtr<FJsonValue>& Value,FIssue& Issue)
		{
			if (!Value || Value->Type!=EJson::Object || !Value->AsObject()->HasField(TEXT("parent"))) return true;
			auto Attachment=MakeShared<FJsonObject>(*Value->AsObject());
			const auto Raw=Attachment->TryGetField(TEXT("parent"));
			const FMember* Owner=bComp ? BoundActor(Members,E) : nullptr;
			FString Selector;
			const TCHAR* Field=bComp ? TEXT("parent_component") : TEXT("parent_managed_id");
			if (bComp && !Owner && Raw && Raw->Type==EJson::Object)
			{
				const TSharedPtr<FJsonObject>* At=nullptr;
				FString File;
				TArray<FString> Key;
				if (!Raw->AsObject()->TryGetObjectField(TEXT("at"),At) ||
					!(*At)->TryGetStringField(TEXT("file"),File) || File!=E.File ||
					!(*At)->TryGetStringArrayField(TEXT("key"),Key) || Key.Num()!=4 ||
					Key[0]!=TEXT("actors") || Key[1]!=E.Key[1] || Key[2]!=TEXT("components") || Key[3].IsEmpty())
					return EditError(Issue,E,TEXT("invalid_attachment_parent"),TEXT("Select a scene component on this actor."));
				Selector=Key[3];
			}
			else
			{
				auto Parent=NativeReference(Raw,Members,Issue);
				if (!Parent) return false;
				if (Parent->Type!=EJson::Null)
				{
					UObject* Object=Parent->Type==EJson::String ? FindObject<UObject>(nullptr,*Parent->AsString()) : nullptr;
					if (bComp)
					{
						auto* C=Cast<USceneComponent>(Object);
						if (!C || !Owner || C->GetOwner()!=Owner->Actor) return EditError(Issue,E,TEXT("invalid_attachment_parent"),TEXT("Select a scene component on this actor."));
						Selector=C->GetName();
					}
					else
					{
						auto* A=Cast<AActor>(Object);
						if (!A) return EditError(Issue,E,TEXT("attachment_parent_unavailable"),TEXT("Select a current actor as the attachment parent."));
						Selector=GetManagedActorId(*A);
						if (Selector.IsEmpty()) { Selector=A->GetActorGuid().ToString(EGuidFormats::DigitsWithHyphensLower); Field=TEXT("parent_actor_guid"); }
					}
				}
			}
			Attachment->RemoveField(TEXT("parent"));
			Attachment->SetStringField(Field,Selector);
			Value=MakeShared<FJsonValueObject>(Attachment);
			return true;
		}
		// Property rows lose the public category and the owning draft key at
		// flattening. Keep the inverse on the prepared write, outside the payload.
		struct FLevelFieldSource
		{
			FString File;
			TArray<FString> Key;
			TSharedPtr<FJsonValue> Value;
		};
		using FLevelFieldSources = TMap<const FJsonObject*,FLevelFieldSource>;

		void LocateLevelField(const Contract::FDiagnostic& Error,const FJsonObject& Bundle,
			const FLevelFieldSources& Sources,FIssue& Issue)
		{
			if (Sources.IsEmpty()) return;
			const FString& Path=Error.PropertyPath;
			TArray<FString> Parts;
			Error.Source.InternalJsonPath.ParseIntoArray(Parts,TEXT("/"));
			const bool bUnit=Parts.Num()>=2 && Parts[0]==TEXT("units");
			const FLevelFieldSource* Match=nullptr;
			const auto Consider=[&](const FLevelFieldSource& Source)
			{
				const FString& Name=Source.Key[Source.Key.Num()-2];
				if (!(Path==Name || Path.StartsWith(Name+TEXT(".")) || Path.StartsWith(Name+TEXT("[")) ||
					Path.EndsWith(TEXT(".")+Name) || (Path.IsEmpty() && Sources.Num()==1))) return true;
				if (Match) return false;
				Match=&Source;
				return true;
			};
			if (bUnit)
			{
				// Use the exact inline unit. A scratch object's name can change
				// between check and commit, and owners often repeat field names.
				const auto Units=Bundle.GetObjectField(TEXT("units"));
				const TSharedPtr<FJsonObject>* UnitDoc=nullptr;
				const TArray<TSharedPtr<FJsonValue>>* Fields=nullptr;
				const FString Route=Parts[1].Replace(TEXT("~1"),TEXT("/")).Replace(TEXT("~0"),TEXT("~"));
				if (!Units->TryGetObjectField(Route,UnitDoc) || !(*UnitDoc)->TryGetArrayField(TEXT("properties"),Fields)) return;
				for (const auto& Field:*Fields)
					if (const auto* Source=Sources.Find(Field->AsObject().Get()); Source && !Consider(*Source)) return;
			}
			else for (const auto& Entry:Sources) if (!Consider(Entry.Value)) return;
			if (!Match) return;
			Issue.File=Match->File;
			Issue.Key=Match->Key;
			auto Value=Match->Value;
			// Codec locations are relative to the value. Unwrap only synthetic
			// containers. Never point into a field absent from the public draft.
			if (bUnit) Parts.RemoveAt(0,2);
			if (Parts.IsEmpty())
			{
				FString Tail=Path;
				if (Tail.RemoveFromStart(Match->Key[Match->Key.Num()-2]+TEXT("."))) Tail.ParseIntoArray(Parts,TEXT("."));
			}
			for (FString Part:Parts)
			{
				if (!Value) break;
				if (Value->Type==EJson::Array)
				{
					if (Part==TEXT("components") || Part==TEXT("items")) continue;
					int32 Index;
					if (!LexTryParseString(Index,*Part) || !Value->AsArray().IsValidIndex(Index) || Part!=FString::FromInt(Index)) break;
					Issue.ArrayKeyParts.Add(Issue.Key.Num());
					Value=Value->AsArray()[Index];
				}
				else if (Value->Type==EJson::Object)
				{
					Part=Part.Replace(TEXT("~1"),TEXT("/")).Replace(TEXT("~0"),TEXT("~"));
					const auto& Object=Value->AsObject();
					if (Part==TEXT("fields") && !Object->HasField(Part)) continue;
					Value=Object->TryGetField(Part);
					if (!Value) break;
				}
				else break;
				Issue.Key.Add(Part);
			}
		}

		bool MemberIntent(const FDocumentEdit& E,const FLayout& Members,bool bSceneEditing,TSharedPtr<FJsonObject>& Row,FIssue& Issue,FLevelFieldSources* Sources)
		{
			if (!E.Desired || E.Desired->Type!=EJson::Object) return EditError(Issue,E,TEXT("invalid_member"),TEXT("Supply a native actor or component record."));
			auto Data=E.Desired->AsObject(),Identity=Row->GetObjectField(TEXT("target"));
			bool bDelete=false;
			Data->TryGetBoolField(TEXT("$delete"),bDelete);
			if (bDelete) { Row->SetStringField(TEXT("operation"),TEXT("remove")); return true; }
			if (E.Opened) return EditError(Issue,E,TEXT("invalid_member"),TEXT("Use the member's editable fields or an explicit delete."));
			FString Class;
			if (!Data->TryGetStringField(TEXT("class"),Class)) return EditError(Issue,E,TEXT("missing_class"),TEXT("Choose a native class for the new member."));
			const bool bActor=E.Key.Num()==2;
			if (bSceneEditing && !CheckSceneOwner(*Data,!bActor,E.Key,Issue)) {Issue.File=E.File; return false;}
			Identity->SetStringField(bActor ? TEXT("actor_class") : TEXT("component_class"),Class);
			Row->SetStringField(TEXT("operation"),TEXT("create"));
			const TSharedPtr<FJsonObject>* State=nullptr;
			if (Data->HasField(TEXT("state")) && !Data->TryGetObjectField(TEXT("state"),State))
				return EditError(Issue,E,TEXT("invalid_member"),TEXT("Supply the member state as a named object."));
			auto Ext=State ? MakeShared<FJsonObject>(**State) : MakeShared<FJsonObject>();
			if (auto Attachment=Ext->TryGetField(TEXT("attachment")))
			{
				if (!ProjectAttachment(E,Members,!bActor,Attachment,Issue)) return false;
				Ext->SetField(TEXT("attachment"),Attachment);
			}
			if (bActor && !Ext->HasField(TEXT("label"))) Ext->SetStringField(TEXT("label"),E.Key[1]);
			if (bActor && !Ext->HasField(TEXT("level")))
				if (const FString* Package = Members.PackageByFile.Find(E.File))
					Ext->SetStringField(TEXT("level"),*Package);
			if (!Ext->Values.IsEmpty()) Row->SetObjectField(TEXT("provider_extension"),Ext);
			const TSharedPtr<FJsonObject>* Properties=nullptr;
			if (Data->HasField(TEXT("properties")) && !Data->TryGetObjectField(TEXT("properties"),Properties))
				return EditError(Issue,E,TEXT("invalid_fields"),TEXT("Group native fields by category and property name."));
			if (Properties)
			{
				TArray<TSharedPtr<FJsonValue>> Fields;
				for (const auto& Group : (*Properties)->Values)
				{
					if (Group.Value->Type!=EJson::Object) return EditError(Issue,E,TEXT("invalid_fields"),TEXT("Group native fields by category."));
					for (const auto& P : Group.Value->AsObject()->Values)
					{
						auto Value=P.Value->Type==EJson::Object ? NativeReference(P.Value->AsObject()->TryGetField(TEXT("value")),Members,Issue) : nullptr;
						if (!Value) return EditError(Issue,E,TEXT("invalid_field"),TEXT("Supply the native field's value."));
						auto Field=MakeShared<FJsonObject>(); Field->SetStringField(TEXT("property_path"),UaiJson::Name(P.Key)); Field->SetField(TEXT("value"),Value);
						if (Sources)
						{
							auto& Source=Sources->Add(&Field.Get());
							Source.File=E.File; Source.Key=E.Key;
							Source.Key.Append({TEXT("properties"),UaiJson::Name(Group.Key),UaiJson::Name(P.Key),TEXT("value")});
							Source.Value=P.Value->AsObject()->TryGetField(TEXT("value"));
						}
						Fields.Add(MakeShared<FJsonValueObject>(Field));
					}
				}
				Row->SetArrayField(TEXT("properties"),Fields);
			}
			return true;
		}
		bool BuildEdits(UWorld& World,const FTarget& Target,const TArray<FDocumentEdit>& Edits,TSharedPtr<FJsonObject>& Bundle,FIssue& Issue,FLevelFieldSources* Sources=nullptr)
		{
			const bool bSceneEditing=Target.ProfileId==SceneEditingProfileId;
			auto Bound=BoundFiles(Target,Edits);
			const auto Members=Layout(World,Bound.Get());
			auto Units=MakeShared<FJsonObject>();
			const FString WorldPath=GetWorldPath(World);
			auto WorldUnit=Unit(WorldPath);
			Units->SetObjectField(TEXT("index.hjson"),WorldUnit);
			TMap<const UObject*,TSharedPtr<FJsonObject>> Owners;
			TMap<const AActor*,int32> Actors;
			int32 Added=0;
			for (const auto& E : Edits)
			{
				const bool bWorld=E.File==TEXT("level.hjson");
				const auto* M=bWorld ? nullptr : BoundActor(Members,E);
				if (!bWorld && !M)
				{
					FString NewId;
					if (E.Opened || E.Key.Num()!=2 || !E.Bindings || !E.Bindings->TryGetStringField(E.Key[1],NewId))
						return EditError(Issue,E,TEXT("member_replaced"),TEXT("The bound actor is unavailable."));
					TSharedPtr<FJsonObject> Created=Unit(WorldPath);
					Created->GetObjectField(TEXT("target"))->SetStringField(TEXT("actor_guid"),NewId);
					if (!MemberIntent(E,Members,bSceneEditing,Created,Issue,Sources)) return false;
					const FString Route=FString::Printf(TEXT("actors/items/new%d"),++Added);
					Units->SetObjectField(Route / TEXT("actor.hjson"),Created);
					const TSharedPtr<FJsonObject>* Components=nullptr;
					if (E.Desired->AsObject()->HasField(TEXT("components")) && !E.Desired->AsObject()->TryGetObjectField(TEXT("components"),Components))
						return EditError(Issue,E,TEXT("invalid_components"),TEXT("Name each component in the actor's component collection."));
					if (Components) for (const auto& Entry : (*Components)->Values)
					{
						const FString& EntryName = UaiJson::Name(Entry.Key);
						FDocumentEdit Component=E;
						Component.Key.Append({TEXT("components"),EntryName}); Component.Desired=Entry.Value;
						if (Entry.Value->Type == EJson::Object)
						{
							const auto& Data = Entry.Value->AsObject();
							const auto Resolved = WithActorDefaultClass(*E.Desired->AsObject(), EntryName, Data);
							if (Resolved != Data) Component.Desired = MakeShared<FJsonValueObject>(Resolved);
						}
						TSharedPtr<FJsonObject> UnitDoc=Unit(WorldPath);
						auto Identity=UnitDoc->GetObjectField(TEXT("target"));
						Identity->SetStringField(TEXT("owner_actor_guid"),NewId);
						Identity->SetStringField(TEXT("component_name"),EntryName);
						if (!MemberIntent(Component,Members,bSceneEditing,UnitDoc,Issue,Sources)) return false;
						Units->SetObjectField(Route / FString::Printf(TEXT("components/%d/component.hjson"),++Added),UnitDoc);
					}
					continue;
				}
				const bool bComp=M && E.Key.Num()>=4 && E.Key[2]==TEXT("components");
				const int32 Offset=bWorld ? 0 : bComp ? 4 : 2;
				if (E.Key.Num()!=Offset && !E.Key.IsValidIndex(Offset+1)) return EditError(Issue,E,TEXT("field_unavailable"),TEXT("Select a native editable field."));
				TSharedPtr<FJsonObject> Row=WorldUnit;
				if (M)
				{
					UObject* Object=M->Actor;
					if (bComp)
					{
						auto* const* C=M->Components.FindByPredicate([&](auto* Component){return Component->GetName()==E.Key[3];});
						if (!C)
						{
							if (E.Opened || E.Key.Num()!=Offset) return EditError(Issue,E,TEXT("member_replaced"),TEXT("The bound component is unavailable."));
							Row=Unit(WorldPath);
							auto Identity=Row->GetObjectField(TEXT("target"));
							Identity->SetStringField(TEXT("owner_actor_guid"),M->Actor->GetActorGuid().ToString(EGuidFormats::DigitsWithHyphensLower));
							Identity->SetStringField(TEXT("component_name"),E.Key[3]);
							if (!MemberIntent(E,Members,bSceneEditing,Row,Issue,Sources)) return false;
							Units->SetObjectField(FString::Printf(TEXT("actors/items/owner%d/components/new%d/component.hjson"),Actors.Num()+1,++Added),Row);
							continue;
						}
						Object=*C;
					}
					Row=Owners.FindRef(Object);
					if (!Row)
					{
						Row=Unit(WorldPath); Owners.Add(Object,Row);
						const int32 Next=Actors.Num()+1;
						const int32 ActorIndex=Actors.FindOrAdd(M->Actor,Next);
						const auto Identity=Row->GetObjectField(TEXT("target"));
						Identity->SetStringField(bComp ? TEXT("owner_actor_guid") : TEXT("actor_guid"),M->Actor->GetActorGuid().ToString(EGuidFormats::DigitsWithHyphensLower));
						FString Route=FString::Printf(TEXT("actors/items/%d"),ActorIndex);
						if (bComp) { Identity->SetStringField(TEXT("component_name"),Object->GetName()); Route+=FString::Printf(TEXT("/components/%d/component.hjson"),Owners.Num()); }
						else Route+=TEXT("/actor.hjson");
						Units->SetObjectField(Route,Row);
					}
				}
				if (E.Key.Num()==Offset)
				{ if (!MemberIntent(E,Members,bSceneEditing,Row,Issue,Sources)) return false; }
				else if (E.Key[Offset]==TEXT("properties") && E.Key.Num()==Offset+4)
				{
					auto Value=NativeReference(E.Desired,Members,Issue);
					if (!Value) return false;
					auto Property=MakeShared<FJsonObject>(); Property->SetStringField(TEXT("property_path"),E.Key[Offset+2]);
					Property->SetField(TEXT("value"),Value);
					if (Sources) Sources->Add(&Property.Get(),FLevelFieldSource{E.File,E.Key,E.Desired});
					const TArray<TSharedPtr<FJsonValue>>* Old=nullptr;
					TArray<TSharedPtr<FJsonValue>> Fields;
					if (Row->TryGetArrayField(TEXT("properties"),Old)) Fields=*Old;
					Fields.Add(MakeShared<FJsonValueObject>(Property)); Row->SetArrayField(TEXT("properties"),MoveTemp(Fields));
				}
				else if (bComp && E.Key.Num()==Offset+2 && E.Key[Offset]==TEXT("geometry") && E.Key.Last()==TEXT("recipe"))
				{
					if (!E.Desired || E.Desired->Type!=EJson::Object) return EditError(Issue,E,TEXT("invalid_recipe"),TEXT("Supply the native solid recipe."));
					const TSharedPtr<FJsonObject>* Existing=nullptr;
					auto Extension=Row->TryGetObjectField(TEXT("provider_extension"),Existing) ? *Existing : MakeShared<FJsonObject>();
					Extension->SetField(TEXT("solid_recipe"),E.Desired);
					Row->SetObjectField(TEXT("provider_extension"),Extension);
				}
				else if (E.Key[Offset]==TEXT("state") && E.Key.Num()==Offset+2)
				{
					const TSharedPtr<FJsonObject>* Old=nullptr;
					auto Ext=Row->TryGetObjectField(TEXT("provider_extension"),Old) ? *Old : MakeShared<FJsonObject>();
					auto Value=E.Desired;
					const FString& Name=E.Key.Last();
					if (Name==TEXT("attachment") && !ProjectAttachment(E,Members,bComp,Value,Issue)) return false;
					Ext->SetField(Name,Value); Row->SetObjectField(TEXT("provider_extension"),Ext);
				}
				else return EditError(Issue,E,TEXT("immutable_field"),TEXT("The selected location is derived from native state."));
			}
			Bundle=MakeShared<FJsonObject>(); Bundle->SetStringField(TEXT("schema"),TEXT("uai.virtual_workspace.v1"));
			Bundle->SetObjectField(TEXT("units"),Units);
			return true;
		}
		class FLevelWrite final : public IPreparedWrite
		{
		public:
			FTarget Target;
			TSharedPtr<FJsonObject> Bundle;
			FString Request;
			FLevelFieldSources Sources;
			bool Run(UWorld& World,bool bCheck,FIssue& Issue,FString* FailedState=nullptr) const
			{
				Contract::FDiagnostic Cause;
				if (!RegisterAuthoring(Cause) || !RegisterApplyContracts(Cause)) return Fail(Issue,Cause);
				FWorkspaceApplyOptions Options;
				Options.bDryRun=bCheck; Options.bUseEditorTransaction=!bCheck; Options.bPersistentReadback=!bCheck;
				Options.AuthoringProfileId=Target.ProfileId.IsEmpty() ? TEXT("llm_authoring") : Target.ProfileId;
				const auto Source=UeAgentAuthoringWorkspaceLoader::FSourceRequest::MakeInlineObject(Bundle,TEXT("inline://asset-edit"));
				FWorkspaceApplyResult Result;
				if (!ApplyWorkspaceSource(World,Source,Options,Result,Request))
				{
					if (FailedState) *FailedState=Result.Diagnostic.RollbackSucceeded.Get(false) ? TEXT("restored") :
						(Result.Diagnostic.RollbackAttempted.Get(false) || Result.Diagnostic.MutationStarted.Get(false)) ? TEXT("unknown") : TEXT("not_started");
					Fail(Issue,Result.Diagnostic);
					LocateLevelField(Result.Diagnostic,*Bundle,Sources,Issue);
					return false;
				}
				return true;
			}
			FWriteResult Commit() override
			{
				FWriteResult Result;
				Result.State=TEXT("not_started");
				const bool bDone=WithWorld(Target,[&](UWorld& World){
					Result.PackageIdentity=World.GetOutermost()->GetPersistentGuid();
					const bool bOk=Run(World,false,Result.Issue,&Result.State);
					if (bOk) for (const auto& Hit : Affected)
					{
						auto& Changes=LevelEvents.FindOrAdd(Hit.Key);
						if (Hit.Value.IsValid()) Changes.Actors.Add(Hit.Value,++EventRevision);
						else Changes.World=++EventRevision;
					}
					return bOk;
				},Result.Issue);
				if (bDone) { Result.bSaved=true; Result.State=TEXT("saved"); }
				return Result;
			}
			TArray<TPair<FString,FGuid>> Affected;
		};

		bool ActorIndex(const FTarget& Target,const FString& Root,const FJsonObject& Request,
			const FJsonObject* Changes,TSharedPtr<FJsonObject>& Result,FIssue& Issue)
		{
			FString Text;
			Request.TryGetStringField(TEXT("text"),Text);
			const UE::UAI::FAssetSearchText SearchText(Text);
			struct FHit { FString File, Key, Label; };
			TArray<FHit> Hits;
			TArray<TSharedPtr<FJsonValue>> Pending;
			auto Include=[&](const FString& File,const FString& Name,const FString& Label)
			{
				if (SearchText.MatchesAny({Name,Label})) Hits.Add({File,Name,Label});
			};
			auto LocationFor=[&](const FString& File,const FString& Name)
			{
				auto At=MakeShared<FJsonObject>();
				At->SetStringField(TEXT("root"),Root);
				if (!File.IsEmpty()) At->SetStringField(TEXT("file"),File);
				if (!Name.IsEmpty()) At->SetArrayField(TEXT("key"),{MakeShared<FJsonValueString>(TEXT("actors")),MakeShared<FJsonValueString>(Name)});
				auto Row=MakeShared<FJsonObject>();
				Row->SetObjectField(TEXT("at"),At);
				return Row;
			};
			if (Changes)
			{
				// Unchanged files use the machine-side member table. A touched file
				// replaces its complete local view, including creates and tombstones.
				if (Target.Bindings) for (const auto& Item:Target.Bindings->Values)
				{
					const FString& File=UaiJson::Name(Item.Key);
					if (!File.StartsWith(TEXT("actors/")) || Changes->HasField(File) || Item.Value->Type!=EJson::Object) continue;
					for (const auto& Actor:Item.Value->AsObject()->Values)
					{
						const FString& Name=UaiJson::Name(Actor.Key);
						FString Label;
						if (Actor.Value->Type==EJson::Object) Actor.Value->AsObject()->TryGetStringField(TEXT("label"),Label);
						Include(File,Name,Label);
					}
				}
				for (const auto& Item:Changes->Values)
				{
					const FString& File=UaiJson::Name(Item.Key);
					if (!File.StartsWith(TEXT("actors/"))) continue;
					const TSharedPtr<FJsonObject>* Actors=nullptr;
					if (Item.Value->Type!=EJson::Object || !Item.Value->AsObject()->TryGetObjectField(TEXT("actors"),Actors))
					{
						Issue={TEXT("actor_document_invalid"),TEXT("This file does not contain its actor collection."),{TEXT("actors")}};
						Issue.File=File; return false;
					}
					for (const auto& Pair:(*Actors)->Values)
					{
						const FString& Name=UaiJson::Name(Pair.Key);
						if (Pair.Value->Type!=EJson::Object)
						{
							Issue={TEXT("actor_invalid"),TEXT("Supply an actor record or an explicit deletion."),{TEXT("actors"),Name}};
							Issue.File=File; return false;
						}
						const auto A=Pair.Value->AsObject();
						bool bDelete=false;
						if (A->TryGetBoolField(TEXT("$delete"),bDelete) && bDelete) continue;
						const TSharedPtr<FJsonObject>* State=nullptr;
						FString Label;
						if (A->TryGetObjectField(TEXT("state"),State)) (*State)->TryGetStringField(TEXT("label"),Label);
						if (Label.IsEmpty()) A->TryGetStringField(TEXT("label"),Label);
						Include(File,Name,Label);
					}
				}
			}
			else if (!WithWorld(Target,[&](UWorld& W)
			{
				const auto Members=Layout(W,Target.Bindings.Get(),true);
				for (const auto& M:Members.Actors) Include(M.File,M.Key,M.Actor->GetActorLabel());
				if (auto* WP=W.GetWorldPartition())
				{
					TMap<FGuid,TPair<FString,FString>> Prior;
					if (Target.Bindings) for (const auto& File:Target.Bindings->Values)
						if (File.Value->Type==EJson::Object) for (const auto& A:File.Value->AsObject()->Values)
						{
							FGuid Id;
							if (FGuid::Parse(ActorId(A.Value),Id)) Prior.Add(Id,{UaiJson::Name(File.Key),UaiJson::Name(A.Key)});
						}
					for (FActorDescContainerInstanceCollection::TConstIterator<AActor> It(WP);It;++It)
					{
						if (It->IsLoaded()) continue;
						const auto* Known=Prior.Find(It->GetGuid());
						const FString Label=It->GetActorLabelOrName().ToString();
						if (!SearchText.Matches(Label) && (!Known || !SearchText.Matches(Known->Value))) continue;
						auto Row=Known ? LocationFor(Known->Key,Known->Value) : LocationFor({},{});
						Row->SetStringField(TEXT("reason"),TEXT("unloaded_actor"));
						Row->SetStringField(TEXT("label"),Label);
						Pending.Add(MakeShared<FJsonValueObject>(Row));
					}
				}
				for (const ULevelStreaming* Level:W.GetStreamingLevels())
				{
					if (!Level || Level->IsLevelLoaded()) continue;
					auto Row=LocationFor({},{});
					Row->SetStringField(TEXT("reason"),TEXT("unloaded_level"));
					Row->SetStringField(TEXT("package"),Level->GetWorldAssetPackageName());
					Pending.Add(MakeShared<FJsonValueObject>(Row));
				}
				return true;
			},Issue)) return false;

			Hits.Sort([](const FHit& A,const FHit& B) { return A.File==B.File ? A.Key<B.Key : A.File<B.File; });
			Result=MakeShared<FJsonObject>();
			int32 Page=1;
			const bool bPage=Request.TryGetNumberField(TEXT("_index_page"),Page);
			const int64 Start=(int64(Page)-1)*32;
			const int64 End=bPage ? FMath::Min<int64>(Start+32,Hits.Num()) : Hits.Num();
			TArray<TSharedPtr<FJsonValue>> Items;
			for (int64 I=Start;I<End;++I)
			{
				const auto& Hit=Hits[static_cast<int32>(I)];
				auto Row=LocationFor(Hit.File,Hit.Key);
				Row->SetStringField(TEXT("_kind"),TEXT("actor"));
				if (!Hit.Label.IsEmpty() && Hit.Label!=Hit.Key) Row->SetStringField(TEXT("label"),Hit.Label);
				Items.Add(MakeShared<FJsonValueObject>(Row));
			}
			if (bPage)
			{
				Result->SetBoolField(TEXT("_paged"),true);
				Result->SetBoolField(TEXT("_index_page"),true);
				if (End<Hits.Num()) Result->SetNumberField(TEXT("next_page"),Page+1);
			}
			if (!Pending.IsEmpty()) Result->SetArrayField(TEXT("unexamined"),MoveTemp(Pending));
			Result->SetArrayField(TEXT("items"),MoveTemp(Items));
			return true;
		}

		class FLevelDraft final : public IRootProvider
		{
		public:
			FString TypeId() const override { return TEXT("level"); }
			bool SharesCandidateMenu(const FString&,const TArray<FString>& Key) const override
			{
				return (Key.Num()==1 || (Key.Num()==3 && Key[2]==TEXT("components"))) && Key[0]==TEXT("actors");
			}
			bool AppendInsertionOwners(const FTarget& Target,const TArray<FString>& Key,
				TFunctionRef<bool(TSharedPtr<FJsonObject>&)> ReadIndex,TArray<FDocumentCollection>& Routes,FIssue& Issue) const override
			{
				if (Key.Num()!=1 || Key[0]!=TEXT("actors")) return true;
				auto Append=[&](const FJsonObject& Levels)
				{
					for (const auto& Pair:Levels.Values)
					{
						const TArray<TSharedPtr<FJsonValue>>* Files=nullptr;
						FString File;
						if (!Pair.Value || Pair.Value->Type!=EJson::Object ||
							!Pair.Value->AsObject()->TryGetArrayField(TEXT("actor_files"),Files) || Files->IsEmpty() ||
							!(*Files)[0] || !(*Files)[0]->TryGetString(File) || File.IsEmpty()) return false;
						// Layout declares the insertion file first. Other files partition the same level.
						Routes.Add(FDocumentCollection{File,Key,TEXT("actor"),true,{},true});
					}
					return !Levels.Values.IsEmpty();
				};
				TSharedPtr<FJsonObject> Index;
				if (!ReadIndex(Index)) return false;
				const TSharedPtr<FJsonObject>* Levels=nullptr;
				if (Index ? Index->TryGetObjectField(TEXT("levels"),Levels) && Append(**Levels)
					: WithWorld(Target,[&](UWorld& World){ return Append(*Layout(World,Target.Bindings.Get(),true).Sections); },Issue))
					return true;
				if (Issue.Code.IsEmpty())
					Issue={TEXT("location_not_found"),TEXT("Choose the target level's first actor_files entry."),{TEXT("levels")}};
				return false;
			}
			bool QueryAcrossDocuments(const FJsonObject& Request) const override
			{
				FString Kind,Text;
				if (Request.TryGetStringField(TEXT("_kind_filter"),Kind))
					return Kind.Equals(TEXT("actor"),ESearchCase::IgnoreCase);
				return Request.TryGetStringField(TEXT("text"),Text) && !Text.IsEmpty();
			}
			FString PreferredSearchFile(const FJsonObject& Request) const override
			{
				// Bare names can also be fields on the entry itself.
				return !Request.HasField(TEXT("_kind_filter")) && QueryAcrossDocuments(Request) ? FString(ShardedEntry()) : FString();
			}
			TArray<FString> OptionalProfiles() const override { return {SceneEditingProfileId}; }
			const TCHAR* ShardedEntry() const override { return TEXT("level.hjson"); }
			bool Supports(const UClass& Class) const override { return Class.IsChildOf(UWorld::StaticClass()); }
			TSharedPtr<FJsonObject> CreationCandidate(const FString&) const override { return nullptr; }
			bool MatchesCreation(const FJsonObject&) const override { return false; }
			void AcceptChanges(const FTarget& Target,const FString& Directory) const override
			{
				BeginWatching();
				LevelEvents.FindOrAdd(Target.Package);
				for (const auto& P : Target.SourcePackages) LevelEvents.FindOrAdd(P.Key);
				WorkspaceEvents.Add(Directory,EventRevision);
				WorkspacePackages.Add(Directory,Target.Package);
				WorkspaceBindings.Add(Directory,Target.Bindings);
			}
			bool ChangesSince(const FTarget& Target,const FString& Directory,const TSet<FString>& DiskChanges,TArray<FDocumentEdit>& Out,FIssue& Issue) const override
			{
				BeginWatching();
				const auto* Mark=WorkspaceEvents.Find(Directory);
				TSet<FGuid> Actors;
				TSet<FString> Unknown=DiskChanges;
				bool bWorld=false;
				auto ReadEvents=[&](const FString& Package){
					const auto* Events=LevelEvents.Find(Package);
					if (!Mark || !Events) return;
					bool bCovered=Events->World>*Mark;
					bWorld|=bCovered;
					for (const auto& A : Events->Actors) if (A.Value>*Mark) { Actors.Add(A.Key); bCovered=true; }
					if (bCovered) Unknown.Remove(Package);
				};
				ReadEvents(Target.Package);
				for (const auto& Pair : Target.SourcePackages) if (Pair.Key!=Target.Package) ReadEvents(Pair.Key);
				// A pre-fix blank-map draft has no bound shards. Let document sync
				// merge only its index and missing shard, preserving local world edits.
				if (!Target.Bindings || Target.Bindings->Values.IsEmpty())
					Out.Add({TEXT("level.hjson"),{TEXT("levels")}});
				// A different draft of this map can add actors in a single world edit.
				// That event describes a changed membership, not a complete actor list.
				// On first adoption also reconcile identities: a persisted package stamp
				// alone cannot prove that an older editor published every binding.
				if (Mark && Actors.IsEmpty() && Unknown.IsEmpty() && !bWorld) return true;
				// An actor already bound in this draft keeps its file and key even
				// after a rename or move. For known event identities the subsequent
				// native observation checks existence and value in one map visit.
				// Unknown packages, new identities and world changes still need layout.
				const auto Bindings = BoundFiles(Target,Out);
				TSet<FGuid> Addressed;
				auto AppendBound=[&](const TSet<FGuid>* CurrentMembers)
				{
					for (const auto& File : Bindings->Values)
					{
						const FString& FileName = UaiJson::Name(File.Key);
						if (File.Value->Type!=EJson::Object) continue;
						for (const auto& A : File.Value->AsObject()->Values)
						{
							const FString& AFieldName = UaiJson::Name(A.Key);
							FGuid G;
							if (FGuid::Parse(ActorId(A.Value),G) && !Addressed.Contains(G) &&
								(Actors.Contains(G) || (CurrentMembers && !CurrentMembers->Contains(G))))
							{
								Addressed.Add(G);
								Out.Add({FileName,{TEXT("actors"),AFieldName},nullptr,nullptr,nullptr,File.Value->AsObject()});
							}
						}
					}
				};
				if (Mark && !bWorld && Unknown.IsEmpty() && DiskChanges.IsEmpty())
				{
					AppendBound(nullptr);
					if (Addressed.Num()==Actors.Num())
					{
						UE_LOG(LogTemp,Verbose,TEXT("Asset edit level native changes from bound identities=%d"),Actors.Num());
						return true;
					}
				}
				return WithWorld(Target,[&](UWorld& W){
					FLevelPartitionReadScope Partition(W);
					// Names and GUIDs suffice here. Only affected owners need full
					// component discovery and projection in ObserveNativeEdits.
					const auto Members=Layout(W,Bindings.Get(),true);
					TSet<FGuid> CurrentMembers;
					CurrentMembers.Reserve(Members.Actors.Num());
					for (const auto& Member : Members.Actors) CurrentMembers.Add(Member.Actor->GetActorGuid());
					if (bWorld || Unknown.Contains(Target.Package))
						for (const auto* Field : {TEXT("streaming_levels"),TEXT("world_partition"),TEXT("data_layers")})
							if (FCString::Strcmp(Field,TEXT("streaming_levels"))==0 || W.GetWorldPartition()) Out.Add({TEXT("level.hjson"),{TEXT("state"),Field}});
					AppendBound(&CurrentMembers);
					for (const auto& M : Members.Actors)
						if (!M.bPreviouslyBound || Unknown.Contains(M.Actor->GetLevel()->GetOutermost()->GetName()) || Actors.Contains(M.Actor->GetActorGuid()))
						{
							if (Addressed.Contains(M.Actor->GetActorGuid())) continue;
							Out.Add({M.File,{TEXT("actors"),M.Key}});
						}
					UE_LOG(LogTemp,Display,TEXT("Asset edit level native candidates actors=%d changed_packages_without_events=%d"),Actors.Num(),Unknown.Num());
					return true;
				},Issue);
			}
			bool ObserveEdits(const FTarget& Target,TArray<FDocumentEdit>& Edits,FIssue& Issue) const override
			{ return WithWorld(Target,[&](UWorld& W){ return ObserveNativeEdits(W,Target,Edits,false,Issue); },Issue); }
			bool ObserveAffected(const FTarget& Target,TArray<FDocumentEdit>& Edits,FIssue& Issue) const override
			{ return WithWorld(Target,[&](UWorld& W){ return ObserveNativeEdits(W,Target,Edits,true,Issue); },Issue); }
			bool PrepareEdits(const FTarget& Target,const TArray<FDocumentEdit>& Edits,TUniquePtr<IPreparedWrite>& Out,FIssue& Issue) const override
			{
				auto Write=MakeUnique<FLevelWrite>(); Write->Target=Target;
				static uint32 Counter=0;
				Write->Request=FString::Printf(TEXT("edit-%lld-%u"),FDateTime::UtcNow().ToUnixTimestamp(),++Counter);
				if (!WithWorld(Target,[&](UWorld& W){
					if (!BuildEdits(W,Target,Edits,Write->Bundle,Issue,&Write->Sources) || !Write->Run(W,true,Issue)) return false;
					const auto Bound=BoundFiles(Target,Edits);
					const auto Members=Layout(W,Bound.Get());
					for (const auto& E : Edits)
					{
						if (const auto* M=BoundActor(Members,E))
						{
							Write->Affected.Emplace(M->Actor->GetLevel()->GetOutermost()->GetName(),M->Actor->GetActorGuid());
							continue;
						}
						// Prepare runs before a new actor exists. Use the same pending
						// identity that BuildEdits sent to the native create operation.
						FGuid Created{};
						FString Package=Target.Package;
						if (!E.Opened && E.Key.Num()==2 && E.Key[0]==TEXT("actors") && E.Bindings &&
							FGuid::Parse(ActorId(E.Bindings->TryGetField(E.Key[1])),Created))
						{
							if (const FString* Owner=Members.PackageByFile.Find(E.File)) Package=*Owner;
							const TSharedPtr<FJsonObject>* State=nullptr;
							FString Level;
							if (E.Desired && E.Desired->Type==EJson::Object && E.Desired->AsObject()->TryGetObjectField(TEXT("state"),State) &&
								(*State)->TryGetStringField(TEXT("level"),Level) && !Level.IsEmpty()) Package=MoveTemp(Level);
						}
						Write->Affected.Emplace(Package,Created);
					}
					return true;
				},Issue)) return false;
				Out=MoveTemp(Write); return true;
			}
			bool ObserveShards(const FTarget& Target, IShardWriter& Writer, FIssue& Issue) const override
			{
				HjsonWorkspace::FWorkspaceError Error;
				const bool bRead = ReadEditorWorld(Target.Package, FPackageName::GetLongPackageAssetName(Target.Package),
					[&](UWorld& World){ return ObserveWorld(World,Writer,Target.ProfileId==SceneEditingProfileId,Issue); },Error,true);
				return Error.HasErrors() ? Fail(Issue,Error.GetDiagnostic()) : bRead;
			}
			bool Observe(const FTarget&, FObservation&, FIssue& Issue) const override
			{ Issue = {TEXT("requires_level_shards"), TEXT("Select the level's owned documents.")}; return false; }
			bool Query(const FTarget& Target,const FJsonObject& Request,const TArray<FString>& Key,const FJsonObject* Draft,
				TSharedPtr<FJsonObject>& Result,FIssue& Issue) const override
			{
				FString Root = Target.Package, File = ShardedEntry();
				const TSharedPtr<FJsonObject>* At = nullptr;
				if (Request.TryGetObjectField(TEXT("at"), At))
				{
					(*At)->TryGetStringField(TEXT("file"), File);
					(*At)->TryGetStringField(TEXT("root"), Root);
				}
				else Request.TryGetStringField(TEXT("at"), Root);
				bool Across=false;
				if (Request.TryGetBoolField(TEXT("_across_documents"),Across) && Across && Key.IsEmpty() && QueryAcrossDocuments(Request))
				{
					if (!ActorIndex(Target,Root,Request,Draft,Result,Issue)) return false;
					if (Request.HasField(TEXT("_kind_filter")) || !Result->GetArrayField(TEXT("items")).IsEmpty() ||
						Result->HasField(TEXT("unexamined"))) return true;
					File=ShardedEntry();
					if (Draft)
					{
						const TSharedPtr<FJsonObject>* Entry=nullptr;
						if (!Draft->TryGetObjectField(File,Entry)) return true;
						Draft=Entry->Get();
					}
				}
				if (Draft)
				{
					const TSharedPtr<FJsonObject>* Actors=nullptr;
					if (Target.ProfileId==SceneEditingProfileId && Draft->TryGetObjectField(TEXT("actors"),Actors))
						for (const auto& A : (*Actors)->Values)
						{
							const FString& AFieldName = UaiJson::Name(A.Key);
							if (A.Value->Type!=EJson::Object || (Key.Num()>=2 && AFieldName!=Key[1])) continue;
							const TArray<FString> Prefix{TEXT("actors"),AFieldName};
							if (!CheckSceneOwner(*A.Value->AsObject(),false,Prefix,Issue,&Key)) return false;
							const TSharedPtr<FJsonObject>* Components=nullptr;
							if (A.Value->AsObject()->TryGetObjectField(TEXT("components"),Components))
								for (const auto& C : (*Components)->Values)
								{
									const FString& CFieldName = UaiJson::Name(C.Key);
									if (C.Value->Type!=EJson::Object || (Key.Num()>=4 && Key[2]==TEXT("components") && Key[3]!=CFieldName)) continue;
									auto Path=Prefix; Path.Append({TEXT("components"),CFieldName});
									const auto Component = WithActorDefaultClass(*A.Value->AsObject(), CFieldName, C.Value->AsObject());
									if (!CheckSceneOwner(*Component,true,Path,Issue,&Key)) return false;
								}
						}
					// A pending actor/component has no live instance. Only describe the selected
					// class, using the export policy. Placement still owns the actual defaults.
					const int32 Depth=Key.Num()>=4 && Key[2]==TEXT("components") ? 4 : 2;
					FString Want;
					const bool bComponentList = Key.Num() == 3 && Key[2] == TEXT("components");
					if (Key.Num()>=Depth && Key[0]==TEXT("actors") && (Key.Num()==Depth || bComponentList || Key[Depth]==TEXT("properties") || Key[Depth]==TEXT("state"))
						&& Request.TryGetStringField(TEXT("want"),Want) && Want==TEXT("rules"))
					{
						auto Row=DraftMember(Draft,Key,Depth);
						if (Depth == 4 && (!Row || !Row->HasField(TEXT("class"))))
							if (const auto Actor = DraftMember(Draft, Key, 2))
								Row = WithActorDefaultClass(*Actor, Key[3], Row ? Row : MakeShared<FJsonObject>());
						const auto Selected=Key.IsValidIndex(Depth) && Key[Depth]==TEXT("properties") ? DraftMember(Draft,Key,Depth+3) : nullptr;
						const bool HasDeclaration=Selected && Selected->HasField(TEXT("kind"));
						FString Path;
						if (!HasDeclaration && Row && Row->TryGetStringField(TEXT("class"),Path) && !Path.IsEmpty())
						{
							const bool bComponent=Depth==4;
							UClass* Class=StaticLoadClass(bComponent ? UActorComponent::StaticClass() : AActor::StaticClass(),nullptr,*Path);
							if (Class)
							{
								auto* Prototype=Class->GetDefaultObject();
								if (Key.IsValidIndex(Depth) && Key[Depth] == TEXT("state"))
								{
									// Use the authored value when present, including explicit nulls.
									auto Authored = Row->TryGetField(TEXT("state"));
									auto SelectedState = Authored;
									for (int32 I = Depth + 1; SelectedState && I < Key.Num(); ++I)
										SelectedState = Child(SelectedState, Key[I]);
									if (SelectedState) return PlacementRule(Key, Depth, Authored, false, Result, Issue);
									const auto Example = BuildPlacementStateExample(*Prototype, Key[1], Target.ProfileId == SceneEditingProfileId);
									const auto State = PlacementState(MakeShared<FJsonValueObject>(Example), FLayout{}, nullptr);
									// A null parent is a detach instruction. A default component may
									// have a native parent, so don't include it in a copyable example.
									if (bComponent && (Key.Num() == Depth + 1 || Key.Last() == TEXT("attachment")))
									{
										const TSharedPtr<FJsonObject>* Attachment = nullptr;
										if (State->AsObject()->TryGetObjectField(TEXT("attachment"), Attachment))
										{
											(*Attachment)->RemoveField(TEXT("parent"));
											(*Attachment)->RemoveField(TEXT("socket_name"));
										}
									}
									return PlacementRule(Key, Depth, State, true, Result, Issue);
								}
								if (bComponentList)
								{
									Result = MakeShared<FJsonObject>();
									auto Rule = MakeShared<FJsonObject>();
									Rule->SetStringField(TEXT("prototype"), TEXT("class_defaults"));
									DescribeActorDefaults(*CastChecked<AActor>(Prototype), *Rule);
									Result->SetObjectField(TEXT("rule"), Rule);
									return true;
								}
								UeAgentDetailsAuthoringService::FCapturePolicy Policy;
								Policy.ExcludedProperties=bComponent ? ComponentStructuralProperties(*CastChecked<UActorComponent>(Prototype)) : ActorStructuralProperties();
								Policy.IncludeProperty=[bComponent,bScene=Target.ProfileId==SceneEditingProfileId](const FProperty* Field,const void* Data,const UObject* Owner)
								{
									return IncludeLevelProperty(Field,Data,Owner,bComponent,bScene);
								};
								if (!DescribeMemberProperties(*Prototype,Policy,Request,Key,Depth,Result,Issue,Draft)) return false;
								Result->GetObjectField(TEXT("rule"))->SetStringField(TEXT("prototype"),TEXT("class_defaults"));
								if (Key.Num() == 2)
									DescribeActorDefaults(*CastChecked<AActor>(Prototype), *Result->GetObjectField(TEXT("rule")));
								else if (bComponent && Key.Num()==Depth && Target.ProfileId!=SceneEditingProfileId)
								{
									// Structural state belongs to the native component adapter,
									// not to the editable-property list on its class.
									if (const auto Pcg = UeAgentPcgComponentAuthoring::Read(*CastChecked<UActorComponent>(Prototype)))
									{
										auto State = MakeShared<FJsonObject>();
										State->SetObjectField(TEXT("pcg"), Pcg);
										Result->GetObjectField(TEXT("rule"))->SetObjectField(TEXT("state"), State);
									}
								}
								return true;
							}
						}
					}
					return QueryDocument(Root, File, Request, Key, *Draft, Result, Issue);
				}
				HjsonWorkspace::FWorkspaceError Error;
				const bool bRead = ReadEditorWorld(Target.Package, FPackageName::GetLongPackageAssetName(Target.Package),
					[&](UWorld& World)
					{
						Contract::FDiagnostic Cause;
						if (!RegisterAuthoring(Cause)) return Fail(Issue, Cause);
						const TSharedPtr<FJsonObject>* FileIds=nullptr;
						const bool bActorFile=File!=ShardedEntry() && File!=TEXT("definitions.hjson");
						const bool bBoundFile=Target.Bindings && Target.Bindings->TryGetObjectField(File,FileIds);
						FString NativeId;
						TArray<FGuid> Requested;
						if (bActorFile && Key.Num()>=2 && Key[0]==TEXT("actors") && bBoundFile)
						{
							NativeId=ActorId((*FileIds)->TryGetField(Key[1]));
							FGuid Id;
							if (!FGuid::Parse(NativeId,Id))
							{ Issue={TEXT("unbound_member"),TEXT("This actor has no native binding at the chosen location."),Key}; return false; }
							Requested.Add(Id);
							if (auto* WP=World.GetWorldPartition(); WP && Key.Num()==4 && Key[2]==TEXT("state") && Key[3]==TEXT("level"))
								if (const auto* Desc=WP->GetActorDescInstance(Id))
								{
									FJsonObject State;
									State.SetStringField(TEXT("level"),Desc->GetActorSoftPath().GetLongPackageName());
									return QueryDocument(Root,File,Request,Key,State,Result,Issue,3);
								}
						}
						else if (bBoundFile && bActorFile)
							for (const auto& Pair : (*FileIds)->Values)
							{
								FGuid Id;
								if (FGuid::Parse(ActorId(Pair.Value),Id)) Requested.Add(Id);
							}
						const bool bWorldState=File==ShardedEntry() && !Key.IsEmpty() && Key[0]!=TEXT("levels");
						FLevelPartitionReadScope Partition(World,bWorldState || (bBoundFile && bActorFile) ? &Requested : nullptr);
						FScopedPropertyReadCandidates Candidates;
						const auto Members = Layout(World,Target.Bindings.Get());
						auto Document = MakeShared<FJsonObject>();
						FNativeRead Capture{Members,Target.ProfileId==SceneEditingProfileId};
						if (File == ShardedEntry())
						{
							Document->SetObjectField(TEXT("levels"), Members.Sections);
							Document->SetStringField(TEXT("class"), World.GetWorldSettings()->GetClass()->GetPathName());
							if (!Capture.Owner([&](auto& G, auto& E){ return BuildWorldExportReadRequests(World,G,E); },Document,Issue)) return false;
							return QueryDocument(Root, File, Request, Key, *Document, Result, Issue, 0, World.GetWorldSettings());
						}
						if (Key.IsEmpty() || (Key.Num()==1 && Key[0]==TEXT("actors")))
						{
							auto Actors=MakeShared<FJsonObject>();
							for (const auto& M : Members.Actors) if (M.File==File) Actors->SetObjectField(M.Key,MakeShared<FJsonObject>());
							Document->SetObjectField(TEXT("actors"),Actors);
							return QueryDocument(Root,File,Request,Key,*Document,Result,Issue);
						}
						const FMember* Member = Key.Num() >= 2 && Key[0] == TEXT("actors") ? Members.Actors.FindByPredicate([&](const FMember& M)
						{ return NativeId.IsEmpty() ? M.File == File && M.Key == Key[1] : M.Actor->GetActorGuid().ToString(EGuidFormats::Digits) == NativeId; }) : nullptr;
						if (!Member) { Issue = {TEXT("member_not_found"), TEXT("Select a current bound actor in its level document."), Key}; return false; }
						if (Key.Num() >= 4 && Key[2] == TEXT("components"))
						{
							auto* const* Found = Member->Components.FindByPredicate([&](UActorComponent* C){ return C->GetName() == Key[3]; });
							if (!Found) { Issue = {TEXT("member_not_found"), TEXT("The selected native component is absent."), Key}; return false; }
							auto* C = *Found;
							auto* Scene = Cast<USceneComponent>(C);
							Document->SetStringField(TEXT("class"), C->GetClass()->GetPathName());
							if (!Capture.bSceneEditing)
								if (auto Geometry=ModelingGeometry::Solid::DescribeComponent(*C)) Document->SetObjectField(TEXT("geometry"),Geometry);
							if (!Capture.Owner([&](auto& G, auto& E){ return BuildComponentExportReadRequests(*C,G,E,Capture.bSceneEditing); },Document,Issue,Scene ? Scene->GetAttachParent() : nullptr)) return false;
							return QueryDocument(Root, File, Request, Key, *Document, Result, Issue, 4, C);
						}
						Document->SetStringField(TEXT("class"), Member->Actor->GetClass()->GetPathName());
						auto Components = MakeShared<FJsonObject>();
						for (const auto* C : Member->Components) Components->SetObjectField(C->GetName(), MakeShared<FJsonObject>());
						Document->SetObjectField(TEXT("components"), Components);
						if (!Capture.Owner([&](auto& G, auto& E){ return BuildActorExportReadRequests(*Member->Actor,G,E,Capture.bSceneEditing); },Document,Issue,Member->Actor->GetAttachParentActor())) return false;
						return QueryDocument(Root, File, Request, Key, *Document, Result, Issue, 2, Member->Actor);
					}, Error, false);
				return Error.HasErrors() ? Fail(Issue, Error.GetDiagnostic()) : bRead;
			}
			bool Prepare(const FTarget&,const TSharedRef<FJsonObject>&,TUniquePtr<IPreparedWrite>&,FIssue& Issue) const override
			{ Issue = {TEXT("level_write_unavailable"),TEXT("The selected level requires its native membership editor.")}; return false; }
		};
	}
	void RegisterLevelDraftProvider() { RegisterProvider(MakeShared<FLevelDraft>()); }
bool InspectLevelDraft(UWorld& World,const FString& Directory,TSharedPtr<FJsonObject>& Bundle,Contract::FDiagnostic& Error)
{
	FLevelDraft Provider;
	FTarget Target;
	TArray<FDocumentEdit> Edits;
	FIssue Issue;
	if (ReadDocumentIntents(Directory,World.GetOutermost()->GetName(),Provider,HjsonWorkspace::GetDraftServices(),Target,Edits,Issue)
		&& BuildEdits(World,Target,Edits,Bundle,Issue)) return true;
	Error=Contract::FDiagnostic::Failure(Issue.Code,Issue.Message,TEXT("scene_context"));
	Error.TargetPath=Directory / Issue.File;
	return false;
}
static bool FindActorAddress(const FString& Directory,const AActor& Actor,FString& File,FString& Key)
{
	const FString NativeId=Actor.GetActorGuid().ToString(EGuidFormats::Digits);
	const auto Bindings=WorkspaceBindings.FindRef(Directory);
	if (!Bindings) return false;
	for (const auto& Document : Bindings->Values)
	{
		if (Document.Value->Type!=EJson::Object) continue;
		for (const auto& Entry : Document.Value->AsObject()->Values)
			if (ActorId(Entry.Value)==NativeId)
			{ File=UaiJson::Name(Document.Key); Key=UaiJson::Name(Entry.Key); return true; }
	}
	return false;
}
bool CheckModelingPlacement(AActor& Actor,const FJsonObject& Parameters,Contract::FDiagnostic& Error)
{
	FString Basis;
	if (Parameters.TryGetStringField(TEXT("input_basis"),Basis) && Basis==TEXT("ue")) return true;
	for (const auto& Open : WorkspacePackages)
	{
		FString File,Key;
		if (Open.Value!=Actor.GetWorld()->GetOutermost()->GetName() || !FindActorAddress(Open.Key,Actor,File,Key)) continue;
		TArray<FDocumentEdit> Inputs{{File,{TEXT("actors"),Key,TEXT("state"),TEXT("transform")}}};
		FIssue Issue;
		if (!ReadLocalInputs(Open.Key,File,Inputs,HjsonWorkspace::GetDraftServices(),Issue))
		{
			Error=Contract::FDiagnostic::Failure(Issue.Code,Issue.Message,TEXT("modeling_inputs")); Error.TargetPath=Open.Key / File;
			return false;
		}
		if (Inputs.IsEmpty()) continue;
		Error=Contract::FDiagnostic::Failure(TEXT("modeling_input_conflict"),TEXT("The draft moves a modeling input. Apply that placement first or select input_basis=ue to use its current transform."),TEXT("modeling_inputs"));
		Error.TargetPath=Open.Key / File;
		Error.PropertyPath=FString::Join(Inputs[0].Key,TEXT("/"));
		Error.ExpectedValue=Inputs[0].Opened;
		Error.ActualValue=MakeShared<FJsonValueObject>(BuildTransformState(Actor.GetActorTransform(),ETransformFrame::ActorWorld));
		Error.ProposedValue=Inputs[0].Desired;
		return false;
	}
	return true;
}
void PublishActorImpact(AActor& Actor,const TCHAR* Kind,const TSharedPtr<FJsonObject>& Observation)
{
	if (!Observation || !Actor.GetWorld() || !Actor.GetLevel()) return;
	OnLevelObject(&Actor);
	const FString WorldPackage=Actor.GetWorld()->GetOutermost()->GetName();
	TArray<FString> Directories;
	for (const auto& Root : WorkspacePackages) if (Root.Value==WorldPackage) Directories.Add(Root.Key);
	TArray<TSharedPtr<FJsonValue>> Results;
	for (const FString& Directory : Directories)
	{
		auto Request=MakeShared<FJsonObject>(); Request->SetStringField(TEXT("at"),Directory);
		auto Opened=AssetEdit::Execute(TEXT("asset.open"),*Request,HjsonWorkspace::GetDraftServices());
		auto Impact=MakeShared<FJsonObject>();
		Impact->SetStringField(TEXT("change"),Kind);
		Impact->SetBoolField(TEXT("saved"),!Actor.GetLevel()->GetOutermost()->IsDirty());
		auto Location=MakeShared<FJsonObject>(); Location->SetStringField(TEXT("root"),Directory);
		if (!Opened->HasField(TEXT("issues")))
		{
			FString File,Key;
			if (FindActorAddress(Directory,Actor,File,Key))
			{
				Location->SetStringField(TEXT("file"),File);
				Location->SetArrayField(TEXT("key"),{MakeShared<FJsonValueString>(TEXT("actors")),MakeShared<FJsonValueString>(Key)});
			}
		}
		else Impact->SetField(TEXT("issues"),Opened->TryGetField(TEXT("issues")));
		Impact->SetObjectField(TEXT("at"),Location);
		Results.Add(MakeShared<FJsonValueObject>(Impact));
	}
	if (!Results.IsEmpty()) Observation->SetArrayField(TEXT("drafts"),MoveTemp(Results));
}
	void UnregisterLevelDraftProvider() { EndWatching(); UnregisterProvider(TEXT("level")); }
}
