#include "Domains/Rigging/Authoring/UeAgentRiggingDraft.h"
#include "UeAgentAssetSearchText.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "UeAgentEditDiscovery.h"
#include "Domains/Rigging/UeAgentControlRigAssetAccess.h"
#include "Composition/GraphCompound/UeAgentCompileReadback.h"
#include "UeAgentJsonFields.h"
#include "Compatibility/UeAgentControlRigBlueprint.h"
#include "Domains/Rigging/Authoring/UeAgentRiggingAuthoringApplyProvider.h"
#include "Domains/Rigging/Authoring/UeAgentRiggingAuthoringRegistration.h"
#include "Domains/Rigging/Authoring/UeAgentRiggingAuthoringState.h"
#include "Retargeter/IKRetargeter.h"
#include "Rig/IKRigDefinition.h"
#include "RigVMModel/RigVMGraph.h"
#include "QueryOwners/AnimationRigGraph/UeAgentAnimationRigGraphCandidateQuery.h"
#include "Core/ContentDiscovery/UeAgentDraftCandidateSelector.h"
#include "UObject/Package.h"
#include "Utilities/AuthoringCore/UeAgentDetailsAuthoringService.h"
#include "Utilities/AuthoringCore/UeAgentNativeDocumentDraft.h"
#include "Utilities/AuthoringCore/UeAgentNativeGraphDraftLayout.h"

namespace UeAgentRiggingAuthoring
{
using namespace UE::UAI;
using namespace AssetEdit;
namespace
{
using FObject = TSharedPtr<FJsonObject>;
using FValue = TSharedPtr<FJsonValue>;
bool Fail(FIssue& Issue, const Contract::FDiagnostic& Error)
{
	return NativeDraftError(Issue, Error);
}

// RigVM's capture already provides stable node names and escaped pin aliases.
void ConvertHierarchyScalars(FJsonObject& Document, bool bWrite)
{
	const FObject* Hierarchy = nullptr;
	const FObject* Elements = nullptr;
	if (!Document.TryGetObjectField(TEXT("hierarchy"), Hierarchy) || !(*Hierarchy)->TryGetObjectField(TEXT("elements"), Elements)) return;
	for (const auto& Pair : (*Elements)->Values)
	{
		if (Pair.Value->Type != EJson::Object) continue;
		auto Element = Pair.Value->AsObject();
		for (const auto* Field : {TEXT("value"), TEXT("initial_value")})
		{
			const auto Value = Element->TryGetField(Field);
			if (!Value) continue;
			if (bWrite && (Value->Type == EJson::Boolean || Value->Type == EJson::Number))
			{
				const auto Encoded = MakeShared<FJsonObject>();
				Encoded->SetField(TEXT("literal"), Value);
				Element->SetObjectField(Field, Encoded);
			}
			else if (!bWrite && Value->Type == EJson::Object && Value->AsObject()->Values.Num() == 1)
			{
				if (const auto Literal = Value->AsObject()->TryGetField(TEXT("literal"))) Element->SetField(Field, Literal);
			}
		}
	}
}

bool ProjectGraph(FJsonObject& Graph, FIssue& Issue)
{
	auto Nodes = Graph.GetObjectField(TEXT("nodes"));
	auto Interfaces = MakeShared<FJsonObject>();
	auto NodePins = MakeShared<FJsonObject>();
	Interfaces->SetObjectField(TEXT("nodes"), NodePins);
	for (auto& Pair : Nodes->Values)
	{
		auto Node = Pair.Value->AsObject();
		const FObject* Interface = nullptr;
		if (!Node->TryGetObjectField(TEXT("pin_interface"), Interface)) continue;
		for (const auto& Value : (*Interface)->GetArrayField(TEXT("pins")))
		{
			auto Pin = Value->AsObject();
			Pin->SetField(TEXT("type"), Pin->TryGetField(TEXT("cpp_type")));
		}
		NodePins->SetObjectField(Pair.Key, *Interface);
		Node->RemoveField(TEXT("pin_interface"));
	}
	TArray<FValue> Connections;
	for (const auto& Pair : Graph.GetArrayField(TEXT("links")))
	{
		const auto& Ends = Pair->AsArray();
		if (Ends.Num() != 2) { Issue = {TEXT("invalid_rig_link"), TEXT("A native RigVM link needs two endpoints.")}; return false; }
		auto Row = MakeShared<FJsonObject>();
		Row->SetField(TEXT("from"), Ends[0]);
		Row->SetField(TEXT("to"), Ends[1]);
		Connections.Add(MakeShared<FJsonValueObject>(Row));
	}
	Graph.SetArrayField(TEXT("connections"), Connections);
	Graph.RemoveField(TEXT("links"));
	auto Visible = MakeShared<FJsonObject>(Graph);
	if (!NativeGraph::ProjectPins(Visible, Interfaces, Issue)) return false;
	Graph.Values = MoveTemp(Visible->Values);
	return true;
}

bool ResolveGraphs(FJsonObject& Document, const FJsonObject& Before, const TArray<FDocumentEdit>& Edits, FIssue& Issue)
{
	const FObject* Surface = nullptr;
	if (!Document.TryGetObjectField(TEXT("graphs"), Surface)) return true;
	const FObject* Maps = nullptr;
	if (!(*Surface)->TryGetObjectField(TEXT("graphs"), Maps))
	{ Issue = {TEXT("invalid_rig_graphs"), TEXT("Select a named RigVM graph.")}; return false; }
	auto Captured = Before.GetObjectField(TEXT("graphs"))->GetObjectField(TEXT("graphs"));
	for (auto& Pair : (*Maps)->Values)
	{
		if (Pair.Value->Type != EJson::Object) { Issue = {TEXT("invalid_rig_graph"), TEXT("Each RigVM graph requires named nodes.")}; return false; }
		auto Graph = Pair.Value->AsObject();
		TArray<FDocumentEdit> Local;
		for (const auto& Edit : Edits)
		{
			if (Edit.Key.Num() < 4 || Edit.Key[0] != TEXT("graphs") || Edit.Key[1] != TEXT("graphs") || Edit.Key[2] != UaiJson::Name(Pair.Key)) continue;
			auto Change = Edit;
			Change.Key.RemoveAt(0, 3);
			Local.Add(MoveTemp(Change));
		}
		if (!NativeGraph::ResolvePins(Graph.ToSharedRef(), Local, Issue)) return false;
		TArray<FValue> Links;
		for (const auto& Value : Graph->GetArrayField(TEXT("connections")))
		{
			auto Edge = Value->AsObject();
			Links.Add(MakeShared<FJsonValueArray>(TArray<FValue>{Edge->TryGetField(TEXT("from")), Edge->TryGetField(TEXT("to"))}));
		}
		Graph->SetArrayField(TEXT("links"), MoveTemp(Links));
		Graph->RemoveField(TEXT("connections"));
		const FObject* NativeGraph = nullptr;
		if (!Captured->TryGetObjectField(Pair.Key, NativeGraph)) continue;
		auto Old = (*NativeGraph)->GetObjectField(TEXT("nodes"));
		for (auto& Node : Graph->GetObjectField(TEXT("nodes"))->Values)
		{
			const FObject* Prior = nullptr;
			if (Old->TryGetObjectField(Node.Key, Prior))
				if (auto Interface = (*Prior)->TryGetField(TEXT("pin_interface"))) Node.Value->AsObject()->SetField(TEXT("pin_interface"), Interface);
		}
	}
	return true;
}

class FRigWrite final : public IPreparedWrite
{
public:
	FAssetApplyRequest Request;
	FWriteResult Commit() override
	{
		FAssetApplyResult Actual;
		FWriteResult Result;
		Result.bSaved = ApplyAsset(Request, Actual, FGuid::NewGuid().ToString()) && Actual.IsApplied() && Actual.Asset;
		if (Result.bSaved)
		{
			Result.State = TEXT("saved");
			Result.PackageIdentity = Actual.Asset->GetOutermost()->GetPersistentGuid();
			if (Request.Kind == EAssetKind::ControlRig)
				Result.Readback = UeAgentCompileReadback::AfterBatch(Request.AssetPath);
		}
		else
		{
			Result.State = Actual.bRollbackSucceeded ? TEXT("restored") :
				Actual.Diagnostic.MutationStarted.Get(false) ? TEXT("unknown") : TEXT("not_started");
			Fail(Result.Issue, Actual.Diagnostic);
		}
		return Result;
	}
};

class FRigDraft final : public FNativeDocumentDraft
{
public:
	FRigDraft(const TCHAR* Type, const TCHAR* Label, UClass* Class, EAssetKind InKind)
		: FNativeDocumentDraft(Type, Label, TEXT("rig.hjson"), Class), Kind(InKind) {}
	bool UsesCompleteMap(const TArray<FString>& Key) const override
	{
		return (Kind == EAssetKind::ControlRig && Key.Num() == 3 && Key[0] == TEXT("hierarchy") && Key[1] == TEXT("elements"))
			|| (Kind == EAssetKind::IKRig && Key.Num() == 2 &&
				(Key[0] == TEXT("chains") || Key[0] == TEXT("goals") || Key[0] == TEXT("solvers")));
	}
	TArray<FDocumentCollection> Collections() const override
	{
		if (Kind!=EAssetKind::ControlRig) return {FDocumentCollection::Properties(ShardedEntry())};
		return {
			FDocumentCollection::Properties(ShardedEntry()),
			{ShardedEntry(),{TEXT("graphs"),TEXT("graphs")},TEXT("graph"),false,TEXT("name")},
			{ShardedEntry(),{TEXT("graphs"),TEXT("graphs"),TEXT("*"),TEXT("nodes")},TEXT("node"),true,TEXT("name")}
		};
	}
private:
	EAssetKind Kind;
	UeAgentDetailsAuthoringService::FCapturePolicy PropertyPolicy() const
	{
		UeAgentDetailsAuthoringService::FCapturePolicy Policy;
		Policy.ExcludedProperties = GetDomainOwnedRootProperties(Kind);
		return Policy;
	}
	bool Read(UObject& Object, const FTarget& Target, FObject& Document, FIssue& Issue) const override
	{
		Contract::FDiagnostic Error;
		if (!RegisterAuthoring(Error) || !BuildDocument(Kind, Object, Document, Error, Target.Package)) return Fail(Issue, Error);
		if (Kind == EAssetKind::ControlRig)
		{
			ConvertHierarchyScalars(*Document, false);
			for (auto& Graph : Document->GetObjectField(TEXT("graphs"))->GetObjectField(TEXT("graphs"))->Values)
				if (!ProjectGraph(*Graph.Value->AsObject(), Issue)) return false;
		}
		return CaptureRootProperties(Object, *Document, PropertyPolicy(), Issue);
	}
bool Query(const FTarget& Target, const FJsonObject& Request, const TArray<FString>& Key,
	const FJsonObject* Draft, FObject& Out, FIssue& Issue) const override
{
	if (Kind != EAssetKind::ControlRig || Request.GetStringField(TEXT("want")) != TEXT("addable") || Key.Num()!=4 ||
		Key[0]!=TEXT("graphs") || Key[1]!=TEXT("graphs") || Key[3]!=TEXT("nodes"))
		return QueryWithRootProperties(Target, Request, Key, Draft, Out, Issue, PropertyPolicy());
	TSharedPtr<IDraftDeclaration> Declaration;
	auto* Rig=Native(Target,Declaration,Issue);
	if (!Rig) return false;
	Out=MakeShared<FJsonObject>();
	TArray<FValue> Rows;
	auto* Model=UeAgentRigAccess::DefaultModel(Rig);
		if (!Model || Model->GetNodePath()!=Key[2])
	{
		Out->SetStringField(TEXT("pending"),TEXT("The native RigVM creation menu requires the default model."));
		Out->SetArrayField(TEXT("items"),Rows);
		return true;
	}
	using namespace QueryOwners::AnimationRigGraph;
	FAnimationRigGraphCandidateQueryResult Menu;
	Contract::FDiagnostic Error;
	FString Search;
	Request.TryGetStringField(TEXT("text"),Search);
	if (!TryQueryAnimationRigGraphCandidates(*Rig,Request.HasField(TEXT("select")) ? FString() : Search,Menu,Error)) return Fail(Issue,Error);
	TArray<ContentDiscovery::FNameSelectionEntry> Choices;
	TMap<FString,int32> Counts;
	for (const auto& Candidate : Menu.Candidates)
	{
		Choices.Add({Candidate.Name, Candidate.Id, Candidate.SelectionFields});
		++Counts.FindOrAdd(Candidate.Name.ToLower());
	}
	constexpr auto Comparison = ContentDiscovery::ENameComparison::IgnoreCase;
	const auto Filter = ContentDiscovery::ResolveDraftCandidateFilter(Request, Choices, Comparison);
	if (Filter.Miss) { Out = Filter.Miss; return true; }
	bool bTemplate=false;
	Request.TryGetBoolField(TEXT("template"),bTemplate);
	const auto Indices = FAssetSearchText(Search).Representatives(Choices.Num(),
		[&](int32 I) -> const FString& { return Choices[I].Identity; },
		[&](int32 I) -> const FString& { return Choices[I].Name; },
		[&](int32 I) { return Filter.Index == INDEX_NONE || Filter.Index == I; });
	for (int32 I : Indices)
	{
		const auto& Candidate = Menu.Candidates[I];
		auto Row=MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("name"),Candidate.Name);
		FObject Choice;
		if (!Candidate.bSupported) Row->SetStringField(TEXT("pending"),Candidate.SupportReason);
		else if (Counts.FindRef(Candidate.Name.ToLower())>1)
		{
			Contract::FDiagnostic SelectionError;
			if (!ContentDiscovery::DraftCandidateSelector(Choices,I,Choice,SelectionError,Comparison))
				Row->SetStringField(TEXT("pending"), SelectionError.Code);
			else if (!bTemplate && Choice->HasField(TEXT("select")))
				Row->SetField(TEXT("select"), Choice->TryGetField(TEXT("select")));
		}
		else Choice=MakeShared<FJsonObject>(*Row);
		if (bTemplate && Choice)
		{
			auto Node=MakeShared<FJsonObject>(); Node->SetObjectField(TEXT("candidate"),Choice);
			const FJsonObject* Existing=Draft;
			for (const FString& Part : Key)
			{
				const FObject* Next=nullptr;
				Existing=Existing && Existing->TryGetObjectField(Part,Next) ? Next->Get() : nullptr;
			}
			const FString Name=AvailableKey(Candidate.Name,{},[&](const FString& Id){return Existing && Existing->HasField(Id);});
			const FObject* At=nullptr;
			Request.TryGetObjectField(TEXT("at"),At);
			SetCandidateEntry(*Row,At ? *At : nullptr,Name,Node);
		}
		Rows.Add(MakeShared<FJsonValueObject>(Row));
	}
	Out->SetArrayField(TEXT("items"),Rows);
	return true;
}
	bool Plan(UObject& Object, const FTarget& Target, const TSharedRef<FJsonObject>& Edited, const TArray<FDocumentEdit>& Edits,
		TUniquePtr<IPreparedWrite>& Out, FIssue& Issue) const override
	{
		auto Prepared = MakeUnique<FRigWrite>();
		auto& Request = Prepared->Request;
		Request.AssetPath = Target.Package;
		Request.Kind = Kind;
		Request.Operation = Target.Create ? UeAgentApplyInputContract::EOperation::Create : UeAgentApplyInputContract::EOperation::Update;
		Request.bSave = Request.bCompactValues = true;
		if (!CollectRootPropertyEdits(Object, Edited, Edits, PropertyPolicy(), Request.Properties, Issue)) return false;
		FObject Native;
		Contract::FDiagnostic Error;
		if (!BuildDocument(Kind, Object, Native, Error, Target.Package)) return Fail(Issue, Error);
		Request.Document = MakeShared<FJsonObject>(*Native);
		if (Kind == EAssetKind::ControlRig) ConvertHierarchyScalars(*Edited, true);
		bool bGraphChanged = false;
		for (const auto& Edit : Edits)
		{
			if (Edit.Key[0] == TEXT("properties")) continue;
			if (auto Value = Edited->TryGetField(Edit.Key[0])) Request.Document->SetField(Edit.Key[0], Value);
			bGraphChanged |= Edit.Key[0] == TEXT("graphs");
		}
		if (Kind == EAssetKind::ControlRig && bGraphChanged && !ResolveGraphs(*Request.Document, *Native, Edits, Issue)) return false;
		Request.CapturedDocument = Native;
		FWorkspaceInspectResult Checked;
		if (!InspectAssetDraft(Request, Checked)) return Fail(Issue, Checked.Diagnostic);
		Request.FinalReadback = [](auto&) { return true; };
		Out = MoveTemp(Prepared);
		return true;
	}
};
}
void RegisterRigDrafts()
{
	RegisterProvider(MakeShared<FRigDraft>(TEXT("control_rig"), TEXT("Control Rig"), UControlRigBlueprint::StaticClass(), EAssetKind::ControlRig));
	#if !UE_VERSION_OLDER_THAN(5, 9, 0)
	RegisterProvider(MakeShared<FRigDraft>(TEXT("control_rig_runtime"), TEXT("Control Rig"), UControlRigRuntimeAsset::StaticClass(), EAssetKind::ControlRig));
#endif
	RegisterProvider(MakeShared<FRigDraft>(TEXT("ik_rig"), TEXT("IK Rig"), UIKRigDefinition::StaticClass(), EAssetKind::IKRig));
	RegisterProvider(MakeShared<FRigDraft>(TEXT("ik_retargeter"), TEXT("IK Retargeter"), UIKRetargeter::StaticClass(), EAssetKind::IKRetargeter));
}
}
