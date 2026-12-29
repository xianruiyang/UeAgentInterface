#include "BlueprintDraft.h"
#include "UeAgentAssetSearchText.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "UeAgentEditDiscovery.h"
#include "UeAgentJsonFields.h"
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
			FObject Index;
			bool Put(const FString&,const TSharedRef<FJsonObject>& Value,const FObject& Ids,FIssue&) override
			{
				Doc=Value;
				Index=Ids;
				return true;
			}
			void TrackPackage(const FString&) override {}
		};
		FObject Address(const FString& Root,const FString& File,const TArray<FString>& Keys)
		{
			auto At=MakeShared<FJsonObject>(); At->SetStringField(TEXT("root"),Root); At->SetStringField(TEXT("file"),File);
			TArray<FValue> Path;
			for (const auto& K : Keys) Path.Add(MakeShared<FJsonValueString>(K));
			if (!Path.IsEmpty()) At->SetArrayField(TEXT("key"),MoveTemp(Path)); return At;
		}

		// Only borrow search metadata for rows still describing the same native node.
		// Don't resurrect an omitted/deleted row or apply a saved title to its replacement.
		FObject SearchableNodes(const FObject& Nodes,const FObject& Index,const FString& Text)
		{
			const FObject* Names=nullptr;
			if (!Nodes || !Index || Text.IsEmpty() || !Index->TryGetObjectField(SearchMembers,Names)) return Nodes;
			FObject View;
			for (const auto& Pair : Nodes->Values)
			{
				const FString& Id=UaiJson::Name(Pair.Key);
				const FObject* Info=nullptr;
				if (!(*Names)->TryGetObjectField(Id,Info) || Pair.Value->Type!=EJson::Object) continue;
				const auto Row=Pair.Value->AsObject();
				if (Row->HasField(TEXT("candidate")) || Row->HasField(TEXT("name")) || Row->HasField(TEXT("$delete"))) continue;
				bool bSame=true;
				for (const TCHAR* Field : {TEXT("class"),TEXT("function"),TEXT("variable")})
					if (String(*Row,Field)!=String(**Info,Field)) { bSame=false; break; }
				if (!bSame) continue;
				if (!View) View=MakeShared<FJsonObject>(*Nodes);
				View->SetField(Id,(*Names)->TryGetField(Id));
			}
			return View ? View : Nodes;
		}

		// Declarations are written in blueprint.hjson. They are not native graph
		// actions: resolve them against the document even before the first write.
		void Declarations(const FJsonObject& Doc,const FString& Root,const TArray<FString>& Key,
			const FJsonObject& Request,FJsonObject& Out)
		{
			const bool bMembers=Key.IsEmpty() || Key[0]==TEXT("members");
			const bool bGraphs=Key.IsEmpty() || Key[0]==TEXT("graphs");
			const TCHAR* Scalars[]={TEXT("bool"),TEXT("int"),TEXT("int64"),TEXT("byte"),TEXT("float"),TEXT("double"),TEXT("name"),TEXT("string"),TEXT("text")};
			TArray<FValue> Kinds;
			for (const TCHAR* Kind:Scalars) Kinds.Add(MakeShared<FJsonValueString>(Kind));
			if (String(Request,TEXT("want"))==TEXT("rules"))
			{
				auto Rule=MakeShared<FJsonObject>();
				if (bMembers)
				{
					auto Member=Group(Rule,TEXT("members"));
					Member->SetStringField(TEXT("new"),TEXT("Use the variable name as key, e.g. {kind: \"bool\"}. Optional: name, category, value. No type or pin_type wrapper."));
					Member->SetArrayField(TEXT("scalar_kinds"),MoveTemp(Kinds));
					Member->SetStringField(TEXT("typed"),TEXT("For struct, enum, object, class, softobject, softclass or interface add class with its UE type path."));
					Member->SetStringField(TEXT("existing"),TEXT("Keep the key. Edit name/category/kind/class here and existing defaults under class_defaults."));
				}
				if (bGraphs)
				{
					auto Graph=Group(Rule,TEXT("graphs"));
					Graph->SetStringField(TEXT("new"),TEXT("Key = graph name. Set kind to function, macro or event. Start graphs/<key>.hjson with {nodes: {}}."));
					Graph->SetStringField(TEXT("function"),TEXT("UE creates the entry. On the destination use inputs.execute.from: [{node: \"<key>\", pin: \"then\"}]. New inputs accept value or from only."));
				}
				Out.SetObjectField(TEXT("rule"),Rule);
				return;
			}

			const FString Text=String(Request,TEXT("text")).TrimStartAndEnd();
			const UE::UAI::FAssetSearchText SearchText(Text);
			bool bTemplate=false;
			Request.TryGetBoolField(TEXT("template"),bTemplate);
			TSet<FName> Taken;
			for (const TCHAR* GroupName:{TEXT("members"),TEXT("graphs")})
			{
				const FObject* GroupFields=nullptr;
				if (!Doc.TryGetObjectField(GroupName,GroupFields)) continue;
				for (const auto& Pair:(*GroupFields)->Values)
				{
					Taken.Add(FName(*UaiJson::Name(Pair.Key)));
					if (Pair.Value->Type==EJson::Object)
						Taken.Add(FName(*String(*Pair.Value->AsObject(),TEXT("name"))));
				}
			}
			TArray<FValue> Items;
			auto Add=[&](bool bVariable,const FString& Kind,const FString& Base)
			{
				auto Row=MakeShared<FJsonObject>();
				Row->SetStringField(TEXT("_kind"),bVariable ? TEXT("member") : TEXT("graph"));
				Row->SetStringField(TEXT("name"),bVariable ? TEXT("variable") : Kind);
				Items.Add(MakeShared<FJsonValueObject>(Row));
				if (!bTemplate) return;
				const FString Id=AssetEdit::AvailableKey(Base,{},[&](const FString& Name){return Taken.Contains(FName(*Name));});
				auto Declaration=MakeShared<FJsonObject>();
				AssetEdit::SetCandidateEntry(*Row,Address(Root,Entry,{bVariable ? TEXT("members") : TEXT("graphs")}),Id,Declaration);
				Declaration->SetStringField(TEXT("kind"),Kind);
				if (bVariable)
				{
					Row->SetArrayField(TEXT("scalar_kinds"),MoveTemp(Kinds));
					return;
				}
				Declaration->SetStringField(TEXT("file"),TEXT("graphs")/(Id+TEXT(".hjson")));
				Group(Row,TEXT("document"))->SetObjectField(TEXT("nodes"),MakeShared<FJsonObject>());
				if (Kind==TEXT("function"))
				{
					auto Endpoint=MakeShared<FJsonObject>();
					Endpoint->SetStringField(TEXT("node"),Id);
					Endpoint->SetStringField(TEXT("pin"),TEXT("then"));
					Group(Group(Row,TEXT("inputs")),TEXT("execute"))->SetArrayField(TEXT("from"),{MakeShared<FJsonValueObject>(Endpoint)});
					Row->SetStringField(TEXT("hint"),TEXT("UE creates the entry. Put inputs on the destination node. Rename the key, file and source node together."));
				}
			};
			if (bMembers)
			{
				if (Text.IsEmpty() || SearchText.Equals(TEXT("variable")) || SearchText.Equals(TEXT("member")) ||
					SearchText.Equals(TEXT("boolean"))) Add(true,TEXT("bool"),TEXT("NewVariable"));
				else for (const TCHAR* Kind:Scalars)
					if (SearchText.Equals(Kind)) { Add(true,Kind,TEXT("NewVariable"));break; }
			}
			if (bGraphs)
			{
				for (const TCHAR* Type:{TEXT("Function"),TEXT("Macro"),TEXT("Event")})
				{
					const FString Label(Type);
					if (SearchText.Matches(Label+TEXT(" Graph")))
						Add(false,Label.ToLower(),Label==TEXT("Event") ? TEXT("NewEventGraph") : TEXT("New")+Label);
				}
			}
			Out.SetArrayField(TEXT("items"),MoveTemp(Items));
		}

		// The root owns declaration names. For each child the edited document
		// takes precedence over the compact key -> identity map of an unedited file.
		bool FindInBlueprint(const FTarget& Target,const FJsonObject* Documents,const FString& Root,
			const FString& Text,const FString& Kind,FJsonObject& Out,FIssue& Issue)
		{
			auto Object=[](const FJsonObject* Owner,const FString& Name)->FObject
			{
				const FObject* Value=nullptr;
				return Owner && Owner->TryGetObjectField(Name,Value) ? *Value : nullptr;
			};
			FObject Declaration;
			TMap<FString,FObject> NativeKeys;
			if (Documents) Declaration=Object(Documents,Entry);
			else
			{
				UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
				auto* BP=OpenBlueprint(Target,Scratch,Issue);
				if (!BP) return false;
				FLayout Layout(*BP,Target,!Text.IsEmpty() && !Kind.Equals(TEXT("pin"),ESearchCase::IgnoreCase));
				Declaration=DescribeEntry(Layout,*BP);
				NativeKeys=MoveTemp(Layout.Bindings);
			}
			if (!Declaration) return Error(Issue,TEXT("file_not_found"),TEXT("The Blueprint declaration document was not found."));
			auto Children=[&](const FString& File,const TCHAR* Collection)
			{
				auto Index=Documents ? Object(Target.Bindings.Get(),File) : NativeKeys.FindRef(File);
				if (auto Doc=Object(Documents,File))
				{
					auto Rows=Object(Doc.Get(),Collection);
					return FCString::Strcmp(Collection,TEXT("nodes"))==0 ? SearchableNodes(Rows,Index,Text) : Rows;
				}
				if (const auto Names=Object(Index.Get(),SearchMembers)) return Names;
				return Index;
			};
			TArray<FValue> Items;
			const bool bPins=Kind.Equals(TEXT("pin"),ESearchCase::IgnoreCase);
			const bool bLookForPins=bPins || (Kind.IsEmpty() && !Text.IsEmpty());
			const FString Reserved[] = {InputSources, TEXT("$names"), SearchMembers};
			auto Collect=[&](const FObject& Map,const FString& File,const FString& Collection,const TCHAR* ItemKind)
			{
				if (!Map || bPins) return;
				AssetEdit::FDocumentCollection Spec{File,{},ItemKind,false,TEXT("name")};
				if (Spec.Kind==TEXT("member")) Spec.CategoryField=TEXT("category");
				if (!Collection.IsEmpty()) Spec.Path.Add(Collection);
				AssetEdit::AppendNamedMatches(*Map,Root,Spec,Text,Items,Reserved);
			};
			Collect(Declaration,Entry,{},TEXT("field"));
			Collect(Object(Declaration.Get(),TEXT("members")),Entry,TEXT("members"),TEXT("member"));
			const auto Graphs=Object(Declaration.Get(),TEXT("graphs"));
			Collect(Graphs,Entry,TEXT("graphs"),TEXT("graph"));
			if (Declaration->HasField(TEXT("components")))
				Collect(Children(Components,TEXT("components")),Components,TEXT("components"),TEXT("component"));
			if (Graphs)
			{
				TArray<FString> Names;
				TArray<FValue> NodeFiles;
				UaiJson::GetKeys(Graphs->Values,Names);
				Names.Sort();
				for (const auto& Name:Names)
				{
					const auto Graph=Object(Graphs.Get(),Name);
					bool Deleted=false;
					if (!Graph || (Graph->TryGetBoolField(TEXT("$delete"),Deleted) && Deleted)) continue;
					FString File=String(*Graph,TEXT("file"));
					if (File.IsEmpty()) File=TEXT("graphs")/(Name+TEXT(".hjson"));
					if (!bPins) Collect(Children(File,TEXT("nodes")),File,TEXT("nodes"),TEXT("node"));
					if (bLookForPins && Items.IsEmpty()) NodeFiles.Add(MakeShared<FJsonValueString>(File));
				}
				if (Items.IsEmpty() && !NodeFiles.IsEmpty()) Out.SetArrayField(TEXT("_node_files"),MoveTemp(NodeFiles));
			}
			Out.SetArrayField(TEXT("items"),MoveTemp(Items));
			return true;
		}
	}
	static bool FindOne(const FTarget& Target,const FJsonObject& Request,const TArray<FString>& Key,
		const FJsonObject* Draft,FObject& Out,FIssue& Issue,UBlueprint* Proposed,TSet<FString>* Reserved);

	bool Find(const FTarget& Target,const FJsonObject& Request,const TArray<FString>& Key,const FJsonObject* Draft,FObject& Out,FIssue& Issue,UBlueprint* Proposed)
	{
		if (String(Request,TEXT("want"))!=TEXT("addable"))
			return FindOne(Target,Request,Key,Draft,Out,Issue,Proposed,nullptr);
		UeAgentAuthoringNativeDefaults::FScratchScope Scope;
		UeAgentPaletteSearch::FBlueprintActionBatchScope QueryBatch(true);
		if (!Request.HasField(TEXT("_candidate_names")))
			return FindOne(Target,Request,Key,Draft,Out,Issue,Proposed,nullptr);
		if (!Proposed) Proposed=OpenBlueprint(Target,Scope,Issue);
		if (!Proposed) return false;
		TSet<FString> Reserved;
		Out=ResolveCandidateNames(Request,[&](const FJsonObject& Single)->FObject
		{
			FObject Row;
			if (!FindOne(Target,Single,Key,Draft,Row,Issue,Proposed,&Reserved)) return nullptr;
			return Row;
		});
		return Out.IsValid();
	}

	static bool FindOne(const FTarget& Target,const FJsonObject& Request,const TArray<FString>& Key,
		const FJsonObject* Draft,FObject& Out,FIssue& Issue,UBlueprint* Proposed,TSet<FString>* Reserved)
	{
		FString Root=Target.Package, File=Entry;
		const FObject* Selected=nullptr;
		if (Request.TryGetObjectField(TEXT("at"),Selected))
		{ (*Selected)->TryGetStringField(TEXT("root"),Root); (*Selected)->TryGetStringField(TEXT("file"),File); }
		else Request.TryGetStringField(TEXT("at"),Root);
		FString Want=TEXT("existing"); Request.TryGetStringField(TEXT("want"),Want);
		const FString Text=String(Request,TEXT("text"));
		const UE::UAI::FAssetSearchText SearchText(Text);
		bool bGraph=File.StartsWith(TEXT("graphs/"));
		Out=MakeShared<FJsonObject>(); TArray<FValue> Items;
		auto At=[&](const TArray<FString>& Path){return Address(Root,File,Path);};
		const FString Filter=String(Request,TEXT("_kind_filter"));
		bool Across=false;
		if (Request.TryGetBoolField(TEXT("_across_documents"),Across) && Across)
			return FindInBlueprint(Target,Draft,Root,Text,Filter,*Out,Issue);
		const bool bNeedsGraph=Want==TEXT("addable") && Key.Num()==1 && Key[0]==TEXT("nodes") &&
			(Filter.IsEmpty() || Filter.Equals(TEXT("node"),ESearchCase::IgnoreCase));
		if (File==Entry && (bNeedsGraph || Key.IsEmpty() || Key[0]==TEXT("members") || Key[0]==TEXT("graphs")) &&
			((Want==TEXT("addable") && Key.Num()<=1) || (Want==TEXT("rules") && Key.Num()<=3)))
		{
			FSelected Native;
			if (!Draft)
			{
				const TSet<FString> Files{File};
				if (!ReadDocuments(Target,&Files,Native,Issue)) return false;
				Draft=Native.Doc.Get();
			}
			if (!Draft) return Error(Issue,TEXT("file_not_found"),TEXT("The Blueprint declaration document was not found."));
			if (bNeedsGraph) Out->SetArrayField(TEXT("items"),{});
			else Declarations(*Draft,Root,Key,Request,*Out);
			// New nodes require a concrete graph, even when only one graph currently exists.
			const FString RequestedKind=String(Request,TEXT("_kind_filter")).ToLower();
			const TArray<FValue>* Rows=nullptr;
			if (bNeedsGraph || (Want==TEXT("addable") && (Key.IsEmpty() || Key[0]==TEXT("graphs")) &&
				(RequestedKind==TEXT("node") || (RequestedKind.IsEmpty() && Key.IsEmpty() &&
					Out->TryGetArrayField(TEXT("items"),Rows) && Rows->IsEmpty()))))
			{
				auto Owner=MakeShared<FJsonObject>();
				Owner->SetStringField(TEXT("kind"),TEXT("node"));
				Owner->SetObjectField(TEXT("find_owner_at"),Address(Root,Entry,{TEXT("graphs")}));
				TArray<FValue> Choices{MakeShared<FJsonValueObject>(Owner)};
				if (!bNeedsGraph && RequestedKind.IsEmpty() && Draft->HasField(TEXT("components")))
				{
					auto Place=MakeShared<FJsonObject>();
					Place->SetStringField(TEXT("kind"),TEXT("component"));
					Place->SetObjectField(TEXT("at"),Address(Root,Components,{TEXT("components")}));
					Choices.Add(MakeShared<FJsonValueObject>(Place));
				}
				auto Miss=MakeShared<FJsonObject>();
				Miss->SetStringField(TEXT("reason"),TEXT("select_owner"));
				Miss->SetArrayField(TEXT("choices"),MoveTemp(Choices));
				Out->SetObjectField(TEXT("miss"),Miss);
			}
			return true;
		}
		if (Want==TEXT("addable"))
		{
			if (File==Entry && Key.Num()==2 && Key[0]==TEXT("graphs"))
			{
				const FObject* Graphs=nullptr;
				const FObject* Selection=nullptr;
				FString DeclaredFile;
				if (Draft && Draft->TryGetObjectField(TEXT("graphs"),Graphs) &&
					(*Graphs)->TryGetObjectField(Key[1],Selection))
				{
					(*Selection)->TryGetStringField(TEXT("file"),DeclaredFile);
				}
				File=DeclaredFile.IsEmpty() ? TEXT("graphs")/(Key[1]+TEXT(".hjson")) : DeclaredFile;
				bGraph=true;
				Draft=nullptr; // The entry document does not contain this graph's node map.
			}
			UeAgentAuthoringNativeDefaults::FScratchScope NewScope;
			if (Target.Create && !Proposed)
			{
				Proposed=OpenBlueprint(Target,NewScope,Issue);
				if (!Proposed) return false;
			}
			const double StartedSearch=FPlatformTime::Seconds();
			Contract::FDiagnostic Cause;
			FString Json;
			FString Parent;
			UeAgentPaletteSearch::FSearchParams NativeContext;
			TMap<FString,FString> Requested;
			bool bResolved=false;
			bool bChoice=false;
			UeAgentPaletteSearch::FCandidate ResolvedCandidate;
			FObject Pins;
			const auto InspectPins=[&](const UEdGraphNode& Node)
			{
				Pins=MakeShared<FJsonObject>();
				DescribeTemplatePins(Node,*Pins);
			};
			bool bTemplate=false; Request.TryGetBoolField(TEXT("template"),bTemplate);
			FObject NativeMembers;
			TArray<FString> Suggestions;
			const FObject* Select=nullptr;
			Request.TryGetObjectField(TEXT("select"),Select);
			if (Select) for (const auto& Field : (*Select)->Values)
			{
				if (Field.Value->Type!=EJson::String) return Error(Issue,TEXT("invalid_selection"),TEXT("Use the candidate's readable selection fields."));
				Requested.Add(UaiJson::Name(Field.Key),Field.Value->AsString());
			}
			if (File==Components)
			{
				using namespace DomainAdapters::Blueprint::Component;
				if (Key.Num()>=2) Parent=Key[1];
				if (!TryQueryBlueprintComponentCandidates({Target.Package,Parent,Text,Proposed,bTemplate && !Select},Json,Cause,Select ? nullptr : &Suggestions)) return AssetEdit::NativeDraftError(Issue, Cause);
			}
			else if (bGraph)
			{
				using namespace DomainAdapters::Blueprint::Node;
				FUeAgentBlueprintNodeCandidateQuery Selection;
				UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
				auto* BP=Proposed ? Proposed : OpenBlueprint(Target,Scratch,Issue); if (!BP) return false;
				FLayout Layout(*BP,Target);
				auto* Graph=Layout.GraphFiles.FindRef(File);
				if (!Graph) {Out->SetStringField(TEXT("pending"),TEXT("Declare this graph in blueprint.hjson first."));Out->SetArrayField(TEXT("items"),{});return true;}
				NativeMembers=Layout.Bindings.FindRef(File);
				Selection.Target=BP->GetPathName(); Selection.GraphName=Graph->GetName(); Selection.Query=Text;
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
				if ((bTemplate || Select) && !Text.IsEmpty())
				{
					Selection.bContextOnly=true;
					if (!TryQueryBlueprintNodeCandidates(Selection,Json,Cause,&NativeContext)) return AssetEdit::NativeDraftError(Issue, Cause);
					NativeContext.CandidateSelect=Requested;
					NativeContext.bAllowJoinedDisplayName=bTemplate && !Select;
					bResolved=UeAgentPaletteSearch::TryResolveBlueprintActionCandidate(NativeContext,Text,{},ResolvedCandidate,Cause,InspectPins);
					bResolved=bResolved && ResolvedCandidate.SupportDiagnostic.Code!=TEXT("native_view_action_is_navigation_not_creation");
					for (const Contract::FDiagnostic* E=&Cause;!bResolved && E;E=E->PublicCause.Get())
						if (E->CandidateChoices.IsValid()) { bChoice=true; break; }
					if (Reserved && !bResolved && !bChoice && Cause.Code==TEXT("blueprint_action_candidate_not_found"))
					{
						auto Miss=MakeShared<FJsonObject>();
						Miss->SetStringField(TEXT("reason"),TEXT("no_exact_match"));
						if (Cause.ExpectedValue && Cause.ExpectedValue->Type==EJson::Array)
							Miss->SetField(TEXT("options"),Cause.ExpectedValue);
						Out->SetObjectField(TEXT("miss"),Miss);
						Out->SetArrayField(TEXT("items"),{});
						return true;
					}
					Selection.bContextOnly=false;
				}
				if (!bResolved && !bChoice && !TryQueryBlueprintNodeCandidates(Selection,Json,Cause,&NativeContext)) return AssetEdit::NativeDraftError(Issue, Cause);
			}
			else return Error(Issue,TEXT("location_required"),TEXT("Select blueprint.hjson members or graphs, a graph's nodes, or a parent in components.hjson."));
			FObject Catalog;
			if (!bResolved && !bChoice && !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json),Catalog)) return Error(Issue,TEXT("catalog_unavailable"),TEXT("The native action menu could not be read."));
			TArray<FString> Names;
			NativeContext.CandidateSelect=Requested;
			if (bResolved) Names.Add(UeAgentPaletteSearch::GetBlueprintActionPublicName(ResolvedCandidate));
			else if (bChoice) Names.Add(Cause.CandidateName.IsEmpty() ? Text : Cause.CandidateName);
			else if (!Catalog->TryGetStringArrayField(TEXT("names"),Names)) return Error(Issue,TEXT("catalog_unavailable"),TEXT("The native action menu did not return its candidates."));
			const double GatheredSearch=FPlatformTime::Seconds();
			if (Select && Names.Contains(Text)) Names={Text};
			else if (bTemplate && !Select) SearchText.PreferFullNames(Names);
			for (const auto& Name : Names)
			{
				auto Row=MakeShared<FJsonObject>();
				Row->SetStringField(TEXT("_kind"),bGraph ? TEXT("node") : TEXT("component"));
				if (Names.Num()==1 && (bTemplate || Select))
				{
					UeAgentPaletteSearch::FCandidate Native;
					if (bResolved) Native=MoveTemp(ResolvedCandidate);
					const bool Resolved=bResolved || (!bChoice && (bGraph ? UeAgentPaletteSearch::TryResolveBlueprintActionCandidate(NativeContext,Name,{},Native,Cause,InspectPins)
						: UeAgentPaletteSearch::TryResolveActorComponentCandidate(Name,{},Native,Cause,NativeContext.CandidateSelect)));
					if (!Resolved)
					{
						const Contract::FDiagnostic* Evidence=&Cause;
						while (!Evidence->CandidateChoices && Evidence->PublicCause) Evidence=Evidence->PublicCause.Get();
						if (!Evidence->CandidateChoices) return AssetEdit::NativeDraftError(Issue, Cause);
						Row->SetStringField(TEXT("name"),Name); Row->SetField(TEXT("choose"),Evidence->CandidateChoices);
						Items.Add(MakeShared<FJsonValueObject>(Row)); continue;
					}
					auto Fragment=MakeShared<FJsonObject>(),Candidate=MakeShared<FJsonObject>();
					Candidate->SetStringField(TEXT("name"),Name);
					if (Select) Candidate->SetObjectField(TEXT("select"),*Select);
					else if (!Native.ResolvedSelect.IsEmpty())
					{
						auto Qualified = MakeShared<FJsonObject>();
						for (const auto& Field : Native.ResolvedSelect) Qualified->SetStringField(Field.Key, Field.Value);
						Candidate->SetObjectField(TEXT("select"), Qualified);
					}
					Fragment->SetObjectField(TEXT("candidate"),Candidate);
					FString Title = Name;
					SearchText.PreferTitle(Title,Native.Name);
					SearchText.PreferTitle(Title,Native.DisplayName);
					for (const TCHAR* Symbol : {TEXT("function_name"),TEXT("event_name"),TEXT("operation_name")})
						if (const FString* Value = Native.AuthoringSelectors.Find(Symbol)) SearchText.PreferTitle(Title,*Value);
					if (Title != Name) Row->SetStringField(TEXT("matched_name"),Title);
					if (bGraph && Key.Num()>=4)
					{
						auto Context=MakeShared<FJsonObject>();
						Context->SetStringField(TEXT("node"),Key[1]);Context->SetStringField(TEXT("pin"),Key[3]);
						Fragment->SetObjectField(TEXT("candidate_context"),Context);
					}
					if (!Parent.IsEmpty()) Fragment->SetStringField(TEXT("parent"),Parent);
					FString Base=Name; Base.RemoveSpacesInline();
					const FObject* Members=nullptr;
					if (Draft) Draft->TryGetObjectField(bGraph ? TEXT("nodes") : TEXT("components"),Members);
					const FObject* ProposedKeys=nullptr;
					if (Proposed && Target.Bindings) Target.Bindings->TryGetObjectField(File,ProposedKeys);
					const FString KeyName=AssetEdit::AvailableKey(Base,TEXT("#"),[&](const FString& Id)
					{
						return (Reserved && Reserved->Contains(Id)) || (Members && (*Members)->HasField(Id)) || (NativeMembers && NativeMembers->HasField(Id)) ||
							(ProposedKeys && (*ProposedKeys)->HasField(Id));
					});
					AssetEdit::SetCandidateEntry(*Row,At({bGraph ? TEXT("nodes") : TEXT("components")}),KeyName,Fragment);
					if (Reserved) Reserved->Add(KeyName);
					if (bGraph)
					{
						if (Pins) for (const auto& Field:Pins->Values) Row->SetField(UaiJson::Name(Field.Key),Field.Value);
						else Row->SetStringField(TEXT("pins"),TEXT("inspect_after_creation"));
					}
					UE_LOG(LogTemp,Display,TEXT("Asset edit blueprint_addable graph=%d lookup=%.6f template=%.6f"),int32(bGraph),
						GatheredSearch-StartedSearch,FPlatformTime::Seconds()-GatheredSearch);
				}
				else Row->SetStringField(TEXT("name"),Name);
				Items.Add(MakeShared<FJsonValueObject>(Row));
			}
			Out->SetArrayField(TEXT("items"),MoveTemp(Items));
			AssetEdit::SuggestCandidateNames(*Out,Suggestions);
			return true;
		}
		FSelected Native;
		FObject Doc;
		if (Proposed && bGraph)
		{
			const TSet<FString> Selection{File};
			const FLayout CurrentLayout(*Proposed,Target,Want==TEXT("existing") && !Text.IsEmpty(),&Selection);
			Native.Index=CurrentLayout.Bindings.FindRef(File);
			if (auto* G=CurrentLayout.GraphFiles.FindRef(File))
			{
				Doc=DescribeGraph(CurrentLayout,*G,Issue);
				if (!Doc) return false;
			}
		}
		else if (Draft)
		{
			Doc=MakeShared<FJsonObject>(*Draft);
			const FObject* Index=nullptr;
			if (Target.Bindings && Target.Bindings->TryGetObjectField(File,Index)) Native.Index=*Index;
		}
		else
		{
			TSet<FString> Files{File};
			if (!ReadDocuments(Target,&Files,Native,Issue)) return false;
			Doc=Native.Doc;
		}
		if (!Doc) return Error(Issue,TEXT("file_not_found"),TEXT("This native Blueprint does not have the selected document."));
		TArray<FString> Scope=Key;
		if (Want==TEXT("existing") && Scope.IsEmpty() && (bGraph || File==Components)) Scope.Add(bGraph?TEXT("nodes"):TEXT("components"));
		if (bGraph && Want==TEXT("rules") && TryDescribeNodeLayout(Doc,Scope,*Out,false)) return true;
		FValue Current=ReadDraftValue(Doc,Scope);
		if (!Current) return Error(Issue,TEXT("location_not_found"),TEXT("The current source does not contain this Blueprint location."));
		if (Want==TEXT("existing"))
		{
			const bool bNodeScope=bGraph && Scope.Num()>=1 && Scope.Num()<=3 && Scope[0]==TEXT("nodes") &&
				(Scope.Num()<3 || Scope[2]==TEXT("inputs") || Scope[2]==TEXT("outputs"));
			const bool bPins=bNodeScope && Filter.Equals(TEXT("pin"),ESearchCase::IgnoreCase);
			if (!bPins && bGraph && Scope==TArray<FString>{TEXT("nodes")} && Current->Type==EJson::Object)
			{
				const auto Rows=SearchableNodes(Current->AsObject(),Native.Index,Text);
				AssetEdit::AppendNamedMatches(*Rows,Root,{File,Scope,TEXT("node"),true,TEXT("name")},Text,Items);
				for (const auto& Value:Items)
				{
					const auto Row=Value->AsObject();
					const FString Name=Row->GetObjectField(TEXT("at"))->GetArrayField(TEXT("key")).Last()->AsString();
					FString Base=Name;
					int32 Suffix;
					if (Base.FindLastChar('#',Suffix) && Base.Mid(Suffix+1).IsNumeric()) Base.LeftInline(Suffix);
					if (!Current->AsObject()->HasField(Base+TEXT("#2"))) continue;
					const auto From=ReadDraftValue(Doc,{TEXT("nodes"),Name,TEXT("inputs"),TEXT("self"),TEXT("from")});
					if (From && From->Type==EJson::Array && !From->AsArray().IsEmpty() && From->AsArray()[0]->Type==EJson::Object)
						Row->SetStringField(TEXT("why"),String(*From->AsArray()[0]->AsObject(),TEXT("node")));
				}
			}
			else if (!bPins && Current->Type==EJson::Object)
			{
				TArray<FString> Names; UaiJson::GetKeys(Current->AsObject()->Values, Names); Names.Sort();
				for (const FString& Name : Names) if (SearchText.Matches(Name))
				{
					auto Row=MakeShared<FJsonObject>(); auto Path=Scope; Path.Add(Name);
					Row->SetObjectField(TEXT("at"),At(Path));
					Row->SetStringField(TEXT("_kind"),Scope.Num()==1 && Scope[0]==TEXT("components") ? TEXT("component") :
						Scope.Num()==1 && Scope[0]==TEXT("graphs") ? TEXT("graph") :
						Scope.Num()==1 && Scope[0]==TEXT("members") ? TEXT("member") : TEXT("field"));
					Items.Add(MakeShared<FJsonValueObject>(Row));
				}
			}
			else if (!bPins) { auto Row=MakeShared<FJsonObject>(); Row->SetObjectField(TEXT("at"),At(Scope)); Items.Add(MakeShared<FJsonValueObject>(Row)); }
			if (bPins || (bNodeScope && Filter.IsEmpty() && !Text.IsEmpty() && Items.IsEmpty()))
				Out->SetArrayField(TEXT("_node_files"),{MakeShared<FJsonValueString>(File)});
		}
		else if (Want==TEXT("rules"))
		{
		if (bGraph && Scope.Num()>=4 && Scope[0]==TEXT("nodes") && (Scope[2]==TEXT("inputs") || Scope[2]==TEXT("outputs")))
		{
			auto Path=Scope; Path.SetNum(4);
			auto Port=ReadDraftValue(Doc,Path);
			if (Port && Port->Type==EJson::Object)
			{
				auto Rule=MakeShared<FJsonObject>(*Port->AsObject());
				const bool Input=Scope[2]==TEXT("inputs");
				Rule->SetStringField(TEXT("direction"),Input ? TEXT("input") : TEXT("output"));
				Rule->SetBoolField(TEXT("editable"),Input && (Scope.Num()==4 || Scope[4]==TEXT("from") || (Scope[4]==TEXT("value") && Rule->HasField(TEXT("value")))));
				Out->SetObjectField(TEXT("rule"),Rule); return true;
			}
		}
			if (TryDescribePropertyDirectory(Doc,Scope,Request,*Out)) return true;
			int32 Properties=Scope.Find(TEXT("properties"));
			auto FieldKey=Scope;
			if (Properties!=INDEX_NONE && Scope.IsValidIndex(Properties+2))
			{
				FieldKey.SetNum(Properties+3);
				auto Field=ReadDraftValue(Doc,FieldKey);
				UeAgentAuthoringNativeDefaults::FScratchScope Scratch;
				auto* BP=Proposed ? Proposed : OpenBlueprint(Target,Scratch,Issue); if (!BP) return false;
				FLayout Layout(*BP,Target);
				UStruct* Type=File==Defaults ? BP->GeneratedClass.Get() : nullptr;
				if (File==Components && Scope.Num()>=2) if (auto* const* Node=Layout.NodesByKey.Find(Scope[1])) Type=(*Node)->ComponentClass;
				if (bGraph && Properties==2 && Scope[0]==TEXT("nodes"))
					if (auto* Node=Layout.FindNode(Layout.GraphFiles.FindRef(File),Scope[1])) Type=Node->GetClass();
				if (Type && Field && Field->Type==EJson::Object)
					if (const auto* P=FindFProperty<FProperty>(Type,*FieldKey.Last()))
					{
						bool Editable=true; Field->AsObject()->TryGetBoolField(TEXT("editable"),Editable);
						auto OwnerKey=FieldKey;
						OwnerKey.SetNum(Properties+1);
						auto Groups=ReadDraftValue(Doc,OwnerKey);
						Out->SetObjectField(TEXT("rule"),ReflectedFieldRule(*P,*Field->AsObject(),Editable,
							{Type,Groups && Groups->Type==EJson::Object ? Groups->AsObject().Get() : nullptr,nullptr,&Request,&Scope,Draft!=nullptr,Properties}));
						return true;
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
					if (Child.Value->Type==EJson::Object && String(*Child.Value->AsObject(),TEXT("parent"))==Key[1]) Add(TEXT("child"),File,{TEXT("components"),UaiJson::Name(Child.Key)});
			}
			else if (Key.Num()>=2 && bGraph)
			{
				auto Nodes=Doc->GetObjectField(TEXT("nodes"));
				for (const auto& Pair : Nodes->Values)
				{
					const FString& PairName = UaiJson::Name(Pair.Key);
					if (Pair.Value->Type!=EJson::Object) continue;
					const auto Node=Pair.Value->AsObject();
					const FObject* Inputs=nullptr;
					if (PairName==Key[1])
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
						const FString& PortName = UaiJson::Name(Port.Key);
						const TArray<FValue>* From=nullptr;
						if (Port.Value->Type!=EJson::Object || !Port.Value->AsObject()->TryGetArrayField(TEXT("from"),From)) continue;
						for (const auto& Connection : *From) if (Connection->Type==EJson::Object)
						{
							const auto End=Connection->AsObject(); const FString FromNode=String(*End,TEXT("node"));
							if (PairName==Key[1]) Add(TEXT("input_from"),File,{TEXT("nodes"),FromNode},PortName);
							if (FromNode==Key[1]) Add(TEXT("output_to"),File,{TEXT("nodes"),PairName},String(*End,TEXT("pin")));
							if (PairName==Key[1] && String(*Port.Value->AsObject(),TEXT("kind"))==TEXT("exec")) Add(TEXT("exec_from"),File,{TEXT("nodes"),FromNode},PortName);
						}
					}
				}
			}
			else return Error(Issue,TEXT("location_required"),TEXT("Choose the member or node whose relationships you want."));
		}
		Out->SetArrayField(TEXT("items"),MoveTemp(Items)); return true;
	}
}
