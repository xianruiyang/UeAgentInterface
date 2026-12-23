#include "BlueprintDraft.h"
#include "Core/ContentDiscovery/PaletteSearch/UeAgentPaletteSearchTypes.h"
#include "DomainAdapters/Blueprint/Component/UeAgentBlueprintComponentMechanics.h"
#include "DomainAdapters/Blueprint/Node/UeAgentBlueprintNodeMechanics.h"
#include "Engine/Blueprint.h"
#include "Engine/SCS_Node.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphPin.h"
#include "Misc/Paths.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringNativeDefaults.h"
#include "Utilities/AuthoringCore/UeAgentDraftFieldRule.h"
#include "UObject/UnrealType.h"

namespace UE::UAI::BlueprintDraft
{
	namespace
	{
		class FSelected final : public IShardWriter
		{
		public:
			FObject Doc;
			bool Put(const FString&,const TSharedRef<FJsonObject>& Value,const FObject&,FIssue&) override { Doc=Value; return true; }
			void TrackPackage(const FString&) override {}
		};
		FObject Address(const FString& Root,const FString& File,const TArray<FString>& Keys)
		{
			auto At=MakeShared<FJsonObject>(); At->SetStringField(TEXT("root"),Root); At->SetStringField(TEXT("file"),File);
			TArray<FValue> Path;
			for (const auto& K : Keys) Path.Add(MakeShared<FJsonValueString>(K));
			if (!Path.IsEmpty()) At->SetArrayField(TEXT("key"),MoveTemp(Path)); return At;
		}
	}
	bool Find(const FTarget& Target,const FJsonObject& Request,const TArray<FString>& Key,const FJsonObject* Draft,FObject& Out,FIssue& Issue)
	{
		FString Root=Target.Package, File=Entry;
		const FObject* Selected=nullptr;
		if (Request.TryGetObjectField(TEXT("at"),Selected))
		{ (*Selected)->TryGetStringField(TEXT("root"),Root); (*Selected)->TryGetStringField(TEXT("file"),File); }
		else Request.TryGetStringField(TEXT("at"),Root);
		FString Want=TEXT("existing"); Request.TryGetStringField(TEXT("want"),Want);
		const FString Text=String(Request,TEXT("text"));
		const bool bGraph=File.StartsWith(TEXT("graphs/"));
		Out=MakeShared<FJsonObject>(); TArray<FValue> Items;
		auto At=[&](const TArray<FString>& Path){return Address(Root,File,Path);};
		if (Want==TEXT("addable"))
		{
			if (File==Entry && Key.Num()==2 && Key[0]==TEXT("graphs"))
			{
				UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
				auto* BP=OpenBlueprint(Target,Scratch,Issue); if (!BP) return false;
				FLayout Layout(*BP,Target);
				const FString CandidateFile=TEXT("graphs")/(Key[1]+TEXT(".hjson"));
				if (auto* Graph=Layout.GraphFiles.FindRef(CandidateFile))
				{
					FJsonObject NativeRequest(Request);
					NativeRequest.SetObjectField(TEXT("at"),Address(Root,CandidateFile,{}));
					return Find(Target,NativeRequest,{},nullptr,Out,Issue);
				}
				Out->SetStringField(TEXT("pending"),TEXT("The native action menu becomes available once this graph is saved."));
				Out->SetArrayField(TEXT("items"),{});return true;
			}
			if (Target.Create) { Out->SetStringField(TEXT("pending"),TEXT("The native action menu needs a persisted Blueprint graph or construction script.")); Out->SetArrayField(TEXT("items"),{}); return true; }
			Contract::FDiagnostic Cause;
			FString Json;
			FString Parent;
			UeAgentPaletteSearch::FSearchParams NativeContext;
			if (File==Components)
			{
				using namespace DomainAdapters::Blueprint::Component;
				if (Key.Num()>=2) Parent=Key[1];
				if (!TryQueryBlueprintComponentCandidates({Target.Package,Parent,Text},Json,Cause)) return Error(Issue,Cause.Code,Cause.PublicMessage);
			}
			else if (bGraph)
			{
				using namespace DomainAdapters::Blueprint::Node;
				FUeAgentBlueprintNodeCandidateQuery Selection;
				UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
				auto* BP=OpenBlueprint(Target,Scratch,Issue); if (!BP) return false;
				FLayout Layout(*BP,Target);
				auto* Graph=Layout.GraphFiles.FindRef(File);
				if (!Graph) {Out->SetStringField(TEXT("pending"),TEXT("The action menu needs the new graph's native schema after it is saved."));Out->SetArrayField(TEXT("items"),{});return true;}
				Selection.Target=Target.Package; Selection.GraphName=Graph->GetName(); Selection.Query=Text;
				if (Key.Num()>=4 && (Key[2]==TEXT("inputs") || Key[2]==TEXT("outputs")))
				{
					Selection.NodeName=Key[1]; Selection.PinName=Key[3];
					for (UEdGraphNode* Node : Graph->Nodes) if (Node && Layout.NodeKeys.FindRef(Node)==Key[1])
					{
						Selection.BoundNode=Node->NodeGuid; TMap<FName,int32> Counts;
						for (UEdGraphPin* Pin : Node->Pins) if (Pin && !Pin->bOrphanedPin && (Pin->Direction==EGPD_Input)==(Key[2]==TEXT("inputs")))
						{
							const int32 Number=++Counts.FindOrAdd(Pin->PinName);
							if ((Pin->PinName.ToString()+(Number>1 ? TEXT("#")+FString::FromInt(Number) : FString()))==Key[3])
							{Selection.BoundPin=Pin->PinId; break;}
						}
						break;
					}
					if (!Selection.BoundPin.IsValid()) return Error(Issue,TEXT("pin_missing"),TEXT("Select an existing graph pin."));
				}
				if (!TryQueryBlueprintNodeCandidates(Selection,Json,Cause,&NativeContext)) return Error(Issue,Cause.Code,Cause.PublicMessage);
			}
			else return Error(Issue,TEXT("location_required"),TEXT("Select a graph or a component parent for its creation menu."));
			FObject Catalog;
			if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json),Catalog)) return Error(Issue,TEXT("catalog_unavailable"),TEXT("The native action menu could not be read."));
			TArray<FString> Names;
			if (!Catalog->TryGetStringArrayField(TEXT("names"),Names)) return Error(Issue,TEXT("catalog_unavailable"),TEXT("The native action menu did not return its candidates."));
			bool bTemplate=false; Request.TryGetBoolField(TEXT("template"),bTemplate);
			const FObject* Select=nullptr;
			Request.TryGetObjectField(TEXT("select"),Select);
			if (Select) for (const auto& Field : (*Select)->Values)
			{
				if (Field.Value->Type!=EJson::String) return Error(Issue,TEXT("invalid_selection"),TEXT("Use the candidate's readable selection fields."));
				NativeContext.CandidateSelect.Add(Field.Key,Field.Value->AsString());
			}
			if ((bTemplate || Select) && Names.Contains(Text)) Names={Text};
			for (const auto& Name : Names)
			{
				auto Row=MakeShared<FJsonObject>();
				if (Names.Num()==1 && (bTemplate || Select))
				{
					UeAgentPaletteSearch::FCandidate Native;
					const bool Resolved=bGraph ? UeAgentPaletteSearch::TryResolveBlueprintActionCandidate(NativeContext,Name,{},Native,Cause)
						: UeAgentPaletteSearch::TryResolveActorComponentCandidate(Name,{},Native,Cause,NativeContext.CandidateSelect);
					if (!Resolved)
					{
						const Contract::FDiagnostic* Evidence=&Cause;
						while (!Evidence->CandidateChoices && Evidence->PublicCause) Evidence=Evidence->PublicCause.Get();
						if (!Evidence->CandidateChoices) return Error(Issue,Cause.Code,Cause.PublicMessage);
						Row->SetStringField(TEXT("name"),Name); Row->SetField(TEXT("choose"),Evidence->CandidateChoices);
						Items.Add(MakeShared<FJsonValueObject>(Row)); continue;
					}
					auto Fragment=MakeShared<FJsonObject>(),Candidate=MakeShared<FJsonObject>();
					Candidate->SetStringField(TEXT("name"),Name);
					if (Select) Candidate->SetObjectField(TEXT("select"),*Select);
					Fragment->SetObjectField(TEXT("candidate"),Candidate);
					if (bGraph && Key.Num()>=4)
					{
						auto Context=MakeShared<FJsonObject>();
						Context->SetStringField(TEXT("node"),Key[1]);Context->SetStringField(TEXT("pin"),Key[3]);
						Fragment->SetObjectField(TEXT("candidate_context"),Context);
					}
					if (!Parent.IsEmpty()) Fragment->SetStringField(TEXT("parent"),Parent);
					Row->SetObjectField(TEXT("into"),At({bGraph ? TEXT("nodes") : TEXT("components")}));
					FString Base=Name; Base.RemoveSpacesInline();
					FString KeyName=Base;
					const FObject* Members=nullptr;
					if (Draft && Draft->TryGetObjectField(bGraph ? TEXT("nodes") : TEXT("components"),Members))
						for (int32 Number=2;(*Members)->HasField(KeyName);++Number) KeyName=Base+TEXT("#")+FString::FromInt(Number);
					auto Record=MakeShared<FJsonObject>(); Record->SetObjectField(KeyName,Fragment);
					Row->SetObjectField(TEXT("entry"),Record);
				}
				else Row->SetStringField(TEXT("name"),Name);
				Items.Add(MakeShared<FJsonValueObject>(Row));
			}
			Out->SetArrayField(TEXT("items"),MoveTemp(Items)); return true;
		}
		FSelected Native;
		FObject Doc;
		if (Draft) Doc=MakeShared<FJsonObject>(*Draft);
		else
		{
			TSet<FString> Files{File};
			if (!ReadDocuments(Target,&Files,Native,Issue)) return false;
			Doc=Native.Doc;
		}
		if (!Doc) return Error(Issue,TEXT("file_not_found"),TEXT("This native Blueprint does not have the selected document."));
		TArray<FString> Scope=Key;
		if (Want==TEXT("existing") && Scope.IsEmpty() && (bGraph || File==Components)) Scope.Add(bGraph?TEXT("nodes"):TEXT("components"));
		FValue Current=ValueAt(Doc,Scope);
		if (!Current) return Error(Issue,TEXT("location_not_found"),TEXT("The current source does not contain this Blueprint location."));
		if (Want==TEXT("existing"))
		{
			if (Current->Type==EJson::Object)
			{
				TArray<FString> Names; Current->AsObject()->Values.GetKeys(Names); Names.Sort();
				for (const FString& Name : Names) if (Name.Contains(Text))
				{
					auto Row=MakeShared<FJsonObject>(); auto Path=Scope; Path.Add(Name);
					Row->SetObjectField(TEXT("at"),At(Path));
				if (bGraph && Scope.Num()==1 && Scope[0]==TEXT("nodes"))
				{
					FString Base=Name;
					int32 Suffix;
					if (Base.FindLastChar('#',Suffix) && Base.Mid(Suffix+1).IsNumeric()) Base.LeftInline(Suffix);
					if (Current->AsObject()->HasField(Base+TEXT("#2")))
					{
						auto From=ValueAt(Doc,{TEXT("nodes"),Name,TEXT("inputs"),TEXT("self"),TEXT("from")});
						if (From && From->Type==EJson::Array && !From->AsArray().IsEmpty() && From->AsArray()[0]->Type==EJson::Object)
							Row->SetStringField(TEXT("why"),String(*From->AsArray()[0]->AsObject(),TEXT("node")));
					}
				}
					Row->SetStringField(TEXT("_kind"),Scope.Num()==1 && Scope[0]==TEXT("nodes") ? TEXT("node") :
						Scope.Num()==1 && Scope[0]==TEXT("components") ? TEXT("component") : TEXT("field"));
					Items.Add(MakeShared<FJsonValueObject>(Row));
				}
			}
			else { auto Row=MakeShared<FJsonObject>(); Row->SetObjectField(TEXT("at"),At(Scope)); Items.Add(MakeShared<FJsonValueObject>(Row)); }
		}
		else if (Want==TEXT("rules"))
		{
		if (bGraph && Scope.Num()>=4 && Scope[0]==TEXT("nodes") && (Scope[2]==TEXT("inputs") || Scope[2]==TEXT("outputs")))
		{
			auto Path=Scope; Path.SetNum(4);
			auto Port=ValueAt(Doc,Path);
			if (Port && Port->Type==EJson::Object)
			{
				auto Rule=MakeShared<FJsonObject>(*Port->AsObject());
				const bool Input=Scope[2]==TEXT("inputs");
				Rule->SetStringField(TEXT("direction"),Input ? TEXT("input") : TEXT("output"));
				Rule->SetBoolField(TEXT("editable"),Input && (Scope.Num()==4 || Scope[4]==TEXT("from") || (Scope[4]==TEXT("value") && Rule->HasField(TEXT("value")))));
				Out->SetObjectField(TEXT("rule"),Rule); return true;
			}
		}
			int32 Properties=Scope.Find(TEXT("properties"));
			auto FieldKey=Scope;
			if (Properties!=INDEX_NONE && Scope.IsValidIndex(Properties+2))
			{
				FieldKey.SetNum(Properties+3);
				auto Field=ValueAt(Doc,FieldKey);
				UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
				auto* BP=OpenBlueprint(Target,Scratch,Issue); if (!BP) return false;
				FLayout Layout(*BP,Target);
				UStruct* Type=File==Defaults ? BP->GeneratedClass.Get() : nullptr;
				if (File==Components && Scope.Num()>=2) if (auto* const* Node=Layout.NodesByKey.Find(Scope[1])) Type=(*Node)->ComponentClass;
				if (Type && Field && Field->Type==EJson::Object)
					if (const auto* P=FindFProperty<FProperty>(Type,*FieldKey.Last()))
					{
						bool Editable=true; Field->AsObject()->TryGetBoolField(TEXT("editable"),Editable);
						Out->SetObjectField(TEXT("rule"),ReflectedFieldRule(*P,*Field->AsObject(),Editable)); return true;
					}
			}
			return Error(Issue,TEXT("field_not_found"),TEXT("Select a reflected property or a concrete pin."));
		}
		else if (Want==TEXT("relations"))
		{
			auto Add=[&](const TCHAR* Via,const FString& OtherFile,const TArray<FString>& Path,const FString& Pin=FString())
			{
				auto R=MakeShared<FJsonObject>(); R->SetStringField(TEXT("via"),Via); R->SetObjectField(TEXT("at"),Address(Root,OtherFile,Path));
			if (!Pin.IsEmpty())
			{
				R->SetStringField(TEXT("pin"),Pin);
				if (Pin==TEXT("self")) R->SetStringField(TEXT("_pin_label"),TEXT("Target"));
			}
			Items.Add(MakeShared<FJsonValueObject>(R));
			};
			if (Key.Num()>=2 && File==Components)
			{
				auto ComponentsMap=Doc->GetObjectField(TEXT("components")); auto Owner=ComponentsMap->GetObjectField(Key[1]);
				const auto P=String(*Owner,TEXT("parent")); if (!P.IsEmpty()) Add(TEXT("parent"),File,{TEXT("components"),P});
				for (const auto& Child : ComponentsMap->Values)
					if (Child.Value->Type==EJson::Object && String(*Child.Value->AsObject(),TEXT("parent"))==Key[1]) Add(TEXT("child"),File,{TEXT("components"),Child.Key});
			}
			else if (Key.Num()>=2 && bGraph)
			{
				auto Nodes=Doc->GetObjectField(TEXT("nodes"));
				for (const auto& Pair : Nodes->Values)
				{
					if (Pair.Value->Type!=EJson::Object) continue;
					const auto Node=Pair.Value->AsObject();
					const FObject* Inputs=nullptr;
					if (Pair.Key==Key[1])
					{
						FString Variable=String(*Node,TEXT("variable"));
						if (!Variable.IsEmpty())
						{
							// Variable nodes may refer to SCS members or ordinary declared variables.
							const FObject* Bindings=nullptr;
							bool Component=false;
							if (Target.Bindings && Target.Bindings->TryGetObjectField(Components,Bindings))
							{
								Component=(*Bindings)->HasField(Variable);
								const FObject* Names=nullptr; FString BoundKey;
								if ((*Bindings)->TryGetObjectField(TEXT("$names"),Names) && (*Names)->TryGetStringField(Variable,BoundKey))
								{ Component=true; Variable=BoundKey; }
							}
							const auto Name=Component ? TEXT("components") : TEXT("members");
							const auto OwnerFile=Component ? Components : Entry;
							const bool Writes=String(*Node,TEXT("class")).EndsWith(TEXT(".K2Node_VariableSet"));
							Add(Writes ? TEXT("writes") : TEXT("reads"),OwnerFile,{Name,Variable});
							if (!Writes) Add(TEXT("input_from"),OwnerFile,{Name,Variable});
						}
					}
					if (!Node->TryGetObjectField(TEXT("inputs"),Inputs)) continue;
					for (const auto& Port : (*Inputs)->Values)
					{
						const TArray<FValue>* From=nullptr;
						if (Port.Value->Type!=EJson::Object || !Port.Value->AsObject()->TryGetArrayField(TEXT("from"),From)) continue;
						for (const auto& Connection : *From) if (Connection->Type==EJson::Object)
						{
							const auto End=Connection->AsObject(); const FString FromNode=String(*End,TEXT("node"));
							if (Pair.Key==Key[1]) Add(TEXT("input_from"),File,{TEXT("nodes"),FromNode},Port.Key);
							if (FromNode==Key[1]) Add(TEXT("output_to"),File,{TEXT("nodes"),Pair.Key},String(*End,TEXT("pin")));
							if (Pair.Key==Key[1] && String(*Port.Value->AsObject(),TEXT("kind"))==TEXT("exec")) Add(TEXT("exec_from"),File,{TEXT("nodes"),FromNode},Port.Key);
						}
					}
				}
			}
			else return Error(Issue,TEXT("location_required"),TEXT("Choose the member or node whose relationships you want."));
		}
		Out->SetArrayField(TEXT("items"),MoveTemp(Items)); return true;
	}
}
