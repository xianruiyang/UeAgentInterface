#include "DomainAdapters/AssetSimple/UeAgentReflectionProfileDocuments.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "Domains/Reflection/Authoring/UeAgentReflectionAuthoringRegistration.h"
#include "DomainAdapters/AssetSimple/UeAgentProfileItemLayout.h"
#include "DomainAdapters/Sequence/UeAgentSequenceDraftLayout.h"
#include "DomainAdapters/Sequence/UeAgentSequenceAnimation.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationSource.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneSelectedSource.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentBoneSelectedOutput.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentPhysicalObjectTracks.h"
#include "Misc/PackageName.h"
#include "LevelSequence.h"
#include "HAL/FileManager.h"
#include "DomainAdapters/AiBehavior/UeAgentAiGraphDraftLayout.h"
#include "Domains/Deformer/Authoring/UeAgentOptimusGraphDocument.h"
#include "Domains/Reflection/Authoring/UeAgentReflectionAuthoringAssets.h"
#include "Domains/Reflection/Authoring/UeAgentReflectionAuthoringDescriptors.h"
#include "Domains/Reflection/Authoring/UeAgentReflectionAuthoringGenerationInput.h"
#include "Domains/Reflection/Authoring/UeAgentReflectionAuthoringProfileState.h"
#include "Domains/Reflection/Authoring/UeAgentReflectionDraftApply.h"
#include "UeAgentDocumentProvider.h"
#include "UObject/Package.h"
#include "Utilities/AuthoringWorkspaceApply/UeAgentAuthoringWorkspaceTransaction.h"

namespace UE::UAI::DomainAdapters::AssetSimple
{
using namespace AssetEdit;
using namespace UeAgentReflectionAuthoring;

FWriteResult FReflectionDraftWrite::Commit()
{
	FAssetApplyResult Native;
	FWriteResult Result;
	auto ApplyNative=[&](){return ApplyAsset(Request,Native) && Native.Status==TEXT("applied");};
	const auto Binding=Bindings.FindRef(TEXT("graph.hjson"));
	const bool Saved=Request.TypeId==TEXT("deformer_graph") && Binding
		? UeAgentDeformerAuthoring::GraphDocument::WithDraftBindings(Request.AssetPath,*Binding,ApplyNative) : ApplyNative();
	if (Saved)
	{
		Result.bSaved=true;
		Result.DocumentBindings=Bindings;
		Result.State=TEXT("saved");
		if (const auto* Package=FindPackage(nullptr,*Request.AssetPath)) Result.PackageIdentity=Package->GetPersistentGuid();
	}
	else
	{
		Result.State=Native.bRollbackSucceeded ? TEXT("restored") : Native.Diagnostic.MutationStarted.Get(false) ? TEXT("unknown") : TEXT("not_started");
		AssetEdit::NativeDraftError(Result.Issue, Native.Diagnostic);
		if (Request.TypeId==TEXT("sequence")) Sequence::Animation::LocateIssue(Native.Diagnostic,Result.Issue);
	}
	return Result;
}

namespace
{
using FObject=TSharedPtr<FJsonObject>;
using FValue=TSharedPtr<FJsonValue>;
constexpr auto PropertiesFile=TEXT("properties.hjson");

class FProfileDocuments final : public IDocumentProvider
{
public:
	FProfileDocuments(const FProfile& InProfile,TSharedRef<IRootProvider> InProperties)
		: Profile(InProfile),Properties(MoveTemp(InProperties)),
		  Entry((Profile.ProfileStateField.IsEmpty() ? FString(TEXT("texture")) : Profile.ProfileStateField)+TEXT(".hjson")) {}
	FString TypeId() const override {return Profile.TypeId;}
	int32 PreparationPhase() const override {return Profile.TypeId==TEXT("sequence") ? 1 : 0;}
	bool PrepareRelated(const FTarget& Target,const TSet<FString>& Files,TUniquePtr<IPreparedWrite>& Out,FIssue& Issue) const override
	{
		if(Profile.TypeId!=TEXT("sequence") || (!Files.IsEmpty() && !Files.Contains(Sequence::Animation::File)))return true;
		Contract::FDiagnostic Error;
		auto* Asset=Cast<ULevelSequence>(LoadAsset(Profile,Target.Package,Error));
		if(!Asset || !BoneAuthoring::Source::NeedsSelectedDefinition(*Asset,Issue))return Issue.Code.IsEmpty();
		return PrepareEdits(Target,{},Out,Issue);
	}
	FString PreferredSearchFile(const FJsonObject& Request) const override
	{
		FString Kind;
		return Profile.TypeId==TEXT("sequence") && Request.TryGetStringField(TEXT("_kind_filter"),Kind) && (Kind==TEXT("rig_control") || Kind==TEXT("bone") || Kind==TEXT("participant"))
			? Sequence::Animation::File : FString();
	}
	bool SeedLocation(const FTarget& Target,const FString& File,const TArray<FString>& Key,const FObject& Document) const override
	{
		if (Profile.TypeId!=TEXT("sequence") || File!=Sequence::Animation::File || Target.Create) return false;
		Contract::FDiagnostic Error;
		auto* Asset=Cast<ULevelSequence>(LoadAsset(Profile,Target.Package,Error));
		return Asset && Sequence::Animation::Seed(*Asset,Key,Document);
	}
	bool ChangesSince(const FTarget& Target,const FString& Directory,const TSet<FString>& Packages,TArray<FDocumentEdit>& Edits,FIssue& Issue) const override
	{
		if (!IDocumentProvider::ChangesSince(Target,Directory,Packages,Edits,Issue)) return false;
		if (Profile.TypeId==TEXT("sequence") && !IFileManager::Get().FileExists(*(Directory / Sequence::Animation::File)))
			Edits.Add({Sequence::Animation::File,{}});
		return true;
	}
	const TCHAR* ShardedEntry() const override {return *Entry;}
	bool SharesCandidateMenu(const FString& File,const TArray<FString>& Key) const override
	{
		if (!File.IsEmpty() && File!=Entry) return false;
		return (Profile.TypeId==TEXT("blackboard") && (Key.IsEmpty() || IsKeyCollection(Key))) ||
			(UsesItemLayout() && (Key.IsEmpty() || IsItemMenu(Key)));
	}
	TArray<FDocumentCollection> Collections() const override
	{
		const FString& StateField=Profile.ProfileStateField;
		TArray<FDocumentCollection> Result{FDocumentCollection::Properties(PropertiesFile,{})};
		if (UsesAiGraph() || Profile.TypeId==TEXT("deformer_graph"))
			Result.Add({Entry,{StateField,TEXT("nodes")},TEXT("node"),true,TEXT("name"),UsesAiGraph()});
		else if (Profile.TypeId==TEXT("blackboard"))
			Result.Add({Entry,{StateField,TEXT("blackboard_keys")},TEXT("blackboard_key"),true,TEXT("name"),true});
		else if (UsesItemLayout())
			Result.Add({Entry,{StateField,TEXT("items")},TEXT("item"),true,TEXT("name"),true});
		else if (Profile.TypeId==TEXT("sequence"))
			Result.Append({
				{Entry,{StateField,TEXT("bindings")},TEXT("binding"),false,TEXT("name")},
				{Entry,{StateField,TEXT("root_tracks")},TEXT("track"),true,TEXT("name")},
				{Entry,{StateField,TEXT("bindings"),TEXT("*"),TEXT("tracks")},TEXT("track"),true,TEXT("name")},
				{Entry,{StateField,TEXT("root_tracks"),TEXT("*"),TEXT("sections")},TEXT("section"),true,TEXT("name"),true},
				{Entry,{StateField,TEXT("bindings"),TEXT("*"),TEXT("tracks"),TEXT("*"),TEXT("sections")},TEXT("section"),true,TEXT("name"),true}
			});
		return Result;
	}
	bool Supports(const UClass& Class) const override {return Properties->Supports(Class);}
	FObject CreationCandidate(const FString& Folder) const override {return Properties->CreationCandidate(Folder);}
	bool MatchesCreation(const FJsonObject& Create) const override {return Properties->MatchesCreation(Create);}
	TArray<FValue> CreationInputs() const override {return Properties->CreationInputs();}
	TSharedPtr<IDraftDeclaration> Declare(const FTarget& Target,FIssue& Issue) const override {return Properties->Declare(Target,Issue);}

	bool CaptureDocuments(const FTarget& Target,const TSet<FString>* Selection,IShardWriter& Writer,FIssue& Issue) const override
	{
		// The blackboard's editable key rows and the reflected Keys/Parent
		// fields share native state. Read both views for the same merge so
		// a successful edit never leaves the other document one save behind.
		if (Selection && Profile.TypeId==TEXT("blackboard")
			&& (Selection->Contains(Entry) || Selection->Contains(PropertiesFile)))
			Selection=nullptr;
		if (!Selection || Selection->Contains(PropertiesFile))
		{
			FObservation Fields;
			if (!Properties->Observe(PropertyTarget(Target),Fields,Issue)
				|| !Writer.Put(PropertiesFile,Fields.Properties.ToSharedRef(),Fields.NativeBindings,Issue)) return false;
		}
		if (Profile.TypeId==TEXT("sequence") && (!Selection || Selection->Contains(Sequence::Animation::File)))
		{
			FObject Source,Bindings;
			if (!AnimationSource(Target,Source,Issue,&Bindings) || !Writer.Put(Sequence::Animation::File,Source.ToSharedRef(),Bindings,Issue)) return false;
		}
		if (Selection && !Selection->Contains(Entry)) return true;
		FObject Document;
		FProfileItemLayout Items;
		AiBehavior::FAiGraphDraftLayout Graph;
		FObject OptimusBindings;
		if (!ReadBusiness(Target,Document,Items,Issue,nullptr,&Graph,&OptimusBindings)) return false;
		const auto Bindings=OptimusBindings ? OptimusBindings : UsesAiGraph() ? Graph.Bindings : UsesItemLayout() ? Items.Bindings : nullptr;
		return Writer.Put(Entry,Document.ToSharedRef(),!Target.Create ? Bindings : nullptr,Issue);
	}
	bool PrepareEdits(const FTarget& Target,const TArray<FDocumentEdit>& Edits,TUniquePtr<IPreparedWrite>& Out,FIssue& Issue) const override
	{
		auto ChangedFields=MakeShared<FJsonObject>();
		FObject Business;
		FObject NativeSequence;
		FObject AnimationDocument;
		FObject CurrentAnimationBindings;
		FProfileItemLayout Items;
		AiBehavior::FAiGraphDraftLayout Graph;
		FObject OptimusBindings;
		TSet<FString> EditedKeys;
		for (const auto& Change:Edits)
		{
			Issue.File=Change.File; Issue.Key=Change.Key;
			if (Change.Key.IsEmpty()) return Reject(Issue,TEXT("Choose an editable field."));
			if (Profile.TypeId==TEXT("sequence") && Change.File==Sequence::Animation::File)
			{
				if (!AnimationDocument && !AnimationSource(Target,AnimationDocument,Issue,&CurrentAnimationBindings)) return false;
				if (Change.Bindings && Change.Key.Num()>=2 && Change.Key[0]==TEXT("targets"))
				{
					FString Opened,Now;
					if (Change.Bindings->TryGetStringField(Change.Key[1],Opened) &&
						(!CurrentAnimationBindings->TryGetStringField(Change.Key[1],Now) || Opened!=Now))
					{Issue.Code=TEXT("animation_target_changed");Issue.Message=TEXT("The selected alias now refers to a different native binding or rig.");return false;}
				}
				bool Delete=false;
				if (Change.Desired && Change.Desired->Type==EJson::Object) Change.Desired->AsObject()->TryGetBoolField(TEXT("$delete"),Delete);
				WriteDraftValue(AnimationDocument,Change.Key,Delete ? nullptr : Change.Desired);
				continue;
			}
			if (Change.File==PropertiesFile)
			{
				if (Change.Key.Num()<2) return Reject(Issue,TEXT("Choose an editable native property."));
				// Field metadata remains the original native declaration. Let the
				// reflection owner prepare its typed value and owned-object references.
				FObservation Current;
				if (!Properties->ObserveFields(PropertyTarget(Target),{FName(*Change.Key[1])},Current,Issue)) return false;
				auto Row=ReadDraftValue(Current.Properties,{Change.Key[0],Change.Key[1]});
				if (!Row) return Reject(Issue,TEXT("The native property is unavailable."));
				const TArray<FString> FieldKey{Change.Key[0],Change.Key[1]};
				if (!ReadDraftValue(ChangedFields,FieldKey)) WriteDraftValue(ChangedFields,FieldKey,Row);
				if (Change.Key.Num()<3 || Change.Key[2]!=TEXT("value")) return Reject(Issue,TEXT("Only the property's value can be edited."));
				WriteDraftValue(ChangedFields,Change.Key,Change.Desired);
				continue;
			}
			const auto& Key=Change.Key[0];
			if (UsesAiGraph() && Key==Profile.ProfileStateField && Change.Key.Num()>=4 &&
				(Change.Key[3]==TEXT("outputs") || (Change.Key[3]==TEXT("inputs") && Change.Key.Num()>=6 && Change.Key[5]!=TEXT("from"))))
				return Reject(Issue,TEXT("Edit a native graph connection through an input's from field."));
			if (Change.File!=Entry || (Key!=Profile.ProfileStateField && Key!=Profile.GenerationInputField))
				return Reject(Issue,TEXT("The selected field is a native observation or document location."));
			if (Profile.TypeId==TEXT("deformer_graph") && Key==Profile.ProfileStateField && Change.Key.Num()>=4 &&
				(Change.Key[3]==TEXT("outputs") || Change.Key[3]==TEXT("name") || (Change.Key[3]==TEXT("inputs") && Change.Key.Num()>=6 && Change.Key[5]!=TEXT("from"))))
				return Reject(Issue,TEXT("Edit the native value, position, settings or an incoming Optimus pin connection."));
			if (!Business && !ReadBusiness(Target,Business,Items,Issue,&NativeSequence,&Graph,&OptimusBindings)) return false;
			bool Remove=false;
			if (Change.Desired && Change.Desired->Type==EJson::Object) Change.Desired->AsObject()->TryGetBoolField(TEXT("$delete"),Remove);
			WriteDraftValue(Business,Change.Key,Remove ? nullptr : Change.Desired);
			EditedKeys.Add(Key);
		}
		if (Profile.TypeId==TEXT("sequence") && !AnimationDocument && (NativeSequence || Edits.IsEmpty()))
		{
			FObject Stored;
			if (!AnimationSource(Target,Stored,Issue,&CurrentAnimationBindings)) return false;
			if (Stored && Stored->HasField(TEXT("bone_animation"))) AnimationDocument=MoveTemp(Stored);
		}
		TUniquePtr<IPreparedWrite> Prepared;
		if (!Properties->Prepare(PropertyTarget(Target),ChangedFields,Prepared,Issue)) return false;
		auto& Write=static_cast<FReflectionDraftWrite&>(*Prepared);
		auto& Request=Write.Request;
		if (!Request.ProviderExtension) Request.ProviderExtension=MakeShared<FJsonObject>();
		ULevelSequence* SequenceAsset=nullptr;
		TSharedPtr<BoneAuthoring::Output::FProducerOutput> Publication;
		if (AnimationDocument)
		{
			if (!BoneAuthoring::Source::CheckOpenedBindings(Edits,*AnimationDocument,CurrentAnimationBindings,Issue)) return false;
			Contract::FDiagnostic Error;
			SequenceAsset=Cast<ULevelSequence>(LoadAsset(Profile,Target.Package,Error));
			if (!SequenceAsset)
			{
				// A factory declaration supplies a schema but has no resolvable scene bindings.
				const TCHAR* Field = AnimationDocument->HasField(TEXT("bone_animation")) ? TEXT("bone_animation") : TEXT("targets");
				Issue = {TEXT("animation_sequence_unavailable"),
					Target.Create
						? FString(TEXT("Apply the new Level Sequence and its scene bindings first. Reopen it, then submit animation.hjson with the output animation draft."))
						: (Error.PublicMessage.IsEmpty() ? FString(TEXT("Reopen the Level Sequence and check its asset path.")) : Error.PublicMessage),
					{Field}};
				Issue.File = Sequence::Animation::File;
				return false;
			}
			const double Start=FPlatformTime::Seconds();
			if (!Sequence::Animation::Validate(*SequenceAsset,AnimationDocument,Issue)) return false;
			UE_LOG(LogTemp,Display,TEXT("Sequence authoring structural_validation_ms=%.3f"),(FPlatformTime::Seconds()-Start)*1000.);
			if (AnimationDocument->HasField(TEXT("bone_animation")))
			{
				if (auto* Batch=BoneAuthoring::Output::FSelectedBatch::Get(true))
				{
					Publication=MakeShared<BoneAuthoring::Output::FProducerOutput>();
					Publication->CaptureBoundary=NativeSequence.IsValid();
					Batch->Producers.Add(SequenceAsset->GetOutermost()->GetName(),Publication);
				}
			}
			Request.ProviderExtension->SetObjectField(Sequence::Animation::Field,AnimationDocument);
		}
		for (const auto& Key:EditedKeys)
		{
			FValue Value=Business->TryGetField(Key);
			if (UsesItemLayout() && Key==Profile.ProfileStateField)
			{
				if (!Value || Value->Type!=EJson::Object || !Items.ToNative(Value->AsObject(),Value,Issue)) return false;
				Write.Bindings.Add(Entry,Items.Bindings);
			}
			else if (UsesAiGraph() && Key==Profile.ProfileStateField)
			{
				if (!Value || Value->Type!=EJson::Object || !Graph.Resolve(Value->AsObject(),Value,Issue)) return false;
				Write.Bindings.Add(Entry,Graph.Bindings);
			}
			else if (OptimusBindings && Key==Profile.ProfileStateField)
			{
				auto Resolved=Value && Value->Type==EJson::Object ? UeAgentDeformerAuthoring::GraphDocument::ResolveDraft(Value->AsObject(),OptimusBindings) : nullptr;
				if (!Resolved) return Reject(Issue,TEXT("Supply the named nodes of the Optimus graph."));
				Value=MakeShared<FJsonValueObject>(Resolved);
				Write.Bindings.Add(Entry,OptimusBindings);
			}
			else if (NativeSequence && Key==Profile.ProfileStateField)
			{
				FObject Resolved;
				if (!Value || Value->Type!=EJson::Object || !Sequence::TransformDraft(NativeSequence,Value->AsObject(),Resolved,Issue)) return false;
				Value=MakeShared<FJsonValueObject>(Resolved);
			}
			Request.ProviderExtension->SetField(Key,Value);
		}
		FAssetApplyResult Preview;
		if (!CheckAssetDraft(Request,Preview))
		{
			AssetEdit::NativeDraftError(Issue, Preview.Diagnostic);
			if (AnimationDocument) Sequence::Animation::LocateIssue(Preview.Diagnostic,Issue);
			return false;
		}
		if (Publication && Publication->CaptureBoundary)
		{
			Publication->CaptureBoundary=false;
			if (!Publication->Staged.IsValid())
				return Reject(Issue,TEXT("The edited native boundary was unavailable for physical sampling."));
		}
		if (SequenceAsset && !BoneAuthoring::Source::PrepareOutputs(*SequenceAsset,*AnimationDocument,Edits,Issue)) return false;
		Request.FinalReadback=[Publication,Package=Target.Package,AnimationDocument](auto& Failure)
		{
			if (!Publication || !Publication->Objects) return true;
			const FString Path=Package+TEXT(".")+FPackageName::GetShortName(Package);
			auto* Loaded=LoadObject<ULevelSequence>(nullptr,*Path);
			FIssue Read;
			if (Loaded && !Sequence::Animation::Verify(*Loaded,AnimationDocument,Failure.Diagnostic))
			{
				Failure.Diagnostic.TargetPath=Package;
				return false;
			}
			if (Loaded && Publication->Objects->Verify(*Loaded,Read)) return true;
			Failure.Diagnostic=Contract::FDiagnostic::Failure(Read.Code.IsEmpty()?TEXT("animation_object_track_missing"):Read.Code,
				Loaded?Read.Message:FString(TEXT("The sequence could not be reopened.")),TEXT("native_readback"));
			Failure.Diagnostic.TargetPath=Package;
			return false;
		};
		if (Publication)
			BoneAuthoring::Output::StageSelected(Request,Write.Bindings);
		Out=MoveTemp(Prepared);
		return true;
	}
	bool Query(const FTarget& Target,const FJsonObject& Request,const TArray<FString>& Key,const FJsonObject* Draft,FObject& Out,FIssue& Issue) const override
	{
		const FObject* At=nullptr;
		FString File,Want;
		if (Request.TryGetObjectField(TEXT("at"),At)) (*At)->TryGetStringField(TEXT("file"),File);
		if (File==PropertiesFile) return Properties->Query(PropertyTarget(Target),Request,Key,Draft,Out,Issue);
		if (Profile.TypeId==TEXT("sequence") && (File==Sequence::Animation::File || !PreferredSearchFile(Request).IsEmpty()) && !Target.Create)
		{
			Contract::FDiagnostic Error;
			auto* Asset=Cast<ULevelSequence>(LoadAsset(Profile,Target.Package,Error));
			if (!Asset) {Issue={Error.Code,Error.PublicMessage};return false;}
			return Sequence::Animation::Query(*Asset,Request,Key,Draft,Out,Issue);
		}
		if (Profile.TypeId==TEXT("deformer_graph") && Key==TArray<FString>{TEXT("graph"),TEXT("nodes")} &&
			Request.TryGetStringField(TEXT("want"),Want) && Want==TEXT("addable"))
		{
			Out=UeAgentDeformerAuthoring::GraphDocument::Candidates(Request,Draft);
			return true;
		}
		if (Profile.TypeId==TEXT("deformer_graph") && Draft && Key.Num()>=3 && Key[0]==TEXT("graph") && Key[1]==TEXT("nodes")
			&& (Key.Num()==3 || Key[3]==TEXT("settings")) && Request.TryGetStringField(TEXT("want"),Want) && Want==TEXT("rules"))
			return UeAgentDeformerAuthoring::GraphDocument::DescribeSettings(Request,Key,Draft,Out,Issue);
		if (UsesItemLayout() && IsItemMenu(Key) && Request.TryGetStringField(TEXT("want"),Want) && Want==TEXT("addable"))
		{
			FObject Document;
			FProfileItemLayout Items;
			if (!ReadBusiness(Target,Document,Items,Issue)) return false;
			return Items.Find(Request,Key,Draft,Out,Issue);
		}
		const bool bKeys=IsKeyCollection(Key);
		const bool bNodes=UsesAiGraph() && (Key.Num()==2 || Key.Num()==4) && Key[0]==TEXT("graph") && Key[1]==TEXT("nodes");
		if ((bKeys || bNodes) && Request.TryGetStringField(TEXT("want"),Want) && Want==TEXT("addable"))
		{
			FObject Document;FProfileItemLayout Items;AiBehavior::FAiGraphDraftLayout Graph;
			if (bNodes && !ReadBusiness(Target,Document,Items,Issue,nullptr,&Graph)) return false;
			Contract::FDiagnostic Error;
			auto Seed=Target.Create ? Declare(Target,Issue) : nullptr;
			auto* Asset=Seed ? Seed->Object() : Target.Create ? nullptr : LoadAsset(Profile,Target.Package,Error);
			if (!Asset) {if (!Error.IsEmpty()) Issue={Error.Code,Error.PublicMessage};return false;}
			if (bKeys) return FindBlackboardKeys(*Asset,Request,Key,Draft,Out,Issue);
			return Graph.Find(*Asset,Request,Key,Draft,Out,Issue);
		}
		if (Profile.TypeId==TEXT("sequence") && Request.TryGetStringField(TEXT("want"),Want) && Want==TEXT("addable") && Key.Num()>=2 && Key[0]==Profile.ProfileStateField)
		{
			if (Key.Last()==TEXT("sections") || Key.Last()==TEXT("keys"))
			{
				FObject Document,Native;FProfileItemLayout Items;
				return ReadBusiness(Target,Document,Items,Issue,&Native) && Native && Sequence::FindSectionOrKey(Native,Request,Key,Out,Issue);
			}
			if ((Key.Num()==2 && Key[1]==TEXT("root_tracks")) || (Key.Num()==4 && Key[1]==TEXT("bindings") && Key[3]==TEXT("tracks")))
			{
				FObject Document;FProfileItemLayout Items;
				if (!Draft && !ReadBusiness(Target,Document,Items,Issue)) return false;
				auto Source=Target;
				const auto Seed=Target.Create ? Declare(Target,Issue) : nullptr;
				if (Target.Create && !Seed) return false;
				if (Seed) Source.Package=Seed->Object()->GetPathName();
				return Sequence::FindTracks(Source,Request,Key,Draft ? Draft : Document.Get(),Out,Issue);
			}
		}
		if (!IDocumentProvider::Query(Target,Request,Key,Draft,Out,Issue)) return false;
		if (Request.TryGetStringField(TEXT("want"),Want) && Want==TEXT("rules") && !Key.IsEmpty())
			Out->GetObjectField(TEXT("rule"))->SetBoolField(TEXT("editable"),Key[0]==Profile.ProfileStateField || Key[0]==Profile.GenerationInputField);
		return true;
	}
private:
	bool IsKeyCollection(const TArray<FString>& Key) const
	{
		return Profile.TypeId==TEXT("blackboard") && Key.Num()==2 &&
			Key[0]==Profile.ProfileStateField && Key[1]==TEXT("blackboard_keys");
	}
	bool IsItemMenu(const TArray<FString>& Key) const
	{
		return Key.Num()>=2 && Key[0]==Profile.ProfileStateField && Key[1]==TEXT("items")
			&& (Key.Num()<=4 || (Profile.TypeId==TEXT("state_tree") && Key.Num()==5 && Key[3]==TEXT("properties")));
	}
	bool AnimationSource(const FTarget& Target,FObject& Document,FIssue& Issue,FObject* Bindings=nullptr) const
	{
		Contract::FDiagnostic Error;
		const auto Seed=Target.Create ? Declare(Target,Issue) : nullptr;
		auto* Asset=Cast<ULevelSequence>(Seed ? Seed->Object() : Target.Create ? nullptr : LoadAsset(Profile,Target.Package,Error));
		if (!Asset) {if (!Error.IsEmpty()) Issue={Error.Code,Error.PublicMessage};return false;}
		if (Bindings)
		{
			*Bindings=MakeShared<FJsonObject>(); TArray<Sequence::Animation::FRigTarget> Targets;
			Sequence::Animation::Discover(*Asset,Targets);
			for (const auto& Rig:Targets) (*Bindings)->SetStringField(Rig.Alias,Rig.NativeId);
			BoneAuthoring::Source::CaptureIds(*Asset,**Bindings);
		}
		return Sequence::Animation::Read(*Asset,Document,Issue);
	}
	const FProfile& Profile;
	TSharedRef<IRootProvider> Properties;
	FString Entry;
	static bool Reject(FIssue& Issue,const TCHAR* Message)
	{Issue.Code=TEXT("invalid_profile_field");Issue.Message=Message;return false;}
	static FTarget PropertyTarget(FTarget Target)
	{
		const FObject* Bound=nullptr;
		Target.Bindings=Target.Bindings && Target.Bindings->TryGetObjectField(PropertiesFile,Bound) ? *Bound : nullptr;
		return Target;
	}
bool UsesItemLayout() const {return Profile.TypeId==TEXT("smart_object") || Profile.TypeId==TEXT("state_tree");}
bool UsesAiGraph() const {return Profile.TypeId==TEXT("behavior_tree") || Profile.TypeId==TEXT("eqs");}
bool ReadBusiness(const FTarget& Target,FObject& Result,FProfileItemLayout& Items,FIssue& Issue,FObject* NativeSequence=nullptr,AiBehavior::FAiGraphDraftLayout* AiGraph=nullptr,FObject* OptimusBindings=nullptr) const
	{
		Contract::FDiagnostic Error;
		// A saved workspace can be applied in a fresh process before OpenNative runs.
		if (!RegisterAuthoring(Error)) {Issue={Error.Code,Error.PublicMessage};return false;}
		const auto Seed=Target.Create ? Declare(Target,Issue) : nullptr;
		auto* Asset=Seed ? Seed->Object() : Target.Create ? nullptr : LoadAsset(Profile,Target.Package,Error);
		if (!Asset) {if (!Error.IsEmpty()) Issue={Error.Code,Error.PublicMessage};return false;}
		Result=MakeShared<FJsonObject>();
		Result->SetStringField(TEXT("properties"),PropertiesFile);
		if (!Profile.ProfileStateField.IsEmpty())
		{
			bool bVisible=false;
			FValue State;
			if (UsesAiGraph())
			{
				if (!AiBehavior::FAiGraphDraftLayout::Read(*Asset,State,Issue)) return false;
				bVisible=true;
			}
			else if (!ProfileState::Read(Profile,*Asset,Target.Package,State,bVisible,Error))
			{Issue={Error.Code,Error.PublicMessage};return false;}
			if (bVisible && State && UsesItemLayout())
			{
				const FObject* Prior=nullptr;
				if (!Target.Create && Target.Bindings) Target.Bindings->TryGetObjectField(Entry,Prior);
				FObject View;
				Items.Declaration=Seed;
				Items.NativeOwner.Reset(Asset);
				Items.Project(State->AsObject(),Prior ? *Prior : nullptr,View);
				Result->SetObjectField(Profile.ProfileStateField,View);
			}
			else if (bVisible && State && UsesAiGraph())
			{
				AiBehavior::FAiGraphDraftLayout Local;
				const FObject* Prior=nullptr;
				if (!Target.Create && Target.Bindings) Target.Bindings->TryGetObjectField(Entry,Prior);
				FObject View;
				(AiGraph ? *AiGraph : Local).Project(*Asset,State->AsObject(),Prior ? *Prior : nullptr,View);
				Result->SetObjectField(Profile.ProfileStateField,View);
			}
			else if (bVisible && State && Profile.TypeId==TEXT("deformer_graph"))
			{
				const FObject* Prior=nullptr;
				if (!Target.Create && Target.Bindings) Target.Bindings->TryGetObjectField(Entry,Prior);
				FObject Local;
				Result->SetObjectField(Profile.ProfileStateField,UeAgentDeformerAuthoring::GraphDocument::ProjectDraft(State->AsObject(),Prior ? *Prior : nullptr,OptimusBindings ? *OptimusBindings : Local));
			}
			else if (bVisible && State && Profile.TypeId==TEXT("sequence"))
			{
				FObject View;
				if (!Sequence::TransformDraft(State->AsObject(),nullptr,View,Issue)) return false;
				if (NativeSequence) *NativeSequence=State->AsObject();
				Result->SetObjectField(Profile.ProfileStateField,View);
			}
			else if (bVisible && State) Result->SetField(Profile.ProfileStateField,State);
		}
		if (!Profile.GenerationInputField.IsEmpty())
		{
			FValue Input,Generated;
			if (!GenerationInput::ReadTemplate(Profile,Input,Error) || !GenerationInput::ReadGeneratedState(Profile,*Asset,Generated,Error))
			{Issue={Error.Code,Error.PublicMessage};return false;}
			Result->SetField(Profile.GenerationInputField,Input);
			// The durable verifier owns the payload digest. Only expose the source
			// dimensions and format required to understand the generated texture.
			const FObject* Signature=nullptr;
			if (Generated && Generated->Type==EJson::Object && Generated->AsObject()->TryGetObjectField(TEXT("source_signature"),Signature))
			{
				(*Signature)->RemoveField(TEXT("top_mip_sha1"));
				Result->SetObjectField(TEXT("generated"),*Signature);
			}
		}
		return true;
	}
};
}
TSharedRef<IRootProvider> WithProfileDocuments(const FProfile& Profile,TSharedRef<IRootProvider> Properties)
{
	if (!Profile.ProfileStateField.IsEmpty() || !Profile.GenerationInputField.IsEmpty())
		return MakeShared<FProfileDocuments>(Profile,Properties);
	return Properties;
}
}
