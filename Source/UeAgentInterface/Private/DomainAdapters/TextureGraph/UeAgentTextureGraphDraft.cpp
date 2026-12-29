#include "DomainAdapters/TextureGraph/UeAgentTextureGraphDraft.h"
#include "UeAgentAssetSearchText.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "UeAgentEditDiscovery.h"
#include "UeAgentJsonFields.h"
#include "DomainAdapters/TextureGraph/UeAgentTextureGraphAuthoringApply.h"
#include "DomainAdapters/TextureGraph/UeAgentTextureGraphDomainMechanics.h"
#include "DomainAdapters/ContentGraphRead/UeAgentContentGraphReadProductionEnvironment.h"
#include "Composition/SimpleAuthoring/UeAgentSimpleAuthoringRuntimeResolvers.h"
#include "Core/StateSemantic/UeAgentCanonicalValueJson.h"
#include "Utilities/AuthoringCore/UeAgentNativeDocumentDraft.h"
#include "TextureGraph.h"
#include "Misc/PackageName.h"
#include "UObject/Package.h"

namespace UE::UAI::DomainAdapters::TextureGraph
{
using namespace AssetEdit;
namespace
{
using FObject = TSharedPtr<FJsonObject>;
using FValue = TSharedPtr<FJsonValue>;
using FComposite = Composition::GraphCompound::FTextureGraphSemanticCompositeRequest;
using FFactory = AssetDataSimpleEffect::FUeAgentAssetDataSimpleEffectFactoryBinding;
using namespace ContentGraphRead;

FObject Child(const FObject& Owner, const FString& Key)
{
	const FObject* Found = nullptr;
	return Owner && Owner->TryGetObjectField(Key, Found) ? *Found : nullptr;
}
FObject Group(const FObject& Owner, const FString& Key)
{
	if (const auto Existing = Child(Owner, Key)) return Existing;
	auto Created = MakeShared<FJsonObject>();
	Owner->SetObjectField(Key, Created);
	return Created;
}
bool Fail(FIssue& Issue, const Contract::FDiagnostic& Error)
{
	return NativeDraftError(Issue, Error);
}
bool Fail(FIssue& Issue, const TCHAR* Message)
{
	Issue.Code = TEXT("texture_graph_field_invalid");
	Issue.Message = Message;
	return false;
}
FObject State(const StateSemantic::FUeAgentCanonicalValuePtr& Value, Contract::FDiagnostic& Error)
{
	FValue Converted;
	if (!Value || !StateSemantic::CanonicalJson::TryToAuthoringCodecJson(*Value, Converted, Error)) return nullptr;
	return Converted->AsObject();
}
FString Unique(const FObject& Nodes, const FString& Base)
{
	FString Name = Base;
	for (int32 Index = 2; Nodes->HasField(Name); ++Index) Name = Base + FString::FromInt(Index);
	return Name;
}
struct FLayout
{
	FObject Document = MakeShared<FJsonObject>();
	TMap<FString, int32> Indices;
	TMap<FString, FString> Classes;
	FString Revision;

	bool Read(UObject& Asset, Contract::FDiagnostic& Error)
	{
		FUeAgentContentGraphCapture Capture;
		if (!FUeAgentContentGraphReadProductionEnvironment::TryCaptureOwner(Asset, Capture, Error)) return false;
		Revision = Capture.Revision;
		const auto Nodes = Group(Document, TEXT("nodes"));
		TMap<FString,FString> Names;
		for (const auto& Item : Capture.Items)
		{
			if (Item.ItemKind != TEXT("texture_graph_node")) continue;
			const auto Native = State(Item.State, Error);
			if (!Native) return false;
			const FString Name = Unique(Nodes, Native->GetStringField(TEXT("name")));
			Names.Add(Item.ItemId,Name);
			Indices.Add(Name, Item.Order);
			Classes.Add(Name, Item.ClassPath);
			const auto Entry = Group(Nodes, Name);
			Entry->SetStringField(TEXT("type"), Native->GetStringField(TEXT("node_type")));
			const auto Inputs = Group(Entry,TEXT("inputs"));
			if (const auto Compact = Child(Native,TEXT("inputs"))) Inputs->Values = Compact->Values;
			if (const auto Interface = Child(Native,TEXT("pin_interface")))
				for (const auto& Value : Interface->GetArrayField(TEXT("pins")))
				{
					const auto Pin = Value->AsObject();
					const bool bInput = Pin->GetStringField(TEXT("direction")) == TEXT("input");
					Group(bInput ? Inputs : Group(Entry,TEXT("outputs")), Pin->GetStringField(TEXT("name")))
						->SetField(TEXT("type"), Pin->TryGetField(TEXT("type")));
				}
		}
		for (const auto& Link : Capture.Relations)
		{
			if (Link.RelationKind != TEXT("connection")) continue;
			const auto Native = State(Link.State, Error);
			if (!Native) return false;
			const auto From = Child(Native,TEXT("from")), To = Child(Native,TEXT("to"));
			const FString* Source = From ? Names.Find(From->GetStringField(TEXT("node"))) : nullptr;
			const FString* Target = To ? Names.Find(To->GetStringField(TEXT("node"))) : nullptr;
			if (!Source || !Target) return false;
			const auto Endpoint = MakeShared<FJsonObject>();
			Endpoint->SetStringField(TEXT("node"),*Source);
			Endpoint->SetField(TEXT("pin"), From->TryGetField(TEXT("pin")));
			Group(Group(Child(Nodes,*Target),TEXT("inputs")),To->GetStringField(TEXT("pin")))->SetObjectField(TEXT("from"),Endpoint);
		}
		for (const auto& Property : Capture.Properties)
		{
			if (Property.SemanticIdentity.SemanticId != TEXT("uai.semantic.texture_graph.setting")) continue;
			const auto* Name = Names.Find(Property.OwnerId);
			if (!Name || !Property.State.Value) return false;
			FValue Value;
			if (!StateSemantic::CanonicalJson::TryToAuthoringCodecJson(*Property.State.Value, Value, Error)) return false;
			const auto Setting = Group(Group(Child(Nodes,*Name),TEXT("settings")),Property.FieldId);
			Setting->SetField(TEXT("value"),Value);
			if (auto Descriptor = State(Property.State.AuthoringDescriptor,Error))
				if (const auto Type = Descriptor->TryGetField(TEXT("type"))) Setting->SetField(TEXT("type"),Type);
		}
		return true;
	}
};

class FTextureWrite final : public IPreparedWrite
{
public:
	FComposite Composite;
	TOptional<FFactory> Factory;
	FString Revision;

	bool Run(bool bCheck, FWriteResult& Result)
	{
		UeAgentAuthoringOperationApply::FBackendOptions Options;
		Options.bPreflightOnly = bCheck;
		if (!bCheck) Options.FinalReadback = [](auto&){ return true; };
		UeAgentAuthoringOperationApply::FApplyWorkspaceResult Receipt;
		Contract::FDiagnostic Error;
		auto Check = [Expected = Revision](UObject& Actual, Contract::FDiagnostic& Cause)
		{
			FUeAgentContentGraphCapture Current;
			if (!FUeAgentContentGraphReadProductionEnvironment::TryCaptureOwner(Actual, Current, Cause)) return false;
			if (Current.Revision == Expected) return true;
			Cause = Contract::FDiagnostic::Failure(TEXT("concurrent_change"), TEXT("The texture graph changed after preparation."),TEXT("preflight"));
			return false;
		};
		if (!ApplyDraftComposite(Composite,Check,Factory.IsSet() ? &Factory.GetValue() : nullptr,Options,Receipt,Error))
		{
			Result.State = Receipt.Execution.bRollbackSucceeded ? TEXT("restored") : Error.MutationStarted.Get(false) ? TEXT("unknown") : TEXT("not_started");
			return Fail(Result.Issue, Error);
		}
		if (bCheck) return true;
		auto* Asset = LoadObject<UTextureGraph>(nullptr,*Composite.TargetRef);
		if (!Asset) { Result.State=TEXT("unknown"); return Fail(Result.Issue,TEXT("The saved Texture Graph could not be reopened.")); }
		Result.State = TEXT("saved");
		Result.bSaved = true;
		Result.PackageIdentity = Asset->GetOutermost()->GetPersistentGuid();
		return true;
	}
	FWriteResult Commit() override { FWriteResult Result; Run(false,Result); return Result; }
};

FObject Endpoint(const FObject& Source)
{
	if (!Source || !Source->HasTypedField<EJson::String>(TEXT("node")) || !Source->HasTypedField<EJson::String>(TEXT("pin"))) return nullptr;
	auto Value = MakeShared<FJsonObject>();
	Value->SetField(TEXT("element_id"),Source->TryGetField(TEXT("node")));
	Value->SetField(TEXT("pin_name"),Source->TryGetField(TEXT("pin")));
	return Value;
}
bool Same(const FValue& A,const FValue& B)
{return A==B || (A && B && StateSemantic::CanonicalJson::AreJsonValuesEquivalent(A,B));}
class FTextureDraft final : public FNativeDocumentDraft
{
public:
	FTextureDraft() : FNativeDocumentDraft(TEXT("texture_graph"),TEXT("Texture Graph"),TEXT("graph.hjson"),UTextureGraph::StaticClass()) {}
	TArray<FDocumentCollection> Collections() const override
	{
		return {{ShardedEntry(),{TEXT("nodes")},TEXT("node"),true,TEXT("name")}};
	}
	bool Read(UObject& Asset,const FTarget&,FObject& Document, FIssue& Issue) const override
	{
		FLayout Layout;
		Contract::FDiagnostic Error;
		if (!Layout.Read(Asset, Error)) return Fail(Issue,Error);
		Document = Layout.Document;
		return true;
	}
	bool Query(const FTarget&,const FJsonObject&,const TArray<FString>&,const FJsonObject*, FObject&,FIssue&) const override;
	bool Plan(UObject&,const FTarget&,const TSharedRef<FJsonObject>&,const TArray<FDocumentEdit>&,TUniquePtr<IPreparedWrite>&,FIssue&) const override;
};

bool FTextureDraft::Query(const FTarget& Target,const FJsonObject& Request,const TArray<FString>& Key,const FJsonObject* Draft,FObject& Out,FIssue& Issue) const
{
	if (Key != TArray<FString>{TEXT("nodes")} || Request.GetStringField(TEXT("want")) != TEXT("addable"))
		return IDocumentProvider::Query(Target,Request,Key,Draft,Out,Issue);
	TSharedPtr<IDraftDeclaration> Seed;
	auto* Asset = Native(Target,Seed,Issue);
	if (!Asset) return false;
	FString Search;
	Request.TryGetStringField(TEXT("text"),Search);
	const UE::UAI::FAssetSearchText SearchText(Search);
	bool bTemplate = false;
	Request.TryGetBoolField(TEXT("template"),bTemplate);
	TArray<FValue> Rows;
	const FObject* Existing = nullptr;
	if (Draft) Draft->TryGetObjectField(TEXT("nodes"),Existing);
	for (const auto& Candidate : ExpressionCandidates(*Asset))
	{
		if (!SearchText.MatchesAny({Candidate.Key,Candidate.Value})) continue;
		auto Row = MakeShared<FJsonObject>(); Row->SetStringField(TEXT("name"),Candidate.Key);
		if (bTemplate)
		{
			auto Node = MakeShared<FJsonObject>();
			Node->SetStringField(TEXT("type"),Candidate.Value);
			const FObject* At=nullptr;
			Request.TryGetObjectField(TEXT("at"),At);
			SetCandidateEntry(*Row,At ? *At : nullptr,Existing ? Unique(*Existing,Candidate.Key) : Candidate.Key,Node);
		}
		Rows.Add(MakeShared<FJsonValueObject>(Row));
	}
	Out = MakeShared<FJsonObject>(); Out->SetArrayField(TEXT("items"),Rows);
	return true;
}

bool FTextureDraft::Plan(UObject& Asset,const FTarget& Target,const TSharedRef<FJsonObject>& Edited,
	const TArray<FDocumentEdit>& Edits,TUniquePtr<IPreparedWrite>& Out,FIssue& Issue) const
{
	FLayout Before;
	Contract::FDiagnostic Error;
	if (!Before.Read(Asset,Error)) return Fail(Issue,Error);
	auto Prepared = MakeUnique<FTextureWrite>();
	if (Target.Create)
	{
		FFactory Binding;
		const FString NativeClassName = FName::NameToDisplayString(Asset.GetClass()->GetName(),false);
		if (!Composition::SimpleAuthoring::TryResolveGenericAssetFactory(NativeClassName,{{TEXT("creation"),TEXT("factory")}},Binding,Error)) return Fail(Issue,Error);
		Prepared->Factory = MoveTemp(Binding);
	}
	TSet<FString> Changed;
	for (const auto& Edit : Edits)
	{
		Issue.Key=Edit.Key;
		if (Edit.Key.Num()<2 || Edit.Key[0]!=TEXT("nodes")) return Fail(Issue,TEXT("Select a named texture graph node."));
		Changed.Add(Edit.Key[1]);
	}
	TArray<FObject> Nodes,Links,Parameters;
	auto Current = Child(Before.Document,TEXT("nodes"));
	auto Final = Child(Edited,TEXT("nodes"));
	const auto Candidates = ExpressionCandidates(Asset);
	for (const auto& Name : Changed)
	{
		auto Old = Child(Current,Name), Node=Child(Final,Name);
		const bool Removed = !Node || IsDraftRemoval(Final->TryGetField(Name));
		FString ClassPath = Before.Classes.FindRef(Name);
		auto Mutation = MakeShared<FJsonObject>();
		Mutation->SetStringField(TEXT("element_id"),Name);
		Mutation->SetStringField(TEXT("intent"), Removed ? TEXT("delete") : Old ? TEXT("update") : TEXT("create"));
		if (!Old && !Removed)
		{
			FString ExpressionType;
			if (!Node->TryGetStringField(TEXT("type"),ExpressionType)) return Fail(Issue,TEXT("Choose a native expression type."));
			TArray<FString> Matches;
			for (const auto& Candidate : Candidates)
				if (ExpressionType==Candidate.Key || ExpressionType==Candidate.Value) Matches.AddUnique(Candidate.Value);
			// Native readback uses the short object name. Match it only within the
			// graph's available expressions, and never pick an ambiguous class.
			if (Matches.IsEmpty())
				for (const auto& Candidate : Candidates)
					if (ExpressionType==FPackageName::ObjectPathToObjectName(Candidate.Value)) Matches.AddUnique(Candidate.Value);
			if (Matches.Num()!=1) return Fail(Issue,TEXT("The expression type must resolve to one available native class."));
			ClassPath=Matches[0];
		}
		Mutation->SetStringField(TEXT("expression_class_ref"),ClassPath);
		Nodes.Add(Mutation);
		if (Removed) continue;
		// A copied row can carry immutable pin declarations. Use an existing
		// expression of exactly this class only to check metadata, never its values.
		FObject Interface = Old;
		if (!Interface && (Node->HasField(TEXT("outputs")) || Node->HasField(TEXT("inputs"))))
			if (const FString* Source = Before.Classes.FindKey(ClassPath)) Interface = Child(Current,*Source);
		for (const auto& Field : Node->Values)
		{
			if (Field.Key==TEXT("inputs") || Field.Key==TEXT("settings") || (!Old && Field.Key==TEXT("type"))) continue;
			if (Interface && Field.Key==TEXT("outputs") && Same(Interface->TryGetField(Field.Key),Field.Value)) continue;
			if (!Old || !Same(Old->TryGetField(Field.Key),Field.Value)) return Fail(Issue,TEXT("The expression type and output pin declarations are read-only on an existing node."));
		}
		auto Settings=Child(Node,TEXT("settings")), PriorSettings=Child(Old,TEXT("settings"));
		if (!Settings && Node->HasField(TEXT("settings"))) return Fail(Issue,TEXT("Group texture settings by name and supply each value."));
		TArray<FValue> Properties;
		if (Settings) for (const auto& Field : Settings->Values)
		{
			const FString& FieldName = UaiJson::Name(Field.Key);
			auto Setting=Child(Settings,FieldName), Prior=Child(PriorSettings,FieldName);
			if (!Setting || !Setting->HasField(TEXT("value"))) return Fail(Issue,TEXT("Texture settings require a value."));
			if (Prior && Same(Prior->TryGetField(TEXT("value")),Setting->TryGetField(TEXT("value")))) continue;
			auto Property=MakeShared<FJsonObject>();
			Property->SetStringField(TEXT("property_path"),FieldName);
			Property->SetField(TEXT("value"),Setting->TryGetField(TEXT("value")));
			Properties.Add(MakeShared<FJsonValueObject>(Property));
		}
		if (!Properties.IsEmpty()) Mutation->SetArrayField(TEXT("properties"),Properties);
		auto Inputs=Child(Node,TEXT("inputs")), PriorInputs=Child(Old,TEXT("inputs"));
		if (!Inputs && Node->HasField(TEXT("inputs"))) return Fail(Issue,TEXT("Group texture inputs by their pin names."));
		if (!Inputs) continue;
		for (const auto& Field : Inputs->Values)
		{
			const FString& FieldName = UaiJson::Name(Field.Key);
			auto Pin=Child(Inputs,FieldName), Prior=Child(PriorInputs,FieldName);
			if (!Pin) return Fail(Issue,TEXT("Each input must be an object."));
			const auto Declaration = Old ? Prior : Child(Child(Interface,TEXT("inputs")),FieldName);
			for (const auto& Attr : Pin->Values)
				if (Attr.Key!=TEXT("value") && Attr.Key!=TEXT("alias") && Attr.Key!=TEXT("from") &&
					(!Declaration || !Same(Declaration->TryGetField(Attr.Key),Attr.Value))) return Fail(Issue,TEXT("Edit the input value, alias, or source connection."));
			auto OldFrom=Child(Prior,TEXT("from")), From=Child(Pin,TEXT("from"));
			if (!Same(Prior ? Prior->TryGetField(TEXT("from")) : nullptr, Pin->TryGetField(TEXT("from"))))
			{
				for (const auto& Reference : {OldFrom,From})
				{
					if (!Reference) continue;
					const auto Source=Endpoint(Reference);
					if (!Source) return Fail(Issue,TEXT("A connection must name a source node and output pin."));
					const auto Link=MakeShared<FJsonObject>(), To=MakeShared<FJsonObject>();
					To->SetStringField(TEXT("element_id"),Name); To->SetStringField(TEXT("pin_name"),FieldName);
					Link->SetStringField(TEXT("intent"),Reference==OldFrom ? TEXT("delete") : TEXT("create"));
					Link->SetObjectField(TEXT("from"),Source); Link->SetObjectField(TEXT("to"),To); Links.Add(Link);
				}
			}
			if (Same(Prior ? Prior->TryGetField(TEXT("value")) : nullptr,Pin->TryGetField(TEXT("value"))) &&
				Same(Prior ? Prior->TryGetField(TEXT("alias")) : nullptr,Pin->TryGetField(TEXT("alias")))) continue;
			const auto Parameter=MakeShared<FJsonObject>();
			Parameter->SetStringField(TEXT("element_id"),Name);
			Parameter->SetStringField(TEXT("pin_name"),FieldName);
			FString Alias=FieldName; Pin->TryGetStringField(TEXT("alias"),Alias);
			Parameter->SetStringField(TEXT("alias"),Alias);
			Parameter->SetStringField(TEXT("intent"),TEXT("update"));
			if (auto Value=Pin->TryGetField(TEXT("value"))) Parameter->SetField(TEXT("value"),Value);
			Parameters.Add(Parameter);
		}
	}
	if (!BuildDraftMutations(ObjectPath(Target),Nodes,Links,Parameters,Prepared->Composite,Error)) return Fail(Issue,Error);
	Prepared->Revision=Before.Revision;
	Prepared->Composite.NodeBindings.NodeIndices=MoveTemp(Before.Indices);
	FWriteResult Checked;
	if (!Prepared->Run(true,Checked)) { Issue=MoveTemp(Checked.Issue); return false; }
	Out=MoveTemp(Prepared);
	return true;
}
}
void RegisterTextureGraphDraft() { RegisterProvider(MakeShared<FTextureDraft>()); }
}
