#include "BlueprintDraft.h"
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
	FValue ValueAt(const FObject& Object,const TArray<FString>& Key)
	{
		FValue Value=MakeShared<FJsonValueObject>(Object);
		for (const auto& Part : Key)
		{
			if (!Value || Value->Type!=EJson::Object) return nullptr;
			Value=Value->AsObject()->TryGetField(Part);
		}
		return Value;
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
		if (!UeAgentBlueprintAuthoring::RegisterAuthoring(Cause)) { Error(Issue,Cause.Code,Cause.PublicMessage); return nullptr; }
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
			if (!UeAgentAnimationAuthoring::RegisterAuthoring(Cause)) { Error(Issue,Cause.Code,Cause.PublicMessage);return nullptr; }
			auto* Package = Scratch.CreateScratchPackage(Cause);
			auto* Seed = Package ? UeAgentAnimationAuthoring::CreateFactorySeed(UeAgentAnimationAuthoring::EAssetKind::AnimBlueprint,
				Package, NAME_None, RF_Transactional, Document, Cause) : nullptr;
			if (!Seed || !Scratch.AdoptObjectFromScratchPackage(Seed,Cause)) { Error(Issue,Cause.Code,Cause.PublicMessage); return nullptr; }
			return Cast<UAnimBlueprint>(Seed);
		}
		if (bWidget && !UeAgentUmgAuthoring::RegisterAuthoring(Cause)) {Error(Issue,Cause.Code,Cause.PublicMessage);return nullptr;}
		auto* Parent=bWidget && !Target.Create->HasField(TEXT("inputs")) ? UUserWidget::StaticClass() : CreationParent(*Target.Create,Issue);
		if (!Parent) return nullptr;
		auto* Package=Scratch.CreateScratchPackage(Cause);
		UObject* Seed = nullptr;
		if (Package) Seed = bWidget ? UeAgentUmgAuthoring::CreateFolderSeed(Parent,Package,NAME_None,RF_Transactional,Cause)
			: UeAgentBlueprintAuthoring::CreateFactorySeed(TEXT("blueprint"),Parent,Package,NAME_None,RF_Transactional,Cause);
		if (!Seed || !Scratch.AdoptObjectFromScratchPackage(Seed,Cause)) { Error(Issue,Cause.Code,Cause.PublicMessage); return nullptr; }
		return Cast<UBlueprint>(Seed);
	}
	class FProvider final : public IDocumentProvider
	{
	public:
		enum class EFamily { Blueprint, Widget, Animation };
		explicit FProvider(EFamily InFamily = EFamily::Blueprint): Family(InFamily) {}
		FString TypeId() const override { return Family == EFamily::Animation ? TEXT("anim_blueprint") : Family == EFamily::Widget ? TEXT("widget_blueprint") : TEXT("blueprint"); }
		const TCHAR* ShardedEntry() const override { return Entry; }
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
		bool ChangesSince(const FTarget& Target,const FString& Directory,const TSet<FString>& Changed,TArray<FDocumentEdit>& Edits,FIssue& Issue) const override
		{
			if (!Changed.Contains(Target.Package)) return true;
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
			const bool External=Edits.IsEmpty();
			if (Target.Bindings)
				for (const auto& File : Target.Bindings->Values)
					if (!Layout.Bindings.Contains(File.Key)) Files.Add(File.Key);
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
		bool Query(const FTarget& Target,const FJsonObject& Request,const TArray<FString>& Key,const FJsonObject* Draft,FObject& Result,FIssue& Issue) const override
		{
			const FObject* At=nullptr;
			if (Family == EFamily::Widget && Request.TryGetObjectField(TEXT("at"),At) && String(**At,TEXT("file"))==Widgets)
			{
				if (String(Request,TEXT("want"))!=TEXT("addable") || Key!=TArray<FString>{TEXT("widgets")})
					return IDocumentProvider::Query(Target,Request,Key,Draft,Result,Issue);
				UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
				auto* BP=Cast<UWidgetBlueprint>(OpenBlueprint(Target,Scratch,Issue));
				return BP && WidgetChoices(*BP,Request,Result,Issue);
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
