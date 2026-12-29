#include "Utilities/AuthoringCore/UeAgentNativeGraphDraftLayout.h"
#include "UeAgentJsonFields.h"
#include "Core/HjsonWorkspace/UeAgentGraphAuthoringProjection.h"
#include "Core/StateSemantic/UeAgentCanonicalValueJson.h"

namespace UE::UAI::AssetEdit::NativeGraph
{
using namespace HjsonWorkspace;
using namespace StateSemantic;
using FObject=TSharedPtr<FJsonObject>;
using FValue=TSharedPtr<FJsonValue>;
namespace
{
bool Fail(FIssue& Issue,const Contract::FDiagnostic& Error)
{Issue.Code=Error.Code;Issue.Message=Error.PublicMessage;return false;}
bool Invalid(FIssue& Issue,const TCHAR* Reason)
{Issue.Code=TEXT("invalid_graph_input");Issue.Message=Reason;return false;}
FObject Member(FJsonObject& Object,const FString& Name)
{
	const FObject* Existing=nullptr;
	if (Object.TryGetObjectField(Name,Existing)) return *Existing;
	auto Created=MakeShared<FJsonObject>();Object.SetObjectField(Name,Created);return Created;
}
}

TSet<FString> PruneDeletedNodes(FJsonObject& Nodes)
{
	TSet<FString> Removed;
	for (auto It = Nodes.Values.CreateIterator(); It; ++It)
	{
		if (!IsDraftRemoval(It.Value())) continue;
		Removed.Add(UaiJson::Name(It.Key()));
		It.RemoveCurrent();
	}
	return Removed;
}

bool Project(const FObject& Native,FObject& Draft,FIssue& Issue)
{
	auto Row=MakeShared<FJsonObject>();Row->SetObjectField(TEXT("values"),Native);
	auto Visible=MakeShared<FJsonObject>();FObject Interfaces;FWorkspaceError Error;
	if (!TryProjectGraphAuthoringVisibleRow(TEXT("graph"),Row,Visible,Interfaces,Error)) return Fail(Issue,Error.GetDiagnostic());
	Draft=Visible;
	return ProjectPins(Visible,Interfaces,Issue);
}
bool ProjectPins(const TSharedRef<FJsonObject>& Draft,const FObject& Interfaces,FIssue& Issue)
{
	FWorkspaceError Error;
	const auto Nodes=Draft->GetObjectField(TEXT("nodes"));
	const FObject* NativePins=nullptr;
	if (Interfaces && Interfaces->TryGetObjectField(TEXT("nodes"),NativePins))
		for (const auto& Pair:(*NativePins)->Values)
		{
			const TArray<FValue>* Pins=nullptr;
			if (!Pair.Value->AsObject()->TryGetArrayField(TEXT("pins"),Pins)) continue;
			auto Node=Nodes->GetObjectField(Pair.Key);
			for (const auto& Value:*Pins)
			{
				const auto Pin=Value->AsObject();
				const FString Alias=Pin->GetStringField(TEXT("alias"));
				const bool Input=Pin->GetStringField(TEXT("direction"))==TEXT("input");
				auto Endpoint=MakeShared<FJsonObject>();
				if (auto Type=Pin->TryGetField(TEXT("type"))) Endpoint->SetField(TEXT("type"),Type);
				Member(*Node,Input ? TEXT("inputs") : TEXT("outputs"))->SetObjectField(Alias,Endpoint);
			}
		}
	for (const auto& Pair:Nodes->Values)
	{
		auto Node=Pair.Value->AsObject();const FObject* Defaults=nullptr;
		if (!Node->TryGetObjectField(TEXT("pin_defaults"),Defaults)) continue;
		auto Inputs=Member(*Node,TEXT("inputs"));
		for (const auto& Entry:(*Defaults)->Values) Member(*Inputs,UaiJson::Name(Entry.Key))->SetField(TEXT("default"),Entry.Value);
		Node->RemoveField(TEXT("pin_defaults"));
	}
	for (const auto& Link:Draft->GetArrayField(TEXT("connections")))
	{
		FString From,Output,To,Input;
		if (!TryParseGraphAuthoringEndpoint(Link->AsObject()->GetStringField(TEXT("from")),From,Output,Error) ||
			!TryParseGraphAuthoringEndpoint(Link->AsObject()->GetStringField(TEXT("to")),To,Input,Error)) return Fail(Issue,Error.GetDiagnostic());
		auto Source=MakeShared<FJsonObject>();Source->SetStringField(TEXT("node"),From);Source->SetStringField(TEXT("pin"),Output);
		const auto Pin=Member(*Member(*Nodes->GetObjectField(To),TEXT("inputs")),Input);
		auto Prior=Pin->TryGetField(TEXT("from"));
		if (!Prior) Pin->SetObjectField(TEXT("from"),Source);
		else
		{
			TArray<FValue> Sources=Prior->Type==EJson::Array ? Prior->AsArray() : TArray<FValue>{Prior};
			Sources.Add(MakeShared<FJsonValueObject>(Source));Pin->SetArrayField(TEXT("from"),Sources);
		}
	}
	Draft->RemoveField(TEXT("connections"));
	return true;
}
bool ResolvePins(const TSharedRef<FJsonObject>& Edited,const TArray<FDocumentEdit>& Edits,FIssue& Issue)
{
	const FObject* Nodes=nullptr;
	if (!Edited->TryGetObjectField(TEXT("nodes"),Nodes)) return Invalid(Issue,TEXT("The graph requires named nodes."));
	for (const auto& Edit:Edits)
	{
		const auto& Key=Edit.Key;
		if (Key.Num()>=3 && Key[0]==TEXT("nodes") &&
			(Key[2]==TEXT("outputs") || (Key[2]==TEXT("inputs") && Key.Num()>4 && Key[4]!=TEXT("from") && Key[4]!=TEXT("default"))))
		{Issue.Key=Key;return Invalid(Issue,TEXT("Edit a connection or an input default. Native pin declarations are read-only."));}
	}
	const TSet<FString> Removed = PruneDeletedNodes(**Nodes);
	TArray<FValue> Links;
	for (auto It=(*Nodes)->Values.CreateIterator();It;++It)
	{
		if (!It.Value() || It.Value()->Type!=EJson::Object) return Invalid(Issue,TEXT("Every named graph node requires an object."));
		auto Node=It.Value()->AsObject();const FObject* Inputs=nullptr;
		auto Defaults=MakeShared<FJsonObject>();
		if (Node->HasField(TEXT("inputs")) && !Node->TryGetObjectField(TEXT("inputs"),Inputs))
			return Invalid(Issue,TEXT("Graph inputs must be an object keyed by the native pin names."));
		if (Node->TryGetObjectField(TEXT("inputs"),Inputs)) for (const auto& Pair:(*Inputs)->Values)
		{
			if (Pair.Value->Type!=EJson::Object) return Invalid(Issue,TEXT("A graph input must name its source or default."));
			const auto Pin=Pair.Value->AsObject();
			if (auto Value=Pin->TryGetField(TEXT("default"))) Defaults->SetField(Pair.Key,Value);
			const auto From=Pin->TryGetField(TEXT("from"));
			if (!From || From->Type==EJson::Null || IsDraftRemoval(From)) continue;
			const auto Sources=From->Type==EJson::Array ? From->AsArray() : TArray<FValue>{From};
			for (const auto& Source:Sources)
			{
				FString Owner,Output;
				if (Source->Type!=EJson::Object || !Source->AsObject()->TryGetStringField(TEXT("node"),Owner) ||
					!Source->AsObject()->TryGetStringField(TEXT("pin"),Output)) return Invalid(Issue,TEXT("A source needs a node and an output pin."));
				if (Removed.Contains(Owner))
				{
					const FString Destination = UaiJson::Name(It.Key()), PinName = UaiJson::Name(Pair.Key);
					// A pre-existing edge disappears with its source. Do not silently
					// drop a new reference to a node the same edit removes.
					if (!Edits.ContainsByPredicate([&](const FDocumentEdit& Change)
					{
						const auto& Key = Change.Key;
						return Key.Num() >= 2 && Key[0] == TEXT("nodes") && Key[1] == Destination &&
							(Key.Num() == 2 || (Key[2] == TEXT("inputs") && (Key.Num() < 4 ||
							 (Key[3] == PinName && (Key.Num() < 5 || Key[4] == TEXT("from"))))));
					})) continue;
				}
				auto Link=MakeShared<FJsonObject>();Link->SetStringField(TEXT("from"),Owner+TEXT(".")+Output);
				Link->SetStringField(TEXT("to"),UaiJson::Name(It.Key())+TEXT(".")+UaiJson::Name(Pair.Key));Links.Add(MakeShared<FJsonValueObject>(Link));
			}
		}
		Node->RemoveField(TEXT("inputs"));Node->RemoveField(TEXT("outputs"));
		if (!Defaults->Values.IsEmpty()) Node->SetObjectField(TEXT("pin_defaults"),Defaults);
	}
	Edited->SetArrayField(TEXT("connections"),Links);
	return true;
}
bool Resolve(const FObject& Native,const TSharedRef<FJsonObject>& Edited,const TArray<FDocumentEdit>& Edits,FObject& Desired,FIssue& Issue)
{
	if (!ResolvePins(Edited,Edits,Issue)) return false;
	auto Resources=MakeSemanticWorkspaceResourceTracker();
	FUeAgentCanonicalValuePtr Original,Authored;Contract::FDiagnostic Cause;
	if (!CanonicalJson::TryFromJsonValue(MakeShared<FJsonValueObject>(Native),Resources,Original,Cause) ||
		!CanonicalJson::TryFromJsonValue(MakeShared<FJsonValueObject>(Edited),Resources,Authored,Cause)) return Fail(Issue,Cause);
	TMap<FString,FUeAgentCanonicalValueRef> Values;FWorkspaceError Error;
	if (!TryResolveGraphAuthoringProjection(*Authored,*Original,TEXT("graph"),Resources,Values,Error)) return Fail(Issue,Error.GetDiagnostic());
	Desired=MakeShared<FJsonObject>();
	for (const auto& Field:Values)
	{
		FValue Value;if (!CanonicalJson::TryToJsonValue(*Field.Value,Value,Cause)) return Fail(Issue,Cause);
		Desired->SetField(Field.Key,Value);
	}
	return true;
}
}
