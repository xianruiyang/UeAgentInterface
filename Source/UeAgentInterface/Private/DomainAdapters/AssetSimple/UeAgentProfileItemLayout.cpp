#include "DomainAdapters/AssetSimple/UeAgentProfileItemLayout.h"
#include "UeAgentAssetSearchText.h"
#include "QueryOwners/AiBehavior/UeAgentAiBehaviorCandidateQuery.h"
#include "Core/Contract/UeAgentDiagnostic.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "Domains/StateTree/Authoring/UeAgentStateTreeDocument.h"
#include "Domains/SmartObject/Authoring/UeAgentSmartObjectDocument.h"
#include "StateTree.h"
#include "SmartObjectDefinition.h"
#include "UeAgentJsonFields.h"
#include "UeAgentEditDiscovery.h"
#include "BehaviorTree/BlackboardData.h"
#include "BehaviorTree/Blackboard/BlackboardKeyType.h"
#include "UObject/Package.h"

namespace UE::UAI::DomainAdapters::AssetSimple
{
namespace
{
using FObject=TSharedPtr<FJsonObject>;
using FValue=TSharedPtr<FJsonValue>;
bool MatchesSelection(const FObject* Select,const QueryOwners::AiBehavior::FAiBehaviorCandidate& Item)
{
	if (Select) for (const auto& Pair:(*Select)->Values)
	{
		const auto* Value=Item.SelectionFields.Find(UaiJson::Name(Pair.Key));
		if (!Value || Pair.Value->Type!=EJson::String || !Value->Equals(Pair.Value->AsString(),ESearchCase::IgnoreCase)) return false;
	}
	return true;
}
const TCHAR* References[]={TEXT("parent"),TEXT("source"),TEXT("target"),TEXT("linked_slot"),TEXT("linked_state"),TEXT("color_ref")};
FString Field(const FObject& Row,const TCHAR* Name)
{
	FString Value;
	Row->TryGetStringField(Name,Value);
	return Value;
}
FObject Copy(const FObject& Object)
{
	auto Result=MakeShared<FJsonObject>();
	Result->Values=Object->Values;
	return Result;
}
bool Invalid(AssetEdit::FIssue& Issue,const TCHAR* Message)
{
	Issue.Code=TEXT("invalid_tree_item");Issue.Message=Message;return false;
}
FObject NamedFields(const FObject& Descriptor)
{
	auto Fields=MakeShared<FJsonObject>();
	const TArray<FValue>* Rows=nullptr;
	if (Descriptor->TryGetArrayField(TEXT("properties"),Rows))
		for (const auto& Value:*Rows)
		{
			const auto Row=Value->AsObject();
			if (const auto V=Row->TryGetField(TEXT("value"))) Fields->SetField(Field(Row,TEXT("property_path")),V);
		}
	return Fields;
}
bool RestoreFields(const FObject& Fields,const FObject& Original,FObject& Result,AssetEdit::FIssue& Issue)
{
	TArray<FValue> Restored;
	TSet<FString> Known;
	for (const auto& Descriptor:Original->GetArrayField(TEXT("properties")))
	{
		auto Row=Copy(Descriptor->AsObject());
		const auto Name=Field(Row,TEXT("property_path"));
		Known.Add(Name);
		if (auto Authored=Fields->TryGetField(Name)) Row->SetField(TEXT("value"),Authored);
		Restored.Add(MakeShared<FJsonValueObject>(Row));
	}
	for (const auto& Pair:Fields->Values) if (!Known.Contains(UaiJson::Name(Pair.Key))) return Invalid(Issue,TEXT("The field does not exist on this native item type."));
	Result=Copy(Original);
	Result->SetArrayField(TEXT("properties"),Restored);
	return true;
}
}
bool FindBlackboardKeys(UObject& Asset,const FJsonObject& Request,const TArray<FString>& Key,
	const FJsonObject* Draft,FObject& Out,AssetEdit::FIssue& Issue)
{
	using namespace QueryOwners::AiBehavior;
	FAiBehaviorCandidateQueryResult Menu;
	Contract::FDiagnostic Error;
	// Enumerate the native picker once for this request, including unloaded subclasses.
	if (!TryQueryAiBehaviorCandidates(Asset,{},Menu,Error))
		return AssetEdit::NativeDraftError(Issue, Error);
	const auto& Board=*CastChecked<UBlackboardData>(&Asset);
	TSet<FName> Used;
	const FObject* State=nullptr;
	const FObject* Keys=nullptr;
	if (Draft && Draft->TryGetObjectField(Key[0],State) && (*State)->TryGetObjectField(Key[1],Keys))
	{
		for (const auto& Pair:(*Keys)->Values)
		{
			FString Name=UaiJson::Name(Pair.Key);
			Used.Add(FName(*Name));
			const FObject* Item=nullptr;
			if (Pair.Value->TryGetObject(Item) && (*Item)->TryGetStringField(TEXT("name"),Name)) Used.Add(FName(*Name));
		}
	}
	else for (const auto& Item:Board.Keys) Used.Add(Item.EntryName);
#if WITH_EDITORONLY_DATA
	for (const auto& Item:Board.ParentKeys) Used.Add(Item.EntryName);
#endif
	// The display label is localized. Keep the native class suffix searchable
	// and use the exact class that ApplyDocument accepts on an existing key.
	const FString Prefix=UBlackboardKeyType::StaticClass()->GetName()+TEXT("_");
	TArray<TPair<FString,const FAiBehaviorCandidate*>> Candidates;
	for (const auto& Item:Menu.Candidates)
	{
		if (!Item.bSupported || Item.PayloadType.IsEmpty()) continue;
		FString Name=Item.SelectionFields.FindRef(TEXT("class"));
		if (!Item.PayloadType.StartsWith(TEXT("/Script/")) || !Name.RemoveFromStart(Prefix))
			Name=Item.Label.IsEmpty() ? Item.Name : Item.Label;
		Candidates.Emplace(MoveTemp(Name),&Item);
	}
	auto Lookup=[&](const FJsonObject& Single)
	{
		FString Text;Single.TryGetStringField(TEXT("text"),Text);
		const UE::UAI::FAssetSearchText SearchText(Text);
		bool Include=false;Single.TryGetBoolField(TEXT("template"),Include);
		const FObject* Select=nullptr;
		Single.TryGetObjectField(TEXT("select"),Select);
		TArray<FValue> Rows;
		const auto Indices=SearchText.Representatives(Candidates.Num(),
			[&](int32 I) -> const FString& { return Candidates[I].Value->PayloadType; },
			[&](int32 I) -> const FString& { return Candidates[I].Key; },
			[&](int32 I)
			{
				const auto& Pair=Candidates[I];
				const auto* Item=Pair.Value;
				return MatchesSelection(Select,*Item)
					&& SearchText.MatchesAny({Pair.Key,Item->Name,Item->Label,Item->PayloadType});
			});
		TMap<FString,TArray<const FAiBehaviorCandidate*>> Groups;
		for (int32 I : Indices)
		{
			const auto& Pair=Candidates[I];
			FString Title=Pair.Key;
			SearchText.PreferTitle(Title,Pair.Value->Label);
			SearchText.PreferTitle(Title,Pair.Value->Name);
			Groups.FindOrAdd(Title).Add(Pair.Value);
		}
		for (const auto& Group:Groups)
		{
			const FAiBehaviorCandidate* Match=nullptr;
			TArray<FValue> Choices;
			for (const auto* Item:Group.Value)
			{
				auto Choice=MakeShared<FJsonObject>();
				Choice->SetStringField(TEXT("class_source"),Item->SelectionFields.FindRef(TEXT("class_source")));
				Choices.Add(MakeShared<FJsonValueObject>(Choice));
				Match=Item;
			}
			if (!Match) continue;
			auto Row=MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("name"),Group.Key);
			if (Choices.Num()>1) Row->SetArrayField(TEXT("choose"),MoveTemp(Choices));
			else if (Include || Select)
			{
				const auto Alias=AssetEdit::AvailableKey(Group.Key,{},[&](const FString& Name){return Used.Contains(FName(*Name));});
				auto Body=MakeShared<FJsonObject>();
				Body->SetStringField(TEXT("key_type_class"),Match->PayloadType);
				AssetEdit::SetCandidateEntry(*Row,MakeShared<FJsonObject>(*Single.GetObjectField(TEXT("at"))),Alias,Body);
				Used.Add(FName(*Alias));
			}
			Rows.Add(MakeShared<FJsonValueObject>(Row));
		}
		auto Result=MakeShared<FJsonObject>();
		const bool Suggest=Rows.IsEmpty() && !Select && !Text.IsEmpty();
		Result->SetArrayField(TEXT("items"),MoveTemp(Rows));
		if (Suggest)
		{
			FAssetNameSuggestions Suggestions(Text);
			for (const auto& Pair : Candidates) Suggestions.Offer(Pair.Key,Pair.Value->PayloadType);
			AssetEdit::SuggestCandidateNames(*Result,Suggestions.Names());
		}
		return Result;
	};
	Out=Request.HasField(TEXT("_candidate_names")) ? AssetEdit::ResolveCandidateNames(Request,Lookup) : Lookup(Request);
	return Out.IsValid();
}

void FProfileItemLayout::Project(const FObject& State,const FObject& Previous,FObject& Document)
{
	Original=State;
	Document=Copy(State);
	Document->RemoveField(TEXT("bindable_structs"));
	const auto Items=State->GetObjectField(TEXT("items"));
	TMap<FString,FString> Prior;
	TSet<FString> Reserved;
	if (Previous) for (const auto& Row:Previous->Values) if (Items->HasField(Row.Value->AsString()))
	{ Prior.Add(Row.Value->AsString(),UaiJson::Name(Row.Key));Reserved.Add(UaiJson::Name(Row.Key)); }
	TArray<FString> Keys;
	UaiJson::GetKeys(Items->Values, Keys);
	Keys.Sort([&](const FString& A,const FString& B){
		const auto Left=Items->GetObjectField(A),Right=Items->GetObjectField(B);
		const int32 OrderA=Left->GetIntegerField(TEXT("index")),OrderB=Right->GetIntegerField(TEXT("index"));
		return OrderA==OrderB ? A<B : OrderA<OrderB;
	});
	for (const auto& Id:Keys)
	{
		const auto Row=Items->GetObjectField(Id);
		FString Alias=Prior.FindRef(Id);
		if (Alias.IsEmpty())
		{
			Alias=(Id==TEXT("root") || Id==TEXT("parameters") || Id==TEXT("schema_settings") || Id==TEXT("editor_settings")) ? Id : Field(Row,TEXT("label"));
			if (Alias.IsEmpty() || Alias==TEXT("None")) Alias=Field(Row,TEXT("kind"));
			const auto Base=Alias;
			for (int32 Suffix=2;Reserved.Contains(Alias);++Suffix) Alias=Base+TEXT("#")+LexToString(Suffix);
		}
		Reserved.Add(Alias);
		PublicById.Add(Id,Alias);Bindings->SetStringField(Alias,Id);
	}
	auto Published=MakeShared<FJsonObject>();
	for (const auto& Id:Keys)
	{
		const auto Row=Copy(Items->GetObjectField(Id));
		for (const TCHAR* Machine:{TEXT("id"),TEXT("native_id"),TEXT("binding_state"),TEXT("source_path_state"),TEXT("target_path_state")}) Row->RemoveField(Machine);
		if (Field(Row,TEXT("kind"))==TEXT("behavior")) Row->RemoveField(TEXT("object_name"));
		for (const auto* Ref:References) if (const auto* Alias=PublicById.Find(Field(Row,Ref))) Row->SetStringField(Ref,*Alias);
		const FObject* Descriptor=nullptr;
		if (Row->TryGetObjectField(TEXT("properties"),Descriptor)) Row->SetObjectField(TEXT("properties"),NamedFields(*Descriptor));
		Published->SetObjectField(PublicById.FindChecked(Id),Row);
	}
	Document->SetObjectField(TEXT("items"),Published);
}
bool FProfileItemLayout::Find(const FJsonObject& Request,const TArray<FString>& Key,const FJsonObject* Draft,FObject& Out,AssetEdit::FIssue& Issue) const
{
	using namespace QueryOwners::AiBehavior;
	const bool Tree=NativeOwner->IsA<UStateTree>();
	const bool IsFunction=Tree && Key.Num()==5;
	FAiBehaviorCandidateContext Context;
	Context.bTargetMenu=true;
	Context.bItemCollection=Tree && !IsFunction;
	Context.ParentAlias=Key.Num()>2 ? Key[2] : Tree ? TEXT("") : TEXT("root");
	if (!Context.ParentAlias.IsEmpty() && (Tree || Context.ParentAlias!=TEXT("root")))
		FGuid::Parse(Field(Bindings,*Context.ParentAlias),Context.StateTreeParentId);
	if (IsFunction)
	{
		Context.AttachmentKind=TEXT("property_function");
		Context.TargetPath=Key[4];
		// Draft properties qualify a leaf by the storage object. StateTree's binding owner
		// already identifies the instance, so pass the native relative path to its resolver.
		Context.TargetPath.RemoveFromStart(TEXT("instance."));
	}
	else if (Key.Num()==4)
	{
		Context.AttachmentKind=Key[3];
		if (Tree && (Key[3]==TEXT("global_task") || Key[3]==TEXT("evaluator")) && Key[2]==TEXT("root"))
			Context.ParentAlias.Reset();
	}
	FAiBehaviorCandidateQueryResult Menu;
	Contract::FDiagnostic Error;
	if (!TryQueryAiBehaviorCandidates(*NativeOwner,{},Menu,Error,{},Context))
		return AssetEdit::NativeDraftError(Issue, Error);
	TMap<FString,int32> Counts;
	for (const auto& Item:Menu.Candidates) ++Counts.FindOrAdd(Item.Name);
	const FObject* At=nullptr;
	Request.TryGetObjectField(TEXT("at"),At);
	const FObject* State=nullptr;
	const FObject* Authored=nullptr;
	if (Draft && Draft->TryGetObjectField(Key[0],State)) (*State)->TryGetObjectField(TEXT("items"),Authored);
	TSet<FString> Reserved;
	auto AliasFor=[&](const FString& Base)
	{
		auto Alias=AssetEdit::AvailableKey(Base,{},[&](const FString& Name)
		{return Reserved.Contains(Name) || Bindings->HasField(Name) || (Authored && (*Authored)->HasField(Name));});
		Reserved.Add(Alias);
		return Alias;
	};
	auto Lookup=[&](const FJsonObject& Single)
	{
		FString Search;Single.TryGetStringField(TEXT("text"),Search);
		const FObject* Select=nullptr;Single.TryGetObjectField(TEXT("select"),Select);
		bool Include=false;Single.TryGetBoolField(TEXT("template"),Include);
		TArray<FValue> Rows;
		for (const auto& Item:Menu.Candidates)
		{
			if (!MatchesMenuQuery(Item,Search) || !MatchesSelection(Select,Item)) continue;
			const FString Output=Item.SelectionFields.FindRef(TEXT("output"));
			const FString Type=Item.SelectionFields.FindRef(TEXT("type"));
			auto Row=MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("name"),Item.Name);
			if (Counts.FindRef(Item.Name)>1 && !Type.IsEmpty()) Row->SetStringField(TEXT("type"),Type);
			if (!Output.IsEmpty()) Row->SetStringField(TEXT("output"),Output);
			if (!Item.bSupported) Row->SetStringField(TEXT("pending"),Item.SupportReason);
			else if (At && (Include || Select))
			{
				auto Where=MakeShared<FJsonObject>(**At);
				Where->SetArrayField(TEXT("key"),{MakeShared<FJsonValueString>(Key[0]),MakeShared<FJsonValueString>(TEXT("items"))});
				auto Candidate=MakeShared<FJsonObject>();
				Candidate->SetStringField(TEXT("name"),Item.Name);
				if (Counts.FindRef(Item.Name)>1 && !Type.IsEmpty())
				{
					auto Selection=MakeShared<FJsonObject>();
					if (const FString* Path=Item.SelectionFields.Find(TEXT("type_source")))
						Selection->SetStringField(TEXT("type_source"),*Path);
					else Selection->SetStringField(TEXT("type"),Type);
					Candidate->SetObjectField(TEXT("select"),Selection);
				}
				const FString Alias=AliasFor(Item.Name);
				auto Entry=MakeShared<FJsonObject>();
				auto NewItem=MakeShared<FJsonObject>();
				NewItem->SetObjectField(TEXT("candidate"),Candidate);
				if (Item.Kind!=TEXT("smart_object_binding") && !Context.ParentAlias.IsEmpty())
					NewItem->SetStringField(TEXT("parent"),Context.ParentAlias);
				if (!Item.MenuPlacement.IsEmpty()) NewItem->SetStringField(TEXT("placement"),Item.MenuPlacement);
				if (Item.Kind==TEXT("state_tree_binding"))
				{
					for (const TCHAR* Name:{TEXT("source"),TEXT("source_path"),TEXT("target"),TEXT("target_path")})
						NewItem->SetStringField(Name,TEXT(""));
				}
				Entry->SetObjectField(Alias,NewItem);
				if (IsFunction)
				{
					auto Binding=MakeShared<FJsonObject>();
					auto Choice=MakeShared<FJsonObject>();
					Choice->SetStringField(TEXT("name"),TEXT("Binding"));
					Binding->SetObjectField(TEXT("candidate"),Choice);
					Binding->SetStringField(TEXT("source"),Alias);
					Binding->SetStringField(TEXT("source_path"),Output);
					Binding->SetStringField(TEXT("target"),Context.ParentAlias);
					Binding->SetStringField(TEXT("target_path"),Context.TargetPath);
					Entry->SetObjectField(AliasFor(Alias+TEXT("Binding")),Binding);
				}
				Row->SetObjectField(TEXT("entry"),Entry);
				Row->SetObjectField(TEXT("into"),Where);
			}
			Rows.Add(MakeShared<FJsonValueObject>(Row));
		}
		auto Result=MakeShared<FJsonObject>();
		const bool Suggest=Rows.IsEmpty() && !Select && !Search.IsEmpty();
		Result->SetArrayField(TEXT("items"),MoveTemp(Rows));
		if (Suggest)
		{
			FAssetNameSuggestions Suggestions(Search);
			for (const auto& Item : Menu.Candidates) if (Item.bSupported) Suggestions.Offer(Item.Name);
			AssetEdit::SuggestCandidateNames(*Result,Suggestions.Names());
		}
		return Result;
	};
	Out=Request.HasField(TEXT("_candidate_names")) ? AssetEdit::ResolveCandidateNames(Request,Lookup) : Lookup(Request);
	return Out.IsValid();
}

bool FProfileItemLayout::ToNative(const FObject& Document,FValue& Native,AssetEdit::FIssue& Issue)
{
	const FObject* Authored=nullptr;
	if (!Document || !Document->TryGetObjectField(TEXT("items"),Authored)) return Invalid(Issue,TEXT("The tree requires a named items collection."));
	const auto Existing=Original->GetObjectField(TEXT("items"));
	auto Result=Copy(Original);
	auto Items=MakeShared<FJsonObject>();
	auto* Tree=Cast<UStateTree>(NativeOwner.Get());
	auto* Definition=Cast<USmartObjectDefinition>(NativeOwner.Get());
	TMap<FString,FObject> Defaults;
	TMap<FString,FString> ChangedBindings;
	TMap<FString,int32> NextIndices;
	auto Group=[](const FObject& Item)
	{
		return Field(Item,TEXT("kind")) + TEXT("|") + Field(Item,TEXT("parent")) + TEXT("|") + Field(Item,TEXT("placement"));
	};
	for (const auto& Pair:Existing->Values)
	{
		const auto Row=Pair.Value->AsObject();
		int32 Index=0;
		if (Row->TryGetNumberField(TEXT("index"),Index))
		{
			int32& Next=NextIndices.FindOrAdd(Group(Row));
			Next=FMath::Max(Next,Index+1);
		}
	}
	auto Failure=[&](const FString& Key,const Contract::FDiagnostic& Error)
	{
		Issue.Key={Tree?TEXT("state_tree"):TEXT("smart_object"),TEXT("items"),Key};
		return AssetEdit::NativeDraftError(Issue, Error);
	};
	for (const auto& FieldValue:Document->Values) if (FieldValue.Key!=TEXT("items")) Result->SetField(FieldValue.Key,FieldValue.Value);
	for (const auto& Pair:(*Authored)->Values)
	{
		const FObject* Row=nullptr;
		if (!Pair.Value->TryGetObject(Row)) return Invalid(Issue,TEXT("A tree item requires a named declaration."));
		if (!Bindings->HasField(Pair.Key))
		{
			const FString Key=UaiJson::Name(Pair.Key);
			FObject Seed;
			if ((*Row)->HasField(TEXT("candidate")))
			{
				Contract::FDiagnostic Error;
				if (Tree)
				{
					FGuid Receiver;
					FString TargetPath,Output;
					if (Field(*Row,TEXT("placement"))==TEXT("property_function"))
					{
						for(const auto& Entry:(*Authored)->Values)
						{
							const FObject* Binding=nullptr;
							if (!Entry.Value->TryGetObject(Binding) || Field(*Binding,TEXT("source"))!=Key) continue;
							const FString TargetId=Field(Bindings, *Field(*Binding,TEXT("target")));
							if (Existing->HasField(TargetId)) FGuid::Parse(TargetId,Receiver);
							TargetPath=Field(*Binding,TEXT("target_path"));
							Output=Field(*Binding,TEXT("source_path"));
							break;
						}
					}
					FObject Parameters;
					if (!UeAgentStateTreeAuthoring::BuildDraftTreeItem(*Tree,Key,*Row,Receiver,TargetPath,Output,Seed,Parameters,Error))
						return Failure(Key,Error);
					if (Parameters) Items->SetObjectField(Field(Parameters,TEXT("id")),Parameters);
				}
				else if (Definition)
				{
					const FString Parent = Field(*Row, TEXT("parent"));
					FGuid Slot;
					const FString ParentId = Field(Bindings, *Parent);
					if (Existing->HasField(ParentId)) FGuid::Parse(ParentId, Slot);
					if (!UeAgentSmartObjectAuthoring::BuildDraftDefinitionItem(*Definition, Key, *Row, Slot, Seed, Error))
						return Failure(Key,Error);
				}
				if (!Seed) return Invalid(Issue,TEXT("No native item defaults exist at this location."));
				Defaults.Add(Key,Seed);
			}
			const auto Kind=Field(Seed?Seed:*Row,TEXT("kind"));
			const auto Id=FGuid::NewGuid().ToString(EGuidFormats::DigitsWithHyphensLower);
			const auto NativeId=Seed ? Field(Seed,TEXT("id")) : FString();
			Bindings->SetStringField(Pair.Key,!NativeId.IsEmpty()?NativeId:Kind==TEXT("color") ? TEXT("color:")+Id : Id);
		}
	}
	for (const auto& Pair:(*Authored)->Values)
	{
		const auto Source=Pair.Value->AsObject();
		const FString AliasKey=UaiJson::Name(Pair.Key);
		const auto Seed=Defaults.FindRef(AliasKey);
		const auto Kind=Field(Seed?Seed:Source,TEXT("kind"));
		auto Id=Bindings->GetStringField(Pair.Key);
		const FObject* Before=nullptr;
		Existing->TryGetObjectField(Id,Before);
		auto Row=Before ? Copy(*Before) : Seed ? Copy(Seed) : MakeShared<FJsonObject>();
		for (const auto& Val:Source->Values)
			if (Val.Key!=TEXT("properties") && Val.Key!=TEXT("candidate")) Row->SetField(Val.Key,Val.Value);
		for (const auto* Ref:References)
		{
			const auto Alias=Field(Source,Ref);
			if (!Alias.IsEmpty())
			{
				FString Target;
				if (!Bindings->TryGetStringField(Alias,Target)) return Invalid(Issue,TEXT("An item reference does not resolve in this tree."));
				Row->SetStringField(Ref,Target);
			}
		}
		if (Seed && !Source->HasField(TEXT("index")))
			Row->SetNumberField(TEXT("index"),NextIndices.FindOrAdd(Group(Row))++);
		if (Tree && Kind==TEXT("binding"))
		{
			Contract::FDiagnostic Error;
			bool bChanged = false;
			if (!UeAgentStateTreeAuthoring::UpdateDraftBindingPaths(Row,Before?*Before:nullptr,bChanged,Error)) return Failure(AliasKey,Error);
			if (bChanged) ChangedBindings.Add(AliasKey, Before ? Id : TEXT("binding:")+Field(Row,TEXT("target"))+TEXT(":")+Field(Row,TEXT("target_path")));
		}
		if (Kind==TEXT("behavior"))
		{
			Id=TEXT("behavior:")+Field(Row,TEXT("parent"))+TEXT(":")+LexToString(Row->GetIntegerField(TEXT("index")));
			// Seed is the actual native default, including the unique inline behavior name.
			// A transient-package counter can restart and alias an existing saved child.
			if (!Before && !Seed)
				Row->SetStringField(TEXT("object_name"), Field(Row,TEXT("class_path")).IsEmpty() ? FString()
					: TEXT("Behavior_") + FGuid::NewGuid().ToString(EGuidFormats::Digits));
		}
		if (Kind==TEXT("binding") && !Before) Id=TEXT("binding:")+Field(Row,TEXT("target"))+TEXT(":" )+Field(Row,TEXT("target_path"));
		Row->SetStringField(TEXT("id"),Id);
		Bindings->SetStringField(Pair.Key,Id);
		const FObject* Fields=nullptr;
		if (Source->TryGetObjectField(TEXT("properties"),Fields))
		{
			const FObject* Descriptor=nullptr;
			FObject Restored;
			const auto SourceItem=Before ? *Before : Seed;
			if (!SourceItem || !SourceItem->TryGetObjectField(TEXT("properties"),Descriptor))
			{ if (!(*Fields)->Values.IsEmpty()) return Invalid(Issue,TEXT("Save the native item to expose its concrete properties.")); }
			else if (!RestoreFields(*Fields,*Descriptor,Restored,Issue)) return false;
			else Row->SetObjectField(TEXT("properties"),Restored);
		}
		Items->SetObjectField(Id,Row);
	}
	Result->SetObjectField(TEXT("items"),Items);
	Native=MakeShared<FJsonValueObject>(Result);
	if (Tree && !ChangedBindings.IsEmpty())
	{
		FString BadKey;
		Contract::FDiagnostic Error;
		if (!UeAgentStateTreeAuthoring::ResolveDraftBindings(*Tree,Native,ChangedBindings,BadKey,Error))
			return Failure(BadKey,Error);
	}
	return true;
}
}
