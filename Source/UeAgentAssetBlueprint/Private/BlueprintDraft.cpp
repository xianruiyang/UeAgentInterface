#include "BlueprintDraft.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "Utilities/AuthoringCore/UeAgentDraftFieldRule.h"
#include "Misc/Paths.h"
#include "Core/HjsonWorkspace/UeAgentDraftServices.h"
#include "EdGraph/EdGraphNode.h"
#include "UeAgentJsonFields.h"
#include "Domains/Blueprint/Authoring/UeAgentBlueprintAuthoringRegistration.h"
#include "Domains/Blueprint/Authoring/UeAgentBlueprintAuthoringState.h"
#include "Engine/Blueprint.h"
#include "EdGraph/EdGraph.h"
#include "K2Node_Variable.h"
#include "K2Node_ComponentBoundEvent.h"
#include "Factories/BlueprintFactory.h"
#include "Factories/AnimBlueprintFactory.h"
#include "Animation/AnimBlueprint.h"
#include "Domains/Animation/Authoring/UeAgentAnimationAuthoringDocuments.h"
#include "Domains/Animation/Authoring/UeAgentAnimationAuthoringRegistration.h"
#include "Blueprint/UserWidget.h"
#include "WidgetBlueprint.h"
#include "WidgetBlueprintFactory.h"
#include "Domains/UMG/Authoring/UeAgentUmgAuthoringRegistration.h"
#include "Domains/UMG/Authoring/UeAgentUmgAuthoringState.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/PackageName.h"
#include "Modules/ModuleManager.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringNativeDefaults.h"
#include "Utilities/AuthoringCore/UeAgentDraftFactoryDeclaration.h"
#include "UeAgentDraftBindings.h"
#include "UObject/Package.h"
#include "UObject/UObjectIterator.h"

namespace UE::UAI::BlueprintDraft
{
	FString String(const FJsonObject& Object,const TCHAR* Field)
	{ FString Value; Object.TryGetStringField(Field,Value); return Value; }
	FObject Group(const FObject& Parent,const FString& Name)
	{
		const FObject* Existing=nullptr;
		if (Parent->TryGetObjectField(Name,Existing)) return *Existing;
		auto Added=MakeShared<FJsonObject>(); Parent->SetObjectField(Name,Added); return Added;
	}
	bool Error(FIssue& Issue,const FString& Code,const FString& Message)
	{ Issue={Code,Message}; return false; }
	FString FactoryLabel() { return GetDefault<UBlueprintFactory>()->GetDisplayName().ToString(); }
	bool AnimationRecipe(const FJsonObject& Create)
	{
		const FString Type = String(Create,TEXT("type"));
		return Type.Equals(TEXT("Animation Blueprint"),ESearchCase::IgnoreCase) || Type.Equals(TEXT("AnimBlueprint"),ESearchCase::IgnoreCase)
			|| Type == GetDefault<UAnimBlueprintFactory>()->GetDisplayName().ToString();
	}
	FObject AnimationFactoryInputs(const FJsonObject& Create, FIssue& Issue)
	{
		const FObject* Inputs = nullptr;
		if (!Create.TryGetObjectField(TEXT("inputs"), Inputs))
		{Error(Issue,TEXT("missing_creation_input"),TEXT("Choose a target Skeleton or set template to true.")); return nullptr;}
		auto Settings = MakeShared<FJsonObject>();
		for (const auto& Input : (*Inputs)->Values)
		{
			if (Input.Key == TEXT("skeleton")) Settings->SetField(TEXT("target_skeleton"),Input.Value);
			else if (Input.Key == TEXT("parent")) Settings->SetField(TEXT("parent_class"),Input.Value);
			else if (Input.Key == TEXT("template") || Input.Key == TEXT("preview_skeletal_mesh")) Settings->SetField(Input.Key,Input.Value);
			else {Error(Issue,TEXT("unknown_creation_input"),TEXT("Select an animation Blueprint factory input."));return nullptr;}
		}
		bool Template = false;
		Settings->TryGetBoolField(TEXT("template"), Template);
		if (!Template && !Settings->HasField(TEXT("target_skeleton")))
		{Error(Issue,TEXT("missing_creation_input"),TEXT("Choose the target Skeleton for this animation Blueprint.")); return nullptr;}
		auto Document=MakeShared<FJsonObject>();
		Document->SetObjectField(TEXT("settings"),Settings);
		return Document;
	}
	bool WidgetRecipe(const FJsonObject& Create)
	{
		const FString Type = String(Create,TEXT("type"));
		return Type.Equals(TEXT("Widget Blueprint"),ESearchCase::IgnoreCase) || Type == GetDefault<UWidgetBlueprintFactory>()->GetDisplayName().ToString();
	}
	UClass* CreationParent(const FJsonObject& Create,FIssue& Issue)
	{
		const FObject* Inputs=nullptr;
		FString ParentPath;
		if (!Create.TryGetObjectField(TEXT("inputs"),Inputs) || !(*Inputs)->TryGetStringField(TEXT("parent"),ParentPath))
		{ Error(Issue,TEXT("missing_creation_input"),TEXT("Select a native Blueprint parent class in create.inputs.parent.")); return nullptr; }
	UClass* Parent=nullptr;
	if (ParentPath.StartsWith(TEXT("/")))
	{
		FString Resolved;
		if (!FDraftBindings::Resolve(ParentPath,true,true,Resolved,Issue)) return nullptr;
		Parent=LoadObject<UClass>(nullptr,*Resolved);
	}
	else
	{
		for (TObjectIterator<UClass> It;It;++It)
			if (It->GetName().Equals(ParentPath,ESearchCase::IgnoreCase) && FKismetEditorUtilities::CanCreateBlueprintOfClass(*It))
			{
				if (Parent) {Error(Issue,TEXT("ambiguous_blueprint_parent"),TEXT("Several Blueprint parents have that name. Choose the full class path."));return nullptr;}
				Parent=*It;
			}
	}
		if (!Parent || !FKismetEditorUtilities::CanCreateBlueprintOfClass(Parent))
		{ Error(Issue,TEXT("invalid_blueprint_parent"),TEXT("The selected class cannot serve as the parent of a Blueprint.")); return nullptr; }
		return Parent;
	}
	UBlueprint* OpenBlueprint(const FTarget& Target,UeAgentAuthoringNativeDefaults::FScratchScope& Scratch,FIssue& Issue)
	{
		Contract::FDiagnostic Cause;
		if (!UeAgentBlueprintAuthoring::RegisterAuthoring(Cause)) { AssetEdit::NativeDraftError(Issue, Cause); return nullptr; }
		if (!Target.Create)
		{
			auto* BP=LoadObject<UBlueprint>(nullptr,*(Target.Package+TEXT(".")+FPackageName::GetShortName(Target.Package)));
			if (!BP) Error(Issue,TEXT("blueprint_unavailable"),TEXT("The selected Blueprint could not be opened."));
			return BP;
		}
		const bool bWidget = WidgetRecipe(*Target.Create);
		if (AnimationRecipe(*Target.Create))
		{
			const auto Document = AnimationFactoryInputs(*Target.Create, Issue);
			if (!Document) return nullptr;
			if (!UeAgentAnimationAuthoring::RegisterAuthoring(Cause)) { AssetEdit::NativeDraftError(Issue, Cause);return nullptr; }
			auto* Package = Scratch.CreateScratchPackage(Cause);
			auto* Seed = Package ? UeAgentAnimationAuthoring::CreateFactorySeed(UeAgentAnimationAuthoring::EAssetKind::AnimBlueprint,
				Package, NAME_None, RF_Transactional, Document, Cause) : nullptr;
			if (!Seed || !Scratch.AdoptObjectFromScratchPackage(Seed,Cause)) { AssetEdit::NativeDraftError(Issue, Cause); return nullptr; }
			return Cast<UAnimBlueprint>(Seed);
		}
		if (bWidget && !UeAgentUmgAuthoring::RegisterAuthoring(Cause)) {AssetEdit::NativeDraftError(Issue, Cause);return nullptr;}
		auto* Parent=bWidget && !Target.Create->HasField(TEXT("inputs")) ? UUserWidget::StaticClass() : CreationParent(*Target.Create,Issue);
		if (!Parent) return nullptr;
		auto* Package=Scratch.CreateScratchPackage(Cause);
		UObject* Seed = nullptr;
		if (Package) Seed = bWidget ? UeAgentUmgAuthoring::CreateFolderSeed(Parent,Package,NAME_None,RF_Transactional,Cause)
			: UeAgentBlueprintAuthoring::CreateFactorySeed(TEXT("blueprint"),Parent,Package,NAME_None,RF_Transactional,Cause);
		if (!Seed || !Scratch.AdoptObjectFromScratchPackage(Seed,Cause)) { AssetEdit::NativeDraftError(Issue, Cause); return nullptr; }
		return Cast<UBlueprint>(Seed);
	}
	class FProvider final : public IDocumentProvider
	{
	public:
		enum class EFamily { Blueprint, Widget, Animation };
		explicit FProvider(EFamily InFamily = EFamily::Blueprint): Family(InFamily) {}
		FString TypeId() const override { return Family == EFamily::Animation ? TEXT("anim_blueprint") : Family == EFamily::Widget ? TEXT("widget_blueprint") : TEXT("blueprint"); }
		const TCHAR* ShardedEntry() const override { return Entry; }
		TArray<FDocumentCollection> Collections() const override
		{
			TArray<FDocumentCollection> Result{
				{Entry,{TEXT("members")},TEXT("member"),true,TEXT("name"),true,TEXT("category")},
				{Entry,{TEXT("graphs")},TEXT("graph"),true,TEXT("name"),true},
				FDocumentCollection::Properties(Defaults)
			};
			if (Family == EFamily::Widget)
			{
				Result.Add({Widgets,{TEXT("widgets")},TEXT("widget"),true,TEXT("name"),true});
				Result.Add(FDocumentCollection::Properties(Widgets,{TEXT("widgets"),TEXT("*"),TEXT("properties")}));
				Result.Add(FDocumentCollection::Properties(Widgets,{TEXT("widgets"),TEXT("*"),TEXT("slot"),TEXT("properties")}));
			}
			else
			{
				Result.Add({Components,{TEXT("components")},TEXT("component"),true,TEXT("name")});
				Result.Add(FDocumentCollection::Properties(Components,{TEXT("components"),TEXT("*"),TEXT("properties")}));
			}
			return Result;
		}
		static FObject IndexedAnimGraphs(const FObject& Bindings)
		{
			const FObject *Root=nullptr,*Files=nullptr;
			return Bindings && Bindings->TryGetObjectField(Entry,Root) && (*Root)->TryGetObjectField(AnimFieldFiles,Files)
				? *Files : nullptr;
		}
		bool AppendFieldCollections(const FTarget& Target,TArray<FDocumentCollection>& Result,FIssue& Issue) const override
		{
			if (Family!=EFamily::Animation) return true;
			FObject Files=IndexedAnimGraphs(Target.Bindings);
			if (!Files)
			{
				UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
				UBlueprint* BP=OpenBlueprint(Target,Scratch,Issue);
				if (!BP) return false;
				Files=Group(FLayout(*BP,Target).Bindings.FindChecked(Entry),AnimFieldFiles);
			}
			if (!Files) return true;
			TArray<FString> Names;
			UaiJson::GetKeys(Files->Values,Names);
			Names.Sort();
			for (const auto& File:Names)
			{
				auto Spec=FDocumentCollection::Properties(File,{TEXT("nodes"),TEXT("*"),TEXT("properties")});
				Result.Add(Spec);
				Spec.Path.Append({TEXT("*"),TEXT("value"),TEXT("fields")});
				Result.Add(MoveTemp(Spec));
			}
			return true;
		}
		bool QueryAcrossDocuments(const FJsonObject& Request) const override
		{
			const FString Kind=String(Request,TEXT("_kind_filter")).ToLower();
			if (Kind==TEXT("field") || (Family == EFamily::Widget && Kind==TEXT("widget"))) return false;
			return !String(Request,TEXT("text")).IsEmpty() || Kind==TEXT("node") || Kind==TEXT("component") ||
				Kind==TEXT("member") || Kind==TEXT("graph") || Kind==TEXT("pin");
		}
		FString PreferredSearchFile(const FJsonObject& Request) const override
		{
			const FString Want=String(Request,TEXT("want"));
			return (Want.IsEmpty() || Want==TEXT("existing")) && QueryAcrossDocuments(Request) ? FString(Entry) : FString();
		}
		bool DeclaredChildren(const FJsonObject& Old,const FJsonObject& Wanted,
			TMap<FString,FObject>& Children,FIssue& Issue) const override
		{
			const FObject* Graphs=nullptr; const FObject* Known=nullptr;
			if (!Wanted.TryGetObjectField(TEXT("graphs"),Graphs)) return true;
			Old.TryGetObjectField(TEXT("graphs"),Known);
			TSet<FName> Files;
			for (const auto& Field:(*Graphs)->Values)
			{
				if ((Known && (*Known)->HasField(Field.Key)) || Field.Value->Type!=EJson::Object ||
					Field.Value->AsObject()->HasField(TEXT("$delete"))) continue;
				const auto Row=Field.Value->AsObject();
				const FString Key=UaiJson::Name(Field.Key);
				const FString Path=TEXT("graphs")/(FPaths::MakeValidFileName(Key)+TEXT(".hjson"));
				const FString Name=String(*Row,TEXT("name"));
				const FString Chosen=String(*Row,TEXT("file"));
				if (Key.IsEmpty() || Key.Contains(TEXT("..")) || FPaths::MakeValidFileName(Key)!=Key ||
					(!Name.IsEmpty() && Name!=Key) || (!Chosen.IsEmpty() && Chosen!=Path) || Files.Contains(FName(*Path)))
				{
					Issue={TEXT("invalid_graph_location"),TEXT("Use the new graph name as its key. Its optional file is graphs/<key>.hjson."),{TEXT("graphs"),Key}};
					Issue.File=Entry;
					return false;
				}
				Files.Add(FName(*Path));
				auto Empty=MakeShared<FJsonObject>();
				Empty->SetObjectField(TEXT("nodes"),MakeShared<FJsonObject>());
				Children.Add(Path,Empty);
			}
			return true;
		}
		bool Supports(const UClass& Class) const override { return &Class==(Family == EFamily::Animation ? UAnimBlueprint::StaticClass() : Family == EFamily::Widget ? UWidgetBlueprint::StaticClass() : UBlueprint::StaticClass()); }
		TSharedPtr<IDraftDeclaration> Declare(const FTarget& T,FIssue& I) const override
		{
			auto D=MakeShared<FDraftFactoryDeclaration>();auto* Blueprint=OpenBlueprint(T,D->Scope,I);
			D->Seed=Blueprint;D->BlueprintClass=Blueprint ? Blueprint->GeneratedClass.Get() : nullptr;
			return D->Seed ? TSharedPtr<IDraftDeclaration>(D) : nullptr;
		}
		FObject CreationCandidate(const FString&) const override
		{
			UFactory* Factory = FactoryForFamily();
			auto Out=MakeShared<FJsonObject>();
			Out->SetStringField(TEXT("type"),Factory->GetDisplayName().ToString());
			Out->SetStringField(TEXT("_factory"),Factory->GetClass()->GetPathName());
			return Out;
		}
		TArray<FValue> CreationInputs() const override
		{
			if (Family == EFamily::Widget) return {};
			const bool bAnimation = Family == EFamily::Animation;
			auto Need=MakeShared<FJsonObject>();
			Need->SetArrayField(TEXT("key"),{MakeShared<FJsonValueString>(TEXT("inputs")),MakeShared<FJsonValueString>(bAnimation ? TEXT("skeleton") : TEXT("parent"))});
			Need->SetStringField(TEXT("type"),bAnimation ? TEXT("Skeleton") : TEXT("Class"));
			Need->SetStringField(TEXT("reason"),bAnimation ? TEXT("Choose a target Skeleton, or use template=true.") : TEXT("Choose the Blueprint parent."));
			return {MakeShared<FJsonValueObject>(Need)};
		}
		bool MatchesCreation(const FJsonObject& Create) const override
		{
			const FObject* S=nullptr;
			if (Create.TryGetObjectField(TEXT("select"),S) && String(**S,TEXT("factory"))!=FactoryForFamily()->GetClass()->GetPathName()) return false;
			if (Family == EFamily::Widget) return WidgetRecipe(Create);
			if (Family == EFamily::Animation) return AnimationRecipe(Create);
			const FString Type=String(Create,TEXT("type")); return Type==FactoryLabel() || Type.Equals(TEXT("Blueprint"),ESearchCase::IgnoreCase);
		}
		bool CaptureDocuments(const FTarget& Target,const TSet<FString>* Select,IShardWriter& Writer,FIssue& Issue) const override
		{ return ReadDocuments(Target,Select,Writer,Issue); }
		bool PrepareEdits(const FTarget& Target,const TArray<FDocumentEdit>& Edits,TUniquePtr<IPreparedWrite>& Out,FIssue& Issue) const override
		{ return PrepareChanges(Target,Edits,Out,Issue); }
		static void InputGraphs(const FTarget& Target, TFunctionRef<void(const FString&,const FString&)> Visit)
		{
			if (!Target.Bindings) return;
			for (const auto& File : Target.Bindings->Values)
			{
				const FObject* Inputs=nullptr;
				if (File.Value->Type!=EJson::Object || !File.Value->AsObject()->TryGetObjectField(InputSources,Inputs)) continue;
				for (const auto& P : (*Inputs)->Values) Visit(UaiJson::Name(File.Key),UaiJson::Name(P.Key));
			}
		}
		void RefreshSourcePackages(FTarget& Target) const override
		{
			if (Target.Create || !Target.Bindings) return;
			TSet<FString> Used;
			InputGraphs(Target,[&](const FString&, const FString& Package) {
				if (FPackageName::DoesPackageExist(Package)) Used.Add(Package);
			});
			for (auto It=Target.SourcePackages.CreateIterator(); It; ++It)
				if (It.Key()!=Target.Package && !Used.Contains(It.Key())) It.RemoveCurrent();
			for (const auto& Package : Used) Target.SourcePackages.FindOrAdd(Package);
		}
		bool ChangesSince(const FTarget& Target,const FString& Directory,const TSet<FString>& Changed,TArray<FDocumentEdit>& Edits,FIssue& Issue) const override
		{
			const bool bExternal=Edits.IsEmpty();
			if (!Changed.IsEmpty())
				InputGraphs(Target,[&](const FString& File, const FString& Package) {
					if (Changed.Contains(Package) && !Edits.ContainsByPredicate([&](const auto& E) { return E.File==File && E.Key.IsEmpty(); }))
						Edits.Add({File,{}});
				});
			// Old animation drafts had no runtime structs in their graph documents.
			// Refresh once through the same three-way merge as an external package edit.
			const bool bOldProjection=Family==EFamily::Animation && bExternal && !Target.Create &&
				Target.Bindings && !IndexedAnimGraphs(Target.Bindings);
			if (!Changed.Contains(Target.Package) && !bOldProjection) return true;
			UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
			auto* BP=OpenBlueprint(Target,Scratch,Issue);
			if (!BP) return false;
			FLayout Layout(*BP,Target);
			TSet<FString> Renamed, Files;
			for (const auto& Edit : Edits)
			{
				Files.Add(Edit.File);
				if (Edit.Key.Num()<2 || (Edit.File!=Components && Edit.File!=Entry)) continue;
				if (Edit.Key[0]==TEXT("components") || Edit.Key[0]==TEXT("members"))
				{
					Renamed.Add(Edit.Key[1]);
					if (Edit.Key.Num()==3 && Edit.Key[2]==TEXT("name") && Edit.Desired && Edit.Desired->Type==EJson::String)
						Renamed.Add(Edit.Desired->AsString());
					if (Edit.Key[0]==TEXT("members")) Files.Add(Defaults);
				}
			}
			const bool External=bExternal;
			if (Target.Bindings)
				for (const auto& File : Target.Bindings->Values)
					if (!Layout.Bindings.Contains(UaiJson::Name(File.Key))) Files.Add(UaiJson::Name(File.Key));
			for (const auto& File : Layout.Bindings)
				if (External || !Target.Bindings || !Target.Bindings->HasField(File.Key)) Files.Add(File.Key);
			if (!Renamed.IsEmpty())
				for (const auto& Graph : Layout.GraphFiles)
					for (UEdGraphNode* Node : Graph.Value->Nodes)
					{
						const auto* Var=Cast<UK2Node_Variable>(Node);
						const auto* Event=Cast<UK2Node_ComponentBoundEvent>(Node);
						if ((Var && Renamed.Contains(Var->GetVarName().ToString())) || (Event && Renamed.Contains(Event->ComponentPropertyName.ToString())))
						{ Files.Add(Graph.Key); break; }
					}
			if (Family == EFamily::Widget) Files.Add(Widgets);
			if (Family == EFamily::Animation) Files.Add(AnimationSettingsFile);
			Files.Add(Entry);
			for (const auto& File : Files) Edits.Add({File,{}});
			return true;
		}
		bool SharesCandidateMenu(const FString& File,const TArray<FString>& Key) const override
		{
			return File.StartsWith(TEXT("graphs/")) || File==Components ||
				(Family==EFamily::Widget && File==Widgets && Key==TArray<FString>{TEXT("widgets")}) ||
				(File==Entry && Key.Num()==2 && Key[0]==TEXT("graphs"));
		}
		bool Query(const FTarget& Target,const FJsonObject& Request,const TArray<FString>& Key,const FJsonObject* Draft,FObject& Result,FIssue& Issue) const override
		{
			const FObject* At=nullptr;
		if (Draft && Key.Num()>=2 && String(Request,TEXT("want"))==TEXT("rules") &&
			String(Request,TEXT("source"))!=TEXT("ue") && Request.TryGetObjectField(TEXT("at"),At))
		{
			const FString Document=String(**At,TEXT("file"));
			const bool Widget=Document==Widgets && Key[0]==TEXT("widgets");
			const bool Supported=Widget || (Document==Components && Key[0]==TEXT("components")) ||
				(Family==EFamily::Animation && Document.StartsWith(TEXT("graphs/")) && Key[0]==TEXT("nodes"));
			const bool Fields=Key.Num()==2 || Key[2]==TEXT("properties") ||
				(Widget && Key[2]==TEXT("slot") && (Key.Num()==3 || Key[3]==TEXT("properties")));
			if (Supported && Fields)
				if (const auto Row=DraftMember(Draft,Key); Row && Row->HasField(TEXT("candidate")))
					return DescribeProposedMember(Target,Document,Request,Key,*Draft,Result,Issue);
		}
			if (Family == EFamily::Widget && Request.TryGetObjectField(TEXT("at"),At) && String(**At,TEXT("file"))==Widgets)
			{
				if (String(Request,TEXT("want"))!=TEXT("addable") || Key!=TArray<FString>{TEXT("widgets")})
					return IDocumentProvider::Query(Target,Request,Key,Draft,Result,Issue);
				UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
				auto* BP=Cast<UWidgetBlueprint>(OpenBlueprint(Target,Scratch,Issue));
				return BP && WidgetChoices(*BP,Request,Result,Issue,Draft);
			}
			const FString Want=String(Request,TEXT("want"));
			FString File=Entry;
			if (Request.TryGetObjectField(TEXT("at"),At)) (*At)->TryGetStringField(TEXT("file"),File);
			// A declaration describes the draft format. Discover it even while a member
			// is incomplete. Only native action menus need a proposed Blueprint.
			const bool bNativeMenu=Want==TEXT("addable") && (File!=Entry || Key.Num()>=2);
			if ((Family==EFamily::Blueprint || File.StartsWith(TEXT("graphs/")) ||
			(File==Entry && Key.Num()==2 && Key[0]==TEXT("graphs"))) &&
			Draft && !Target.DraftDirectory.IsEmpty() && String(Request,TEXT("source"))!=TEXT("ue") &&
				(bNativeMenu || (File.StartsWith(TEXT("graphs/")) &&
					(Want==TEXT("rules") || (Key.Num()>=2 && Key[0]==TEXT("nodes"))))))
			{
				FTarget Authored;
				TArray<FDocumentEdit> Edits;
				if (!ReadDocumentIntents(Target.DraftDirectory,Target.Package,*this,HjsonWorkspace::GetDraftServices(),Authored,Edits,Issue)) return false;
				// An unbound insertion menu depends on declarations, the class and the
				// component hierarchy. Replaying unfinished node/edge edits here also
				// blocks discovery of the very candidates needed to fix them. A drag
				// from a pin, node rules and apply still see the complete proposed graph.
				const bool GraphMenu = bNativeMenu &&
					((File.StartsWith(TEXT("graphs/")) && (Key.IsEmpty() || Key==TArray<FString>{TEXT("nodes")})) ||
					 (File==Entry && Key.Num()==2 && Key[0]==TEXT("graphs")));
				if (GraphMenu)
					Edits.RemoveAll([](const FDocumentEdit& Edit){return Edit.File.StartsWith(TEXT("graphs/"));});
				if (!Edits.IsEmpty())
				{
					TUniquePtr<IPreparedWrite> NeverCommit;
					bool Inspected=false;
					FIssue QueryIssue;
					const auto InspectMenu=[&](UBlueprint& Proposed,const TMap<const UEdGraphNode*,FString>& Keys)
						{
							FTarget View=Authored;
							auto Ids=View.Bindings ? MakeShared<FJsonObject>(*View.Bindings) : MakeShared<FJsonObject>();
							const FLayout Layout(Proposed,Authored);
							for (const auto& G:Layout.GraphFiles)
							{
								const FObject* Prior=nullptr;
								auto Members=Ids->TryGetObjectField(G.Key,Prior) ? MakeShared<FJsonObject>(**Prior) : MakeShared<FJsonObject>();
								for (const UEdGraphNode* Node:G.Value->Nodes)
									if (const auto* Alias=Keys.Find(Node)) Members->SetStringField(*Alias,Node->NodeGuid.ToString());
								Ids->SetObjectField(G.Key,Members);
							}
							View.Bindings=Ids;
							Inspected=Find(View,Request,Key,Draft,Result,QueryIssue,&Proposed);
						};
					if (!PrepareChanges(Authored,Edits,NeverCommit,Issue,InspectMenu)) return false;
					if (Inspected) return true;
					if (!QueryIssue.Code.IsEmpty()) { Issue=MoveTemp(QueryIssue); return false; }
					return Error(Issue,TEXT("blueprint_context_unavailable"),TEXT("The proposed graph did not produce an inspectable context."));
				}
			}
			return Find(Target,Request,Key,Draft,Result,Issue);
		}
	private:
		EFamily Family;
		UFactory* FactoryForFamily() const
		{
			if (Family == EFamily::Animation) return GetMutableDefault<UAnimBlueprintFactory>();
			if (Family == EFamily::Widget) return GetMutableDefault<UWidgetBlueprintFactory>();
			return GetMutableDefault<UBlueprintFactory>();
		}
	};
	class FBlueprintModule final : public IModuleInterface
	{
		void StartupModule() override { RegisterProvider(MakeShared<FProvider>()); RegisterProvider(MakeShared<FProvider>(FProvider::EFamily::Widget)); RegisterProvider(MakeShared<FProvider>(FProvider::EFamily::Animation)); }
		void ShutdownModule() override { UnregisterProvider(TEXT("blueprint")); UnregisterProvider(TEXT("widget_blueprint")); UnregisterProvider(TEXT("anim_blueprint")); }
	};
}
IMPLEMENT_MODULE(UE::UAI::BlueprintDraft::FBlueprintModule,UeAgentAssetBlueprint)
