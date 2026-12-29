#include "UeAgentDocumentProvider.h"
#include "UeAgentAssetSearchText.h"
#include "AssetEditDocuments.h"
#include "UeAgentEditDiscovery.h"
#include "UeAgentJsonFields.h"

namespace UE::UAI::AssetEdit
{
	thread_local FScopedNativeRules* FScopedNativeRules::Active=nullptr;

	void AppendParameterMatches(const FJsonObject& Document, const FString& Root,
		const FString& File, const FString& Text, TArray<TSharedPtr<FJsonValue>>& Items)
	{
		const TSharedPtr<FJsonObject>* Parameters = nullptr;
		if (!Document.TryGetObjectField(TEXT("parameters"), Parameters)) return;
		AppendNamedMatches(**Parameters,Root,{File,{TEXT("parameters")},TEXT("parameter"),false,TEXT("name")},Text,Items);
	}

	TSharedPtr<FJsonValue> ReadDraftValue(const TSharedPtr<FJsonObject>& Root,const TArray<FString>& Key)
	{
		if (!Root) return nullptr;
		TSharedPtr<FJsonValue> V = MakeShared<FJsonValueObject>(Root);
		for (const auto& Part : Key)
		{
			if (!V) return nullptr;
			if (V->Type == EJson::Object && V->AsObject()) V=V->AsObject()->TryGetField(Part);
			else if (V->Type == EJson::Array)
			{
				int32 Index=INDEX_NONE;
				if (!LexTryParseString(Index,*Part) || !V->AsArray().IsValidIndex(Index)) return nullptr;
				V=V->AsArray()[Index];
			}
			else return nullptr;
		}
		return V;
	}
	bool IsDraftRemoval(const TSharedPtr<FJsonValue>& Value)
	{
		const TSharedPtr<FJsonObject>* Row = nullptr;
		return Value && Value->TryGetObject(Row) && (*Row)->HasTypedField<EJson::Boolean>(TEXT("$delete"))
			&& (*Row)->GetBoolField(TEXT("$delete"));
	}

	void WriteDraftValue(const TSharedPtr<FJsonObject>& Root,const TArray<FString>& Key,const TSharedPtr<FJsonValue>& Value)
	{
		if (!Root || Key.IsEmpty()) return;
		using FValue=TSharedPtr<FJsonValue>;
		const auto Update=[&](const auto& Self,const FValue& Node,int32 Depth)->FValue
		{
			if (Depth==Key.Num()) return Value;
			if (Node && Node->Type==EJson::Array)
			{
				auto Items=Node->AsArray();
				int32 Index;
				if (!LexTryParseString(Index,*Key[Depth]) || !Items.IsValidIndex(Index)) return Node;
				auto Child=Self(Self,Items[Index],Depth+1);
				if (Child) Items[Index]=Child;
				else Items.RemoveAt(Index);
				return MakeShared<FJsonValueArray>(MoveTemp(Items));
			}
			// Projected siblings may share equal native values. Only the selected path is writable.
			auto Object=Depth==0 ? Root : MakeShared<FJsonObject>();
			if (Depth!=0 && Node && Node->Type==EJson::Object)
				Object->Values=Node->AsObject()->Values;
			auto Child=Self(Self,Object->TryGetField(Key[Depth]),Depth+1);
			if (Child) Object->SetField(Key[Depth],Child);
			else Object->RemoveField(Key[Depth]);
			return MakeShared<FJsonValueObject>(Object);
		};
		Update(Update,MakeShared<FJsonValueObject>(Root),0);
	}
	namespace
	{
		using FObject=TSharedPtr<FJsonObject>;
		using FValue=TSharedPtr<FJsonValue>;
		class FNativeDocuments final : public IShardWriter
		{
		public:
			TMap<FString,FObject> Content;
			TMap<FString,FObject> Bindings;
			bool Put(const FString& File,const TSharedRef<FJsonObject>& Values,const FObject& Ids,FIssue&) override
			{
				Content.Add(File,Values);
				if (Ids) Bindings.Add(File,Ids);
				return true;
			}
			void TrackPackage(const FString&) override {}
		};

	}
	bool IDocumentProvider::ObserveShards(const FTarget& Target,IShardWriter& Writer,FIssue& Issue) const
	{
		if (!Target.Create) Writer.TrackPackage(Target.Package);
		return CaptureDocuments(Target,nullptr,Writer,Issue);
	}
	bool IDocumentProvider::ObserveEdits(const FTarget& Target,TArray<FDocumentEdit>& Edits,FIssue& Issue) const
	{
		if (Target.Create)
		{
			for (auto& Edit : Edits) Edit.Current=Edit.Opened;
			return true;
		}
		TSet<FString> Files;
		for (const auto& Edit : Edits) Files.Add(Edit.File);
		FNativeDocuments Native;
		if (!CaptureDocuments(Target,&Files,Native,Issue)) return false;
		for (auto& Edit : Edits) Edit.Current=ReadDraftValue(Native.Content.FindRef(Edit.File),Edit.Key);
		return true;
	}
	bool IDocumentProvider::ObserveAffected(const FTarget& Target,TArray<FDocumentEdit>& Edits,FIssue& Issue) const
	{
		TSet<FString> Files;
		for (const auto& Edit : Edits) Files.Add(Edit.File);
		FNativeDocuments Native;
		if (!CaptureDocuments(Target,&Files,Native,Issue)) return false;
		if (auto* Shared=FScopedNativeRules::Find(*this,Target)) Shared->Documents=Native.Content;
		TArray<FDocumentEdit> Actual;
	for (const auto& File : Files)
		if (!Native.Content.Contains(File) && Target.Bindings && Target.Bindings->HasField(File)) Actual.Add({File,{}});
		for (const auto& File : Native.Content)
			for (const auto& Key : File.Value->Values)
				Actual.Add({File.Key,{UaiJson::Name(Key.Key)},nullptr,nullptr,Key.Value,Native.Bindings.FindRef(File.Key)});
		Edits=MoveTemp(Actual);
		return true;
	}
	bool IDocumentProvider::ChangesSince(const FTarget& Target,const FString&,const TSet<FString>& DiskChanges,
		TArray<FDocumentEdit>& Edits,FIssue&) const
	{
		if (!DiskChanges.Contains(Target.Package)) return true;
		// If native changes were prepared in the current call, the domain may add its affected dependents.
		// For an independently saved package compare its bound documents, preserving authored differences.
		if (Edits.IsEmpty() && Target.Bindings)
			for (const auto& File : Target.Bindings->Values) Edits.Add({UaiJson::Name(File.Key),{}});
		const FString Entry = ShardedEntry();
		if (!Edits.ContainsByPredicate([&](const FDocumentEdit& Edit) {
			return Edit.Key.IsEmpty() && Edit.File.Equals(Entry, ESearchCase::CaseSensitive);
		})) Edits.Add({Entry,{}});
		return true;
	}
	bool IDocumentProvider::Observe(const FTarget&,FObservation&,FIssue& Issue) const
	{ Issue={TEXT("document_required"),TEXT("Select a native asset document.")}; return false; }
	bool IDocumentProvider::Prepare(const FTarget&,const TSharedRef<FJsonObject>&,TUniquePtr<IPreparedWrite>&,FIssue& Issue) const
{ Issue={TEXT("document_required"),TEXT("Select editable locations within the native documents.")}; return false; }
bool IDocumentProvider::Query(const FTarget& Target,const FJsonObject& Request,const TArray<FString>& Key,
	const FJsonObject* Draft,TSharedPtr<FJsonObject>& Out,FIssue& Issue) const
{
	FString File=ShardedEntry(),Root=Target.Package,Want=TEXT("existing"),Text;
	const FObject* At=nullptr;
	if (Request.TryGetObjectField(TEXT("at"),At)) {(*At)->TryGetStringField(TEXT("root"),Root);(*At)->TryGetStringField(TEXT("file"),File);}
	else Request.TryGetStringField(TEXT("at"),Root);
	Request.TryGetStringField(TEXT("want"),Want);Request.TryGetStringField(TEXT("text"),Text);
	const UE::UAI::FAssetSearchText SearchText(Text);
	FObject Document;
	if (Draft) Document=MakeShared<FJsonObject>(*Draft);
	else
	{
			auto* Shared=Want==TEXT("rules") ? FScopedNativeRules::Find(*this,Target) : nullptr;
			const FObject* Observed=Shared ? Shared->Documents.Find(File) : nullptr;
			if (Observed) Document=*Observed;
			else
			{
				TSet<FString> Selected{File};FNativeDocuments Native;
				if (!CaptureDocuments(Target,&Selected,Native,Issue)) return false;
				Document=Native.Content.FindRef(File);
				if (Shared) Shared->Documents.Add(File,Document);
			}
	}
	auto V=Document ? ReadDraftValue(Document,Key) : nullptr;
	if (!V) {Issue={TEXT("location_not_found"),TEXT("The selected location is unavailable."),Key};Issue.File=File;return false;}
	Out=MakeShared<FJsonObject>();
	auto Address=[&](const TArray<FString>& Path)
	{
		auto Location=MakeShared<FJsonObject>();Location->SetStringField(TEXT("root"),Root);Location->SetStringField(TEXT("file"),File);
		TArray<FValue> Parts;for (const auto& P:Path) Parts.Add(MakeShared<FJsonValueString>(P));
		Location->SetArrayField(TEXT("key"),MoveTemp(Parts));return Location;
	};
	if (Want==TEXT("rules"))
	{
		// Expose the same directory on saved members as on creation prototypes.
		// Keep the existing raw observation available to SDK readers.
		if (TryDescribePropertyDirectory(Document,Key,Request,*Out))
		{
			auto Directory = Out->GetObjectField(TEXT("rule"));
			Directory->SetField(TEXT("value"),V);
			Directory->SetBoolField(TEXT("editable"),true);
			return true;
		}
		auto Path=Key;
		if (!Path.IsEmpty() && Path.Last()==TEXT("value")) Path.Pop();
		auto Row=ReadDraftValue(Document,Path);
		auto Rule=MakeShared<FJsonObject>();
		if (Row && Row->Type==EJson::Object && Row->AsObject()->HasField(TEXT("value"))) *Rule=*Row->AsObject();
		else Rule->SetField(TEXT("value"),V);
		if (!Rule->HasField(TEXT("editable"))) Rule->SetBoolField(TEXT("editable"),!Key.IsEmpty());
		Out->SetObjectField(TEXT("rule"),Rule);return true;
	}
	TArray<FValue> Items;
	if (Want==TEXT("existing"))
	{
		if (V->Type==EJson::Object)
		{
			TArray<FString> Names;UaiJson::GetKeys(V->AsObject()->Values, Names);Names.Sort();
			for (const auto& Name:Names) if (SearchText.Matches(Name))
			{
				auto Path=Key;Path.Add(Name);auto Row=MakeShared<FJsonObject>();Row->SetObjectField(TEXT("at"),Address(Path));
				Row->SetStringField(TEXT("_kind"),TEXT("field"));
				Items.Add(MakeShared<FJsonValueObject>(Row));
			}
		}
		else {auto Row=MakeShared<FJsonObject>();Row->SetObjectField(TEXT("at"),Address(Key));Items.Add(MakeShared<FJsonValueObject>(Row));}
	}
	else if (Want==TEXT("relations") && Key.Num()>=2 && Key[0]==TEXT("nodes") && Document->HasTypedField<EJson::Object>(TEXT("nodes")))
	{
		const auto Nodes=Document->GetObjectField(TEXT("nodes"));
		const auto Add=[&](const TCHAR* Via,const FString& Name,const FString& Pin)
		{
			auto Row=MakeShared<FJsonObject>();
			Row->SetObjectField(TEXT("at"),Address({TEXT("nodes"),Name}));
			Row->SetStringField(TEXT("via"),Via);Row->SetStringField(TEXT("pin"),Pin);
			Items.Add(MakeShared<FJsonValueObject>(Row));
		};
		for (const auto& TargetNode:Nodes->Values)
		{
			const FString& TargetNodeName = UaiJson::Name(TargetNode.Key);
			const FObject* Inputs=nullptr;
			if (TargetNode.Value->Type!=EJson::Object || !TargetNode.Value->AsObject()->TryGetObjectField(TEXT("inputs"),Inputs)) continue;
			for (const auto& Input:(*Inputs)->Values)
			{
				const FString& InputName = UaiJson::Name(Input.Key);
				const auto From=Input.Value->Type==EJson::Object ? Input.Value->AsObject()->TryGetField(TEXT("from")) : nullptr;
				if (!From) continue;
				const auto Sources=From->Type==EJson::Array ? From->AsArray() : TArray<FValue>{From};
				for (const auto& Link:Sources)
				{
					FString SourceNode,SourcePin;
					if (Link->Type!=EJson::Object || !Link->AsObject()->TryGetStringField(TEXT("node"),SourceNode) || !Link->AsObject()->TryGetStringField(TEXT("pin"),SourcePin)) continue;
					if (TargetNodeName==Key[1] && (Key.Num()<3 || (Key[2]==TEXT("inputs") && (Key.Num()<4 || Key[3]==InputName)))) Add(TEXT("input_from"),SourceNode,InputName);
					if (SourceNode==Key[1] && (Key.Num()<3 || (Key[2]==TEXT("outputs") && (Key.Num()<4 || Key[3]==SourcePin)))) Add(TEXT("output_to"),TargetNodeName,SourcePin);
				}
			}
		}
	}
	else if (Want==TEXT("relations") && Key.Num()==2 && Key[0]==TEXT("widgets") && Document->HasTypedField<EJson::Object>(TEXT("widgets")))
	{
		const auto Widgets=ReadDraftValue(Document,{TEXT("widgets")})->AsObject();
		const auto& Name=Key.Last();
		for (const auto& Pair:Widgets->Values)
		{
			const FString& PairName = UaiJson::Name(Pair.Key);
			FString Parent;
			if (Pair.Value->Type!=EJson::Object || !Pair.Value->AsObject()->TryGetStringField(TEXT("parent"),Parent) || Parent.IsEmpty()) continue;
			if (PairName!=Name && Parent!=Name) continue;
			auto Row=MakeShared<FJsonObject>();
			Row->SetObjectField(TEXT("at"),Address({TEXT("widgets"),PairName==Name ? Parent : PairName}));
			Row->SetStringField(TEXT("via"),PairName==Name ? TEXT("parent") : TEXT("child"));
			Items.Add(MakeShared<FJsonValueObject>(Row));
		}
	}
	else if (Want==TEXT("relations") || Want==TEXT("addable"))
	{
		Out->SetStringField(TEXT("pending"),TEXT("This document has no native discovery provider for this selection."));
	}
	else {Issue={TEXT("unsupported_query"),TEXT("Choose existing, addable, relations or rules.")};return false;}
	Out->SetArrayField(TEXT("items"),Items);return true;
}
}
