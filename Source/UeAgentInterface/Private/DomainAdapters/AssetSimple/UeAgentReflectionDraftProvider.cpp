#include "DomainAdapters/AssetSimple/UeAgentReflectionDraftProvider.h"
#include "UeAgentAssetSearchText.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "DomainAdapters/AssetSimple/UeAgentRenderTargetEdit.h"
#include "UeAgentJsonFields.h"
#include "DomainAdapters/AssetSimple/UeAgentReflectionAssetHjson.h"
#include "DomainAdapters/AssetSimple/UeAgentReflectionProfileDocuments.h"
#include "Utilities/AuthoringCore/UeAgentDraftFactoryDeclaration.h"
#include "AssetToolsModule.h"
#include "Core/HjsonWorkspace/UeAgentDraftServices.h"
#include "Factories/Factory.h"

#include "Composition/HjsonImport/UeAgentReflectedObjectRecord.h"
#include "Core/ContentDiscovery/UeAgentNameDiscoveryProjection.h"
#include "Core/HjsonWorkspace/UeAgentAuthoringComposition.h"
#include "Core/HjsonWorkspace/UeAgentSemanticWorkspaceIO.h"
#include "Domains/Reflection/Authoring/UeAgentReflectionAuthoringApplyProvider.h"
#include "Domains/Reflection/Authoring/UeAgentConfiguredPhysicsSeed.h"
#include "Domains/Deformer/Authoring/UeAgentOptimusGraphDocument.h"
#include "Domains/StateTree/Authoring/UeAgentStateTreeFactorySeed.h"
#include "Curves/CurveBase.h"
#include "Domains/Reflection/Authoring/UeAgentReflectionAuthoringAssets.h"
#include "Domains/Reflection/Authoring/UeAgentReflectionAuthoringDescriptors.h"
#include "Domains/Reflection/Authoring/UeAgentReflectionAuthoringRegistration.h"
#include "QueryOwners/AssetSimple/UeAgentAssetSimpleQueryBoundary.h"
#include "UeAgentAssetEdit.h"
#include "UeAgentDraftProperties.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringNativeDefaults.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringReflectionDescriptors.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringTypeDescriptors.h"
#include "Utilities/AuthoringCore/UeAgentDraftFieldRule.h"
#include "Utilities/AuthoringObjectApply/UeAgentOwnedObjectCreation.h"
#include "Utilities/UeAgentUObjectProperties.h"
#include "UObject/StructOnScope.h"
#include "Misc/PackageName.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

namespace UE::UAI::DomainAdapters::AssetSimple
{
	using namespace AssetEdit;
	using namespace UeAgentReflectionAuthoring;
	namespace
	{
		bool FromNative(const Contract::FDiagnostic& Error, FIssue& Issue)
		{
			return NativeDraftError(Issue, Error);
		}

		UeAgentDetailsAuthoringService::FCapturePolicy FieldPolicy(const FProfile& Profile, const TSet<FName>* Names = nullptr)
		{
			UeAgentDetailsAuthoringService::FCapturePolicy Policy;
			Policy.ExcludedProperties = Profile.ExcludedRootProperties;
			Policy.AuthorizeProperty = [&Profile](const FProperty* Property) { return Profile.AuthorizesProperty(Property); };
			if (Profile.IncludeProperty || Names)
				Policy.IncludeProperty = [&Profile,Names](const FProperty* P, const void*, const UObject*)
				{ return (!Names || Names->Contains(P->GetFName())) && (!Profile.IncludeProperty || Profile.IncludeProperty(P)); };
			return Policy;
		}

		bool IsStandaloneCurve(const FProfile& Profile)
		{
			return Profile.TypeId == TEXT("curve_float") || Profile.TypeId == TEXT("curve_linear_color") || Profile.TypeId == TEXT("curve_vector");
		}
		UObject* OpenNative(const FProfile& Profile, const FTarget& Target,
			UeAgentAuthoringNativeDefaults::FScratchScope& Scratch, Contract::FDiagnostic& Error)
		{
			if (!RegisterAuthoring(Error)) return nullptr;
			if (!Target.Create) return LoadAsset(Profile, Target.Package, Error);
			auto* Package = Scratch.CreateScratchPackage(Error);
			if (!Package) return nullptr;
			const TSharedPtr<FJsonObject>* Inputs=nullptr;
			FString ClassPath;
			UClass* RequestedClass=nullptr;
			if (Target.Create->TryGetObjectField(TEXT("inputs"),Inputs) && (*Inputs)->TryGetStringField(TEXT("class"),ClassPath))
			{
				RequestedClass=FSoftClassPath(ClassPath).TryLoadClass<UObject>();
				if (!RequestedClass)
				{
					Error=Contract::FDiagnostic::Failure(TEXT("factory_class_missing"),TEXT("The selected factory class could not be loaded."),TEXT("asset_create"));
					return nullptr;
				}
			}
			UObject* Seed=nullptr;
			if (Profile.TypeId==TEXT("deformer_graph"))
			{
				FJsonObject Empty;
				Seed=UeAgentDeformerAuthoring::GraphDocument::CreateSeed(*Package,Inputs ? **Inputs : Empty,NAME_None,RF_Transactional,Error);
			}
			else if (Profile.TypeId==TEXT("physics_asset"))
			{
				FJsonObject Empty;
				Seed=CreatePhysicsSeed(*Package,Inputs ? **Inputs : Empty,NAME_None,RF_Transactional,Error);
			}
			else if (Profile.TypeId == TEXT("state_tree"))
			{
				FJsonObject Empty;
				Seed = UeAgentStateTreeAuthoring::CreateConfiguredSeed(*Package,Inputs ? **Inputs : Empty,NAME_None,RF_Transactional,Error);
			}
			else if (IsStandaloneCurve(Profile) && !RequestedClass && Target.Create->GetStringField(TEXT("type")) != Profile.DisplayName)
			{
				Error=Contract::FDiagnostic::Failure(TEXT("missing_creation_input"),TEXT("Choose a concrete curve type in create.inputs.class."),TEXT("asset_create"));
				return nullptr;
			}
			else Seed=CreateFactorySeed(Profile,Package,NAME_None,RF_Transactional,Error,RequestedClass);
			return Seed && Scratch.AdoptObjectFromScratchPackage(Seed, Error) ? Seed : nullptr;
		}


		// Match the captured public row to the actual native array slot, then keep the
		// human-readable key of any surviving native member, including after reorder.
		TSharedPtr<FJsonObject> BindOwnedArrays(const UObject& Object, const FTarget& Target, FJsonObject& Rows)
		{
			auto Result = MakeShared<FJsonObject>();
			for (const auto& Group : Rows.Values) for (const auto& P : Group.Value->AsObject()->Values)
			{
				const auto* Array = FindFProperty<FArrayProperty>(Object.GetClass(),FName(*P.Key));
				const auto* Ref = Array ? CastField<FObjectPropertyBase>(Array->Inner) : nullptr;
				const TArray<TSharedPtr<FJsonValue>>* Entries = nullptr;
				if (!Ref || !P.Value->AsObject()->TryGetArrayField(TEXT("value"),Entries) || Entries->IsEmpty()) continue;
				FScriptArrayHelper Native(Array,Array->ContainerPtrToValuePtr<void>(&Object));
				if (Native.Num() != Entries->Num()) continue;
				const TSharedPtr<FJsonObject>* Prior = nullptr;
				if (Target.Bindings) Target.Bindings->TryGetObjectField(P.Key, Prior);
				TMap<FString,FString> ByPath;
				TSet<FString> Used;
				if (Prior) for (const auto& Member : (*Prior)->Values)
				{
					const FString& MemberName = UaiJson::Name(Member.Key);
					FString Path;
					if (Member.Value->Type == EJson::Object && Member.Value->AsObject()->TryGetStringField(TEXT("path"),Path))
					{ ByPath.Add(Path,MemberName); Used.Add(MemberName); }
				}
				auto Bindings = MakeShared<FJsonObject>();
				for (int32 I = 0; I < Native.Num(); ++I)
				{
					const auto& E = (*Entries)[I];
					const TSharedPtr<FJsonObject>* Owned = nullptr;
					FString Raw;
					const UObject* O = Ref->GetObjectPropertyValue(Native.GetRawPtr(I));
					if (!O || !O->IsIn(&Object) || E->Type != EJson::Object || !E->AsObject()->TryGetObjectField(TEXT("owned_object"),Owned)
						|| !(*Owned)->TryGetStringField(TEXT("instance"),Raw)) continue;
					const FString Path = O->GetPathName(&Object);
					FString Key = ByPath.FindRef(Path);
					if (Key.IsEmpty())
					{
						Key = Raw;
						for (int32 Num = 2; Used.Contains(Key); ++Num) Key = Raw + TEXT("#") + FString::FromInt(Num);
					}
					Used.Add(Key);
					auto B = MakeShared<FJsonObject>();
					B->SetStringField(TEXT("path"),Path);
					B->SetStringField(TEXT("class"),O->GetClass()->GetPathName());
					if (Raw != Key) B->SetStringField(TEXT("projection"),Raw);
					Bindings->SetObjectField(Key,B);
					(*Owned)->SetStringField(TEXT("instance"),Key);
				}
				if (!Bindings->Values.IsEmpty()) Result->SetObjectField(P.Key, Bindings);
			}
			return Result;
		}

		void RestoreNativeKeys(const FTarget& Target, FJsonObject& Rows)
		{
			if (!Target.Bindings) return;
			for (const auto& Group : Rows.Values) for (const auto& P : Group.Value->AsObject()->Values)
			{
				const TSharedPtr<FJsonObject>* Bindings = nullptr;
				const TArray<TSharedPtr<FJsonValue>>* Items = nullptr;
				if (!Target.Bindings->TryGetObjectField(P.Key, Bindings) || !P.Value->AsObject()->TryGetArrayField(TEXT("value"), Items)) continue;
				for (const auto& Item : *Items)
				{
					const TSharedPtr<FJsonObject>* Owned = nullptr;
					const TSharedPtr<FJsonObject>* B = nullptr;
					FString Key, Projection;
					if (Item->Type == EJson::Object && Item->AsObject()->TryGetObjectField(TEXT("owned_object"),Owned) &&
						(*Owned)->TryGetStringField(TEXT("instance"), Key) && (*Bindings)->TryGetObjectField(Key,B) &&
						(*B)->TryGetStringField(TEXT("projection"),Projection)) (*Owned)->SetStringField(TEXT("instance"), Projection);
				}
			}
		}



		TSharedRef<FJsonObject> FieldAt(const FJsonObject& Request, const FString& Target, const TArray<FString>& Keys)
		{
			auto At = MakeShared<FJsonObject>();
			const TSharedPtr<FJsonObject>* Selected = nullptr;
			FString Root = Target;
			if (Request.TryGetObjectField(TEXT("at"), Selected)) (*Selected)->TryGetStringField(TEXT("root"), Root);
			else Request.TryGetStringField(TEXT("at"), Root);
			At->SetStringField(TEXT("root"), Root);
			At->SetStringField(TEXT("file"), TEXT("properties.hjson"));
			TArray<TSharedPtr<FJsonValue>> Key;
			for (const FString& Name : Keys) Key.Add(MakeShared<FJsonValueString>(Name));
			At->SetArrayField(TEXT("key"), MoveTemp(Key));
			return At;
		}

		class FReflectionProvider final : public IRootProvider
		{
		public:
			explicit FReflectionProvider(const FProfile& InProfile,FString InRoot={}) : Profile(InProfile),RootClass(MoveTemp(InRoot)) {}
			FString TypeId() const override { return Profile.TypeId; }
			bool IsFallback() const override { return Profile.bFallbackDomain; }
			bool Supports(const UClass& Class) const override
			{
				if (Profile.AcceptsConcreteClass) return Profile.AcceptsConcreteClass(&Class);
				if (OffersClass()) return Class.IsChildOf(FSoftClassPath(Profile.AssetClassPath).TryLoadClass<UObject>());
				return Class.GetPathName()==(RootClass.IsEmpty() ? Profile.AssetClassPath : RootClass);
			}
			bool OffersClass() const {return Profile.TypeId==TEXT("physical_material") || Profile.TypeId==TEXT("input_mapping_context");}
			TArray<TSharedPtr<FJsonValue>> CreationInputs() const override
			{
				if (Profile.TypeId == TEXT("state_tree") || IsStandaloneCurve(Profile))
				{
					const bool bSchema = Profile.TypeId == TEXT("state_tree");
					auto Need = MakeShared<FJsonObject>();
					Need->SetArrayField(TEXT("key"),{MakeShared<FJsonValueString>(TEXT("inputs")),MakeShared<FJsonValueString>(bSchema ? TEXT("schema") : TEXT("class"))});
					Need->SetStringField(TEXT("type"),bSchema ? TEXT("StateTreeSchema") : TEXT("CurveBase"));
					Need->SetStringField(TEXT("reason"),bSchema ? TEXT("Choose the native StateTree schema.") : TEXT("Choose a concrete curve class."));
					if (bSchema)
					{
						TArray<TSharedPtr<FJsonValue>> Values;
						for (const FString& Path:UeAgentStateTreeAuthoring::LoadedSchemaChoices())
							Values.Add(MakeShared<FJsonValueString>(Path));
						if (!Values.IsEmpty()) Need->SetArrayField(TEXT("values"),MoveTemp(Values));
					}
					if (!bSchema) Need->SetArrayField(TEXT("values"),{MakeShared<FJsonValueString>(TEXT("/Script/Engine.CurveFloat")),MakeShared<FJsonValueString>(TEXT("/Script/Engine.CurveVector")),MakeShared<FJsonValueString>(TEXT("/Script/Engine.CurveLinearColor"))});
					return {MakeShared<FJsonValueObject>(Need)};
				}
				if (Profile.TypeId!=TEXT("physics_asset") && Profile.TypeId!=TEXT("deformer_graph")) return {};
				auto Need=MakeShared<FJsonObject>();
				Need->SetArrayField(TEXT("key"),{MakeShared<FJsonValueString>(TEXT("inputs")),MakeShared<FJsonValueString>(TEXT("skeletal_mesh"))});
				Need->SetStringField(TEXT("type"),TEXT("SkeletalMesh"));
				Need->SetStringField(TEXT("reason"),Profile.TypeId==TEXT("physics_asset") ? TEXT("Choose the mesh from which Unreal generates the bodies and constraints.") : TEXT("Choose the skeletal mesh for the Optimus Deformer."));
				return {MakeShared<FJsonValueObject>(Need)};
			}
			TSharedPtr<IDraftDeclaration> Declare(const FTarget& Target,FIssue& Issue) const override
			{
				auto Seed=MakeShared<FDraftFactoryDeclaration>();Contract::FDiagnostic Error;
				Seed->Seed=OpenNative(Profile,Target,Seed->Scope,Error);
				if (!Seed->Seed) {FromNative(Error,Issue);return nullptr;}
				return Seed;
			}

			TSharedPtr<FJsonObject> CreationCandidate(const FString&) const override
			{
				using namespace QueryOwners::AssetSimple;
				if (!Profile.bAllowCreate || Profile.CreateClassPath.IsEmpty()) return nullptr;
				static uint64 LastFrame=MAX_uint64;
				static TMap<FString,TSharedPtr<FJsonObject>> Menu;
				if (LastFrame!=GFrameCounter)
				{
					LastFrame=GFrameCounter;Menu.Reset();
					FAssetFactoryCandidateQueryResult Catalog;Contract::FDiagnostic Error;
					if (!TryQueryAssetFactoryCandidates(TEXT("asset.object.create"),{},Catalog,Error)) return nullptr;
					TSet<FString> Ready;
					for (const auto& Candidate:Catalog.Candidates) if (Candidate.bGenericReady) Ready.Add(Candidate.SupportedClassPath);
					// These native folder factories create an asset without references
					// or external generation. Their optional subclass is checked below.
					Ready.Append({TEXT("/Script/Engine.HLODLayer"),TEXT("/Script/PhysicsCore.PhysicalMaterial"),TEXT("/Script/EnhancedInput.InputMappingContext"),TEXT("/Script/Engine.PhysicsAsset"),
						TEXT("/Script/OptimusCore.OptimusDeformer"),TEXT("/Script/AIModule.BehaviorTree"),TEXT("/Script/AIModule.BlackboardData"),TEXT("/Script/AIModule.EnvQuery"),TEXT("/Script/StateTreeModule.StateTree"),
						TEXT("/Script/SmartObjectsModule.SmartObjectDefinition"),TEXT("/Script/LevelSequence.LevelSequence"),TEXT("/Script/Engine.TextureRenderTarget2D"),TEXT("/Script/Engine.CurveBase"),
						TEXT("/Script/Engine.MeshDeformerCollection")});
					for (UFactory* Factory:HjsonWorkspace::FScopedDraftFactories::Enumerate(FAssetToolsModule::GetModule().Get()))
					{
						if (!Factory || !Factory->GetSupportedClass() || !Factory->CanCreateNew() || !Factory->ShouldShowInNewMenu()) continue;
						const FString Class=Factory->GetSupportedClass()->GetPathName();
						if (!Ready.Contains(Class)) continue;
						if (Menu.Contains(Class)) {Menu.Add(Class,nullptr);continue;}
						auto Result=MakeShared<FJsonObject>();
						Result->SetStringField(TEXT("type"),Factory->GetDisplayName().ToString());
						Result->SetStringField(TEXT("_factory"),Factory->GetClass()->GetPathName());
						Menu.Add(Class,Result);
					}
				}
				return Menu.FindRef(IsStandaloneCurve(Profile) ? UCurveBase::StaticClass()->GetPathName() : Profile.CreateClassPath);
			}

			bool MatchesCreation(const FJsonObject& Create) const override
			{
				FString Type;
				const TSharedPtr<FJsonObject>* Inputs=nullptr;
				if (!Create.TryGetStringField(TEXT("type"),Type)) return false;
				if (Create.HasField(TEXT("inputs")))
				{
					if (!Create.TryGetObjectField(TEXT("inputs"),Inputs) || (*Inputs)->Values.Num()!=1) return false;
					if (Profile.TypeId==TEXT("physics_asset") || Profile.TypeId==TEXT("deformer_graph")) {if (!(*Inputs)->HasTypedField<EJson::String>(TEXT("skeletal_mesh"))) return false;}
					else if (Profile.TypeId==TEXT("state_tree")) {if (!(*Inputs)->HasTypedField<EJson::String>(TEXT("schema"))) return false;}
					else if (IsStandaloneCurve(Profile))
					{
						FString Class;
						if (!(*Inputs)->TryGetStringField(TEXT("class"), Class) || Class != Profile.AssetClassPath) return false;
					}
					else if (!OffersClass() || !(*Inputs)->HasTypedField<EJson::String>(TEXT("class"))) return false;
				}
				const auto Factory=CreationCandidate({});
				if (!Factory || (Type!=Profile.DisplayName && Type!=Factory->GetStringField(TEXT("type")) && !(IsStandaloneCurve(Profile) && Type==TEXT("Curve")))) return false;
				if (IsStandaloneCurve(Profile) && !Inputs && Type!=Profile.DisplayName && Profile.TypeId!=TEXT("curve_float")) return false;
				const TSharedPtr<FJsonObject>* Selected=nullptr;
				FString SelectedFactory;
				return !Create.TryGetObjectField(TEXT("select"), Selected)
					|| ((*Selected)->TryGetStringField(TEXT("factory"), SelectedFactory) && SelectedFactory == Factory->GetStringField(TEXT("_factory")));
			}

			bool Observe(const FTarget& Target, FObservation& Out, FIssue& Issue) const override
			{
				return ObserveProperties(Target, nullptr, Out, Issue);
			}

			bool ObserveFields(const FTarget& Target, const TSet<FName>& Names, FObservation& Out, FIssue& Issue) const override
			{
				return ObserveProperties(Target, &Names, Out, Issue);
			}

			bool ObserveProperties(const FTarget& Target, const TSet<FName>* Names, FObservation& Out, FIssue& Issue) const
			{
				UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
				Contract::FDiagnostic Error;
				auto* Object = OpenNative(Profile, Target, Scratch, Error);
				if (!Object) return FromNative(Error, Issue);
				const double Started = FPlatformTime::Seconds();
				UeAgentAuthoringState::FStateSnapshot Snapshot;
				auto Policy = FieldPolicy(Profile,Names);
				if (!UeAgentDetailsAuthoringService::CaptureObjectSnapshot(Object, Policy, Snapshot, Error))
					return FromNative(Error, Issue);
				const double Observed = FPlatformTime::Seconds();
				HjsonWorkspace::FWorkspaceError WorkspaceError;
				TSharedPtr<FJsonObject> Properties;
				if (!HjsonWorkspace::TryProjectReflectedRecord(Snapshot, Properties, Out.Definitions, WorkspaceError, true))
					return FromNative(WorkspaceError.GetDiagnostic(), Issue);
				Out.Properties = PropertyRows(*Properties, TEXT("type"), TEXT("kind"));
				Out.NativeBindings = BindOwnedArrays(*Object,Target,*Out.Properties);
				Out.FieldContracts=MakeShared<FJsonObject>();
				for (const auto& Group:Out.Properties->Values)
				for (const auto& Entry:Group.Value->AsObject()->Values)
				{
					const FString& Name=UaiJson::Name(Entry.Key);
					const auto* Field=FindFProperty<FProperty>(Object->GetClass(),*Name);
					if (!Field || !Field->GetOwnerStruct()) continue;
					auto Facts=MakeShared<FJsonObject>();
					Facts->SetStringField(TEXT("owner"),Field->GetOwnerStruct()->GetPathName());
					FString T, Inner;
					T=Field->GetCPPType(&Inner);
					Facts->SetStringField(TEXT("type"),T+Inner);
					for (const TCHAR* Id:{TEXT("Units"),TEXT("ForceUnits"),TEXT("EditCondition")})
						if (Field->HasMetaData(Id)) Facts->SetStringField(Id,Field->GetMetaData(Id));
					const UEnum* Enum=nullptr;
					if (const auto* EnumProp=CastField<FEnumProperty>(Field)) Enum=EnumProp->GetEnum();
					else if (const auto* Byte=CastField<FByteProperty>(Field)) Enum=Byte->Enum;
					if (Enum) Facts->SetStringField(TEXT("enum"),Enum->GetPathName());
					Out.FieldContracts->SetObjectField(Name,Facts);
				}
				auto Shared = MakeShared<FJsonObject>();
				for (const auto& Definition : Out.Definitions->Values)
				{
					const TSharedPtr<FJsonObject>* Declaration = nullptr;
					FString Type;
					if (Definition.Value->AsObject()->TryGetObjectField(TEXT("type"), Declaration)
						&& (*Declaration)->TryGetStringField(TEXT("enum_path"), Type))
						Shared->SetField(Type, Definition.Value);
				}
				// A selected field capture does not replace the other fields' shared declarations.
				Out.Definitions = Names ? nullptr : TSharedPtr<FJsonObject>(Shared);
				UE_LOG(LogTemp, Display, TEXT("Asset edit reflection type=%s field_candidates=%d snapshot_entries=%d native_read=%.6fs layout=%.6fs"),
					*Profile.TypeId, Names ? Names->Num() : -1, Snapshot.Num(), Observed - Started, FPlatformTime::Seconds() - Observed);
				return true;
			}

			bool Prepare(const FTarget& Target, const TSharedRef<FJsonObject>& Changes, TUniquePtr<IPreparedWrite>& Out, FIssue& Issue) const override
			{
				UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
				Contract::FDiagnostic Error;
				auto* Object = OpenNative(Profile, Target, Scratch, Error);
				if (!Object) return FromNative(Error, Issue);
				auto Write = MakeUnique<FReflectionDraftWrite>();
				Write->Request.TypeId = Profile.TypeId;
				Write->Request.AssetPath = Target.Package;
				const TSharedPtr<FJsonObject>* Inputs=nullptr;
				if (Target.Create && Target.Create->TryGetObjectField(TEXT("inputs"),Inputs))
				{
					(*Inputs)->TryGetStringField(TEXT("class"),Write->Request.ClassPath);
					if (Profile.TypeId==TEXT("physics_asset") || Profile.TypeId==TEXT("state_tree") || Profile.TypeId==TEXT("deformer_graph"))
					{
						Write->Request.ProviderExtension=MakeShared<FJsonObject>();
						Write->Request.ProviderExtension->SetObjectField(TEXT("factory_inputs"),*Inputs);
					}
				}
				Write->Request.Operation = Target.Create ? UeAgentApplyInputContract::EOperation::Create : UeAgentApplyInputContract::EOperation::Update;
				Write->Request.bSave = true;
				Write->Request.bCompactValues = true;
				Write->Request.bEmitEditorNotifications = true;
				if (!Changes->Values.IsEmpty())
				{
					UeAgentAuthoringObjectApply::FPreparedApply Prepared;
					auto Rows = PropertyRows(*Changes, TEXT("kind"), TEXT("type"));
					RestoreNativeKeys(Target,*Rows);
					TSet<FName> Names;
					for (const auto& G : Changes->Values) for (const auto& P : G.Value->AsObject()->Values) Names.Add(FName(*P.Key));
					if (!Composition::HjsonImport::PrepareReflectedObjectRecord(*Object, FieldPolicy(Profile,&Names),Rows, Prepared, Error))
					{
						FromNative(Error, Issue);
						const auto& Cause = Error.Diagnostics.IsEmpty() ? Error : Error.Diagnostics[0];
						for (const auto& Group : Changes->Values)
						{
							const auto Fields = Group.Value->AsObject();
							for (const auto& Field : Fields->Values)
							{
								const FString& FieldName = UaiJson::Name(Field.Key);
								if (Cause.PropertyPath == FieldName || Cause.Source.JsonPath.Contains(TEXT("/") + FieldName + TEXT("/"))
									|| (Changes->Values.Num() == 1 && Fields->Values.Num() == 1))
								{ Issue.Key = {UaiJson::Name(Group.Key), FieldName, TEXT("value")}; break; }
							}
						}
						return false;
					}
					Write->Request.Properties = Prepared.GetResolvedPropertyDescriptors();
				}
				Out = MoveTemp(Write);
				return true;
			}

			bool Query(const FTarget& Target, const FJsonObject& Request, const TArray<FString>& Key,
				const FJsonObject* Draft, TSharedPtr<FJsonObject>& Result, FIssue& Issue) const override
			{
				UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
				Contract::FDiagnostic Error;
				FString Want = TEXT("existing"), Text;
				Request.TryGetStringField(TEXT("want"), Want);
				Request.TryGetStringField(TEXT("text"), Text);
				const UE::UAI::FAssetSearchText SearchText(Text);
				Result = MakeShared<FJsonObject>();
				TArray<TSharedPtr<FJsonValue>> Items;
				if (Want == TEXT("existing"))
				{
					FObservation Observation;
					if (!Draft)
					{
						TSet<FName> Fields;
						if (Key.Num()>=2) Fields.Add(FName(*Key[1]));
						if (Fields.IsEmpty() ? !Observe(Target,Observation,Issue) : !ObserveFields(Target,Fields,Observation,Issue)) return false;
					}
					const auto* Rows = Draft ? Draft : Observation.Properties.Get();
					for (const auto& Group : Rows->Values)
					{
						const FString& GroupName = UaiJson::Name(Group.Key);
						if (Group.Value->Type != EJson::Object || (Key.Num() && GroupName != Key[0])) continue;
						for (const auto& Field : Group.Value->AsObject()->Values)
						{
							const FString& FieldName = UaiJson::Name(Field.Key);
							if (!SearchText.Matches(FieldName) || (Key.Num() > 1 && FieldName != Key[1])) continue;
							auto Item = MakeShared<FJsonObject>();
							Item->SetStringField(TEXT("_category"),GroupName);
							Item->SetStringField(TEXT("_kind"),TEXT("field"));
							Item->SetObjectField(TEXT("at"), FieldAt(Request, Target.Package, {GroupName, FieldName}));
							Items.Add(MakeShared<FJsonValueObject>(Item));
						}
					}
					Result->SetArrayField(TEXT("items"), MoveTemp(Items));
					return true;
				}
				if (Draft && Want==TEXT("relations") && Key.Num()>=2)
				{
					const TSharedPtr<FJsonObject>* Group=nullptr; const TSharedPtr<FJsonObject>* Field=nullptr;
					if (!Draft->TryGetObjectField(Key[0],Group) || !(*Group)->TryGetObjectField(Key[1],Field))
					{ Issue={TEXT("field_not_found"),TEXT("Select a field present in this draft."),Key}; return false; }
					auto FieldValue=(*Field)->TryGetField(TEXT("value"));
					const auto Add=[&](const TSharedPtr<FJsonValue>& V,int32 Index){
						if (!V || V->Type==EJson::Null) return;
						auto At=MakeShared<FJsonObject>(),Item=MakeShared<FJsonObject>();
						const TSharedPtr<FJsonObject>* Owned=nullptr;
						if (V->Type==EJson::Object && V->AsObject()->TryGetObjectField(TEXT("owned_object"),Owned))
						{
							FString Name;
							if (!(*Owned)->TryGetStringField(TEXT("instance"),Name)) (*Owned)->TryGetStringField(TEXT("name"),Name);
							if (!SearchText.Matches(Name)) return;
							At=FieldAt(Request,Target.Package,{Key[0],Key[1],TEXT("value")});
							if (Index!=INDEX_NONE) {auto Path=At->GetArrayField(TEXT("key")); Path.Add(MakeShared<FJsonValueNumber>(Index)); At->SetArrayField(TEXT("key"),Path);}
							Item->SetStringField(TEXT("via"),TEXT("owns"));
						}
						else if (V->Type==EJson::String && FPackageName::IsValidObjectPath(V->AsString()) && SearchText.Matches(V->AsString()))
						{ At->SetStringField(TEXT("root"),V->AsString()); Item->SetStringField(TEXT("via"),TEXT("uses")); }
						else return;
						Item->SetObjectField(TEXT("at"),At); Items.Add(MakeShared<FJsonValueObject>(Item));
					};
					if (FieldValue && FieldValue->Type==EJson::Array)
						for (int32 I=0;I<FieldValue->AsArray().Num();++I) { if (Key.Num()<4 || Key[3]==FString::FromInt(I)) Add(FieldValue->AsArray()[I],I); }
					else Add(FieldValue,INDEX_NONE);
					Result->SetArrayField(TEXT("items"),Items); return true;
				}
				auto* Object=OpenNative(Profile,Target,Scratch,Error);
				if (!Object) return FromNative(Error,Issue);
				auto* Property = Key.Num() >= 2 ? FindFProperty<FProperty>(Object->GetClass(), FName(*Key[1])) : nullptr;
				if (Property && Want == TEXT("relations"))
				{
					const auto* Array = CastField<FArrayProperty>(Property);
					const auto* Reference = Array ? CastField<FObjectPropertyBase>(Array->Inner) : CastField<FObjectPropertyBase>(Property);
					if (!Reference)
					{
						Issue = {TEXT("unsupported_relation"), TEXT("This field has no native object reference or object array."), Key};
						return false;
					}
					const auto Add = [&](const void* Storage, int32 Index)
					{
						UObject* Member = Reference->GetObjectPropertyValue(Storage);
						if (!Member) return;
						const bool bOwned = Member->GetOuter() == Object;
						if (!SearchText.MatchesAny({Member->GetName(),Member->GetClass()->GetName()})) return;
						auto Item = MakeShared<FJsonObject>();
						Item->SetStringField(TEXT("via"), bOwned ? TEXT("owns") : TEXT("uses"));
						if (bOwned)
						{
							auto At = FieldAt(Request, Target.Package, {Key[0], Key[1], TEXT("value")});
							if (Index != INDEX_NONE)
							{
								auto Path = At->GetArrayField(TEXT("key"));
								Path.Add(MakeShared<FJsonValueNumber>(Index));
								At->SetArrayField(TEXT("key"), MoveTemp(Path));
							}
							Item->SetObjectField(TEXT("at"), At);
						}
						else
						{
							auto At = MakeShared<FJsonObject>();
							At->SetStringField(TEXT("root"), Member->GetPathName());
							Item->SetObjectField(TEXT("at"), At);
						}
						Item->SetStringField(TEXT("why"), Member->GetClass()->GetName() + TEXT(" ") + Member->GetName());
						Items.Add(MakeShared<FJsonValueObject>(Item));
					};
					const void* Storage = Property->ContainerPtrToValuePtr<void>(Object);
					if (Array)
					{
						FScriptArrayHelper Entries(Array, Storage);
						for (int32 I = 0; I < Entries.Num(); ++I) Add(Entries.GetRawPtr(I), I);
					}
					else Add(Storage, INDEX_NONE);
					Result->SetArrayField(TEXT("items"), MoveTemp(Items));
					return true;
				}
				if (!Property || (Want != TEXT("addable") && Want != TEXT("rules")))
				{ Issue = {TEXT("unsupported_query"), TEXT("Choose a reflected field for its rules or addable members."), Key}; return false; }
				if (Want == TEXT("rules"))
				{
					const TSharedPtr<FJsonObject>* Group = nullptr;
					const TSharedPtr<FJsonObject>* Row = nullptr;
					FObservation Current;
					if (!Draft)
					{
						if (!ObserveFields(Target,{FName(*Key[1])},Current,Issue)) return false;
						Draft = Current.Properties.Get();
					}
					if (!Draft || !Draft->TryGetObjectField(Key[0], Group) || !(*Group)->TryGetObjectField(Key[1], Row))
					{ Issue = {TEXT("field_not_found"), TEXT("The selected native declaration has no field at this location."), Key}; return false; }
					if (Key.Num()>3) return QueryElement(*Object,*Property,**Row,Request,Key,Draft!=Current.Properties.Get(),Target,Result,Issue);
					auto Rule = ReflectedFieldRule(*Property, **Row, UeAgentAuthoringReflection::IsEditableProperty(Property, Object) || Profile.AuthorizesProperty(Property),
						{Object->GetClass(),Draft,Object,&Request,&Key,Draft != Current.Properties.Get()});
					if (Current.Properties && Profile.TypeId==TEXT("render_target") &&
						(Key[1]==TEXT("SizeX") || Key[1]==TEXT("SizeY") || Key[1]==TEXT("RenderTargetFormat")))
						UE::UAI::RenderTargetEdit::Inspect(*Object,*Rule);
					Result->SetObjectField(TEXT("rule"), Rule);
					return true;
				}
				const auto* Array = CastField<FArrayProperty>(Property);
				const auto* Struct = Array ? CastField<FStructProperty>(Array->Inner) : nullptr;
				if (Struct)
				{
					const FString Name = Struct->Struct->GetName();
					if (SearchText.MatchesAny({Name,Struct->Struct->GetDisplayNameText().ToString()}))
					{
						auto Item = MakeShared<FJsonObject>();
						bool bTemplate = false;
						Request.TryGetBoolField(TEXT("template"), bTemplate);
						if (bTemplate)
						{
							FStructOnScope Default(Struct->Struct);
							UeAgentUObjectProperties::FExportOptions Options;
							Options.Profile = UeAgentUObjectProperties::EExportProfile::Authoring;
							Item->SetObjectField(TEXT("into"), FieldAt(Request, Target.Package, {Key[0], Key[1], TEXT("value")}));
							Item->SetField(TEXT("entry"), UeAgentUObjectProperties::ExportPropertyValue(Array->Inner, Default.GetStructMemory(), Object, Options));
						}
						else Item->SetStringField(TEXT("name"), Name);
						Items.Add(MakeShared<FJsonValueObject>(Item));
					}
					Result->SetArrayField(TEXT("items"), MoveTemp(Items));
					return true;
				}
				UeAgentAuthoringObjectApply::FNativeOwnedCreationContext Context;
				TArray<UeAgentAuthoringObjectApply::FOwnedClassCandidate> Candidates;
				if (!Context.Initialize(Object, Property, true, Error) || !Context.Collect(Candidates, Error)) return FromNative(Error, Issue);
				bool bTemplate = false;
				Request.TryGetBoolField(TEXT("template"), bTemplate);
				TArray<ContentDiscovery::FNameSelectionEntry> Entries;
				TMap<FString, FString> Selector;
				const TSharedPtr<FJsonObject>* Select = nullptr;
				if (Request.TryGetObjectField(TEXT("select"), Select))
				{
					for (const auto& Field : (*Select)->Values)
					{
						if (Field.Value->Type != EJson::String)
						{ Issue = {TEXT("invalid_selection"), TEXT("Use the readable selection fields from the candidate query."), Key}; return false; }
						Selector.Add(UaiJson::Name(Field.Key), Field.Value->AsString());
					}
				}
				for (auto& Candidate : Candidates) Entries.Add(MoveTemp(Candidate.Selection));
				TSet<FString> Visited;
				for (const auto& Candidate : Entries)
				{
					if (Visited.Contains(Candidate.Name) || !SearchText.MatchesAny({Candidate.Name,Candidate.Select.FindRef(TEXT("class"))})) continue;
					Visited.Add(Candidate.Name);
					int32 SelectedIndex = INDEX_NONE;
					const auto AddCandidate = [&](const TSharedPtr<FJsonObject>& Distinction)
					{
						auto Selected = MakeShared<FJsonObject>();
						Selected->SetStringField(TEXT("name"), Candidate.Name);
						if (Distinction && !Distinction->Values.IsEmpty()) Selected->SetObjectField(TEXT("select"), Distinction);
						Items.Add(MakeShared<FJsonValueObject>(Selected));
					};
					if (ContentDiscovery::TryResolveNameSelection(Entries, Candidate.Name, Selector, SelectedIndex, Error))
					{
						AddCandidate(Select ? *Select : nullptr);
					}
					else if (Error.Code == TEXT("candidate_ambiguous") && Error.CandidateChoices.IsValid())
					{
						if (Error.CandidateChoices->Type == EJson::Array)
							for (const auto& Choice : Error.CandidateChoices->AsArray()) AddCandidate(Choice->AsObject());
						else for (const auto& Field : Error.CandidateChoices->AsObject()->Values)
							for (const auto& Value : Field.Value->AsArray())
							{
								auto Distinction = MakeShared<FJsonObject>();
								Distinction->SetField(Field.Key, Value);
								AddCandidate(Distinction);
							}
					}
					else return FromNative(Error, Issue);
				}
				if (bTemplate && Items.Num() == 1)
				{
					auto Entry = MakeShared<FJsonObject>();
					Entry->SetObjectField(TEXT("owned_object"), Items[0]->AsObject());
					auto Item = MakeShared<FJsonObject>();
					Item->SetObjectField(TEXT("into"), FieldAt(Request, Target.Package, {Key[0], Key[1], TEXT("value")}));
					Item->SetObjectField(TEXT("entry"), Entry);
					Items[0] = MakeShared<FJsonValueObject>(Item);
				}
				Result->SetArrayField(TEXT("items"), MoveTemp(Items));
				return true;
			}
		private:
			using FObject=TSharedPtr<FJsonObject>;
			bool QueryElement(UObject& Owner, FProperty& Property, const FJsonObject& Row, const FJsonObject& Request,
				const TArray<FString>& Key, bool bDraft, const FTarget& Target, FObject& Result, FIssue& Issue) const
			{
				auto Missing=[&](const FString& Reason)
				{
					Issue={TEXT("field_not_found"),Reason,Key};
					return false;
				};
				const auto Value=Row.TryGetField(TEXT("value"));
				if (Key[2]!=TEXT("value") || !Value) return Missing(TEXT("Select the value and an existing element."));
				if (const auto Rule=NestedValueRule(Property,Value,
					UeAgentAuthoringReflection::IsEditableProperty(&Property,&Owner) || Profile.AuthorizesProperty(&Property),
					{Owner.GetClass(),nullptr,&Owner,&Request,&Key,bDraft}))
				{
					Result->SetObjectField(TEXT("rule"),Rule);
					return true;
				}
				auto Item=Value;
				const auto* Array=CastField<FArrayProperty>(&Property);
				FProperty* Inner=&Property;
				int32 Cursor=3;
				int32 At=INDEX_NONE;
				if (Array)
				{
					if (!LexTryParseString(At,*Key[Cursor]) || At<0 || FString::FromInt(At)!=Key[Cursor]
						|| Value->Type!=EJson::Array || !Value->AsArray().IsValidIndex(At))
						return Missing(TEXT("The selected array index is absent. Query the collection again."));
					Item=Value->AsArray()[At];
					Inner=Array->Inner;
					++Cursor;
				}
				if (Cursor==Key.Num())
				{
					FJsonObject Element;
					Element.SetField(TEXT("value"), Item);
					Result->SetObjectField(TEXT("rule"),ReflectedFieldRule(*Inner, Element,
						UeAgentAuthoringReflection::IsEditableProperty(&Property,&Owner) || Profile.AuthorizesProperty(&Property),
						{Owner.GetClass(),nullptr,&Owner,&Request,&Key,bDraft}));
					return true;
				}
				if (!Item || Item->Type!=EJson::Object) return Missing(TEXT("The selected value is not a structured element."));
				if (const auto* Structure=CastField<FStructProperty>(Inner))
				{
					const FJsonObject* Fields=Item->AsObject().Get();
					const FObject* Wrapped=nullptr;
					if (Key[Cursor]==TEXT("fields") && Fields->TryGetObjectField(TEXT("fields"),Wrapped))
					{ Fields=Wrapped->Get(); ++Cursor; }
					if (!Key.IsValidIndex(Cursor)) return Missing(TEXT("Select a member of the struct."));
					auto* Member=FindFProperty<FProperty>(Structure->Struct, FName(*Key[Cursor]));
					auto Selected=Fields->TryGetField(Key[Cursor++]);
					if (!Member || !Selected || (Cursor!=Key.Num() && (Cursor+1!=Key.Num() || Key[Cursor]!=TEXT("value"))))
						return Missing(TEXT("No such member in this struct."));
					FJsonObject Data;
					Data.SetField(TEXT("value"),Selected);
					Result->SetObjectField(TEXT("rule"),ReflectedFieldRule(*Member,Data,
						Member->HasAnyPropertyFlags(CPF_Edit) && !Member->HasAnyPropertyFlags(CPF_EditConst),
						{Structure->Struct,nullptr,nullptr,&Request,&Key,bDraft}));
					return true;
				}
				const FObject* Owned=nullptr;
				auto* Reference=CastField<FObjectPropertyBase>(Inner);
				if (!Reference || Key[Cursor++]!=TEXT("owned_object") || !Item->AsObject()->TryGetObjectField(TEXT("owned_object"),Owned))
					return Missing(TEXT("Select an owned object or a struct field."));
				FString Instance,Name;
				UClass* Class=nullptr;
				UObject* Native=nullptr;
				FObservation Current;
				if ((*Owned)->TryGetStringField(TEXT("instance"),Instance))
				{
					// A draft index can move. Match its exported identity against a fresh view of this parent.
					if (bDraft)
					{
						if (!ObserveFields(Target,{Property.GetFName()},Current,Issue)) return false;
						const FObject* Group=nullptr; const FObject* LiveRow=nullptr;
						if (!Current.Properties || !Current.Properties->TryGetObjectField(Key[0],Group) || !(*Group)->TryGetObjectField(Key[1],LiveRow))
							return Missing(TEXT("The parent has changed. Refresh its members."));
						const auto Live=(*LiveRow)->TryGetField(TEXT("value"));
						auto Same=[&](const TSharedPtr<FJsonValue>& Record){
							const FObject* Desc=nullptr;
							FString Alias;
							return Record && Record->Type==EJson::Object && Record->AsObject()->TryGetObjectField(TEXT("owned_object"),Desc)
								&& (*Desc)->TryGetStringField(TEXT("instance"),Alias) && Alias==Instance;
						};
						if (Array)
						{
							At=Live && Live->Type==EJson::Array ? Live->AsArray().IndexOfByPredicate(Same) : INDEX_NONE;
							if (At==INDEX_NONE) return Missing(TEXT("This instance is no longer in its parent."));
						}
						else if (!Same(Live)) return Missing(TEXT("The native owned instance has changed."));
					}
					const void* Storage=Property.ContainerPtrToValuePtr<void>(&Owner);
					if (Array)
					{
						FScriptArrayHelper Entries(Array,Storage);
						if (!Entries.IsValidIndex(At)) return Missing(TEXT("The native array changed."));
						Storage=Entries.GetRawPtr(At);
					}
					Native=Reference->GetObjectPropertyValue(Storage);
					if (!Native || Native->GetOuter()!=&Owner) return Missing(TEXT("The selected object does not belong to this parent."));
					Class=Native->GetClass();
				}
				else if ((*Owned)->TryGetStringField(TEXT("name"),Name))
				{
					UeAgentAuthoringObjectApply::FNativeOwnedCreationContext Context;
					TArray<UeAgentAuthoringObjectApply::FOwnedClassCandidate> Candidates;
					Contract::FDiagnostic Error;
					if (!Context.Initialize(&Owner,&Property,true,Error) || !Context.Collect(Candidates,Error)) return FromNative(Error,Issue);
					TArray<ContentDiscovery::FNameSelectionEntry> Entries;
					TMap<FString,FString> Selector;
					const FObject* Select=nullptr;
					if ((*Owned)->TryGetObjectField(TEXT("select"),Select))
						for (const auto& Pair:(*Select)->Values) if (Pair.Value->Type==EJson::String) Selector.Add(UaiJson::Name(Pair.Key),Pair.Value->AsString());
					for (auto& Candidate:Candidates) Entries.Add(MoveTemp(Candidate.Selection));
					int32 Index=INDEX_NONE;
					if (!ContentDiscovery::TryResolveNameSelection(Entries,Name,Selector,Index,Error)) { FromNative(Error,Issue); Issue.Key=Key; return false; }
					Class=Context.Resolve(Entries[Index],Error);
					if (!Class) { FromNative(Error,Issue); Issue.Key=Key; return false; }
				}
				const FObject* Groups=nullptr; const FObject* Group=nullptr; const FObject* MemberRow=nullptr;
				if (!Class || !Key.IsValidIndex(Cursor+2) || Key[Cursor]!=TEXT("properties") ||
					!(*Owned)->TryGetObjectField(TEXT("properties"),Groups) || !(*Groups)->TryGetObjectField(Key[Cursor+1],Group) ||
					!(*Group)->TryGetObjectField(Key[Cursor+2],MemberRow) ||
					(Cursor+3!=Key.Num() && (Cursor+4!=Key.Num() || Key[Cursor+3]!=TEXT("value"))))
					return Missing(TEXT("Select an existing field in this member's properties."));
				auto* Field=FindFProperty<FProperty>(Class,FName(*Key[Cursor+2]));
				if (!Field) return Missing(FString::Printf(TEXT("No such field on %s."),*Class->GetName()));
				Result->SetObjectField(TEXT("rule"),ReflectedFieldRule(*Field,**MemberRow,
					Native ? UeAgentAuthoringReflection::IsEditableProperty(Field,Native) : UeAgentAuthoringReflection::IsEditableDeclaration(Field,Class),
					{Class,Groups->Get(),Native,&Request,&Key,bDraft}));
				return true;
			}

			const FProfile& Profile;
			FString RootClass;
		};
	}

	static const TCHAR* StructuredProfiles[] = {
		TEXT("hlod_layer"), TEXT("data_layer"), TEXT("behavior_tree"), TEXT("blackboard"),
		TEXT("state_tree"), TEXT("smart_object"), TEXT("eqs"), TEXT("sequence"), TEXT("deformer_graph")
	};

	void RegisterReflectionDraftProviders()
	{
		for (const auto& Config:ReflectionAssetHjsonConfigs())
			if (const auto* Profile=FindProfileByTypeId(Config.ProfileId))
				RegisterProvider(WithProfileDocuments(*Profile,MakeShared<FReflectionProvider>(*Profile,Config.RootType)));
		for (const TCHAR* Id : StructuredProfiles)
			if (const auto* Profile=FindProfileByTypeId(Id)) RegisterProvider(WithProfileDocuments(*Profile,MakeShared<FReflectionProvider>(*Profile)));
	}

	void UnregisterReflectionDraftProviders()
	{
		for (const auto& Config:ReflectionAssetHjsonConfigs()) UnregisterProvider(Config.ProfileId);
		for (const TCHAR* Id : StructuredProfiles) UnregisterProvider(Id);
	}
}
