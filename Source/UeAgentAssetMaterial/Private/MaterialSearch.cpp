#include "MaterialDraft.h"
#include "Core/ContentDiscovery/PaletteSearch/UeAgentPaletteSearchTypes.h"
#include "Materials/MaterialExpression.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringNativeDefaults.h"
#include "Utilities/AuthoringCore/UeAgentDraftFieldRule.h"
#include "UObject/UnrealType.h"

namespace UE::UAI::MaterialDraft
{
namespace
{
FObject Location(const FString& Root,const FString& File,const TArray<FString>& Key)
{
	auto Result=MakeShared<FJsonObject>();Result->SetStringField(TEXT("root"),Root);Result->SetStringField(TEXT("file"),File);
	TArray<FValue> Keys;for (const auto& Part:Key) Keys.Add(MakeShared<FJsonValueString>(Part));
	if (!Keys.IsEmpty()) Result->SetArrayField(TEXT("key"),MoveTemp(Keys));return Result;
}
FValue Resolve(const FObject& Doc,const TArray<FString>& Parts)
{
	FValue Value=MakeShared<FJsonValueObject>(Doc);
	for (const FString& Part:Parts)
	{if (!Value || Value->Type!=EJson::Object) return nullptr;Value=Value->AsObject()->TryGetField(Part);}
	return Value;
}
}
bool QueryMaterial(const FString& Kind,const FTarget& Target,const FJsonObject& Request,const TArray<FString>& Keys,const FJsonObject* Draft,FObject& Out,FIssue& Issue)
{
	const FObject* At=nullptr;
	FString Root=Target.Package,File=Entry;
	if (Request.TryGetObjectField(TEXT("at"),At)){(*At)->TryGetStringField(TEXT("root"),Root);(*At)->TryGetStringField(TEXT("file"),File);}
	else Request.TryGetStringField(TEXT("at"),Root);
	const auto Text=Field(Request,TEXT("text"));
	FString Want=TEXT("existing");Request.TryGetStringField(TEXT("want"),Want);
	Out=MakeShared<FJsonObject>();TArray<FValue> Items;
	UeAgentAuthoringNativeDefaults::FScratchScope Scratch;FGraph GraphState;
	UObject* Owner=nullptr;
	auto Open=[&](){if (!Owner) Owner=Native(Target,Kind,Scratch,Issue);return Owner!=nullptr;};
	if (Want==TEXT("addable"))
	{
		if (File!=Graph) return Fail(Issue,TEXT("graph_required"),TEXT("Open the material graph or select a graph pin."));
		if (!Open()) return false;
		UeAgentPaletteSearch::FSearchParams Params;Params.CatalogType=TEXT("material_node");Params.AssetPath=Owner->GetPathName();Params.SearchText=Text;
		if (Keys.Num()>=4 && Keys[0]==TEXT("nodes"))
		{
			if (!GraphState.Capture(*Owner,Target,false,Issue)) return false;
			auto* E=GraphState.Expressions.FindRef(Keys[1]);
			if (E) Params.NodeGuid=E->MaterialExpressionGuid.ToString();
			Params.PinName=Keys[3];
		}
		UeAgentPaletteSearch::FSearchResult Results;Contract::FDiagnostic Error;
		if (!UeAgentPaletteSearch::ExecuteSearch(Params,Results,Error)) return Fail(Issue,Error.Code,Error.PublicMessage);
		bool Template=false;Request.TryGetBoolField(TEXT("template"),Template);
		const FObject* Select=nullptr;Request.TryGetObjectField(TEXT("select"),Select);
		TMap<FString,FString> Fields;
		if (Select) for (const auto& P:(*Select)->Values){if (P.Value->Type!=EJson::String) return Fail(Issue,TEXT("invalid_selection"),TEXT("Use the returned selection fields."));Fields.Add(P.Key,P.Value->AsString());}
		TArray<FString> Names;
		for (const auto& Candidate:Results.MatchingCandidates) Names.AddUnique(Candidate.Name);
		if ((Template || Select) && Names.Contains(Text)) Names={Text};
		for (const auto& Name:Names)
		{
			auto Row=MakeShared<FJsonObject>();
			if (Names.Num()!=1 || (!Template && !Select)) Row->SetStringField(TEXT("name"),Name);
			else
			{
				UeAgentPaletteSearch::FCandidate Resolved;
				if (!UeAgentPaletteSearch::TryResolveMaterialActionCandidate(Params,Name,Fields,FString(),Resolved,Error))
				{
					if (!Error.CandidateChoices) return Fail(Issue,Error.Code,Error.PublicMessage);
					Row->SetStringField(TEXT("name"),Name);Row->SetField(TEXT("choose"),Error.CandidateChoices);
				}
				else
				{
					auto C=MakeShared<FJsonObject>(),Node=MakeShared<FJsonObject>(),Record=MakeShared<FJsonObject>();
					C->SetStringField(TEXT("name"),Name);if (Select) C->SetObjectField(TEXT("select"),*Select);
					Node->SetObjectField(TEXT("candidate"),C);
					FString Alias=Name;Alias.RemoveSpacesInline();const FString Base=Alias;
					const FObject* Existing=nullptr;
					if (Draft && Draft->TryGetObjectField(TEXT("nodes"),Existing)) for (int32 N=2;(*Existing)->HasField(Alias);++N) Alias=Base+TEXT("#")+FString::FromInt(N);
					Record->SetObjectField(Alias,Node);Row->SetObjectField(TEXT("entry"),Record);
					Row->SetObjectField(TEXT("into"),Location(Root,File,{TEXT("nodes")}));
				}
			}
			Items.Add(MakeShared<FJsonValueObject>(Row));
		}
		Out->SetArrayField(TEXT("items"),Items);return true;
	}
	FObject Doc;
	if (Draft) Doc=MakeShared<FJsonObject>(*Draft);
	else
	{
		if (!Open()) return false;
		if (File==Graph){if (!GraphState.Capture(*Owner,Target,true,Issue)) return false;Doc=GraphState.Doc;}
		else if (File==Entry){if (!CaptureEntry(*Owner,Doc,Issue)) return false;}
		else return Fail(Issue,TEXT("file_not_found"),TEXT("Choose a file in this material draft."));
	}
	auto Scope=Keys;
	if (Scope.IsEmpty() && File==Graph && Want==TEXT("existing")) Scope.Add(TEXT("nodes"));
	auto Current=Resolve(Doc,Scope);
	if (!Current) return Fail(Issue,TEXT("location_not_found"),TEXT("The selected material location is unavailable."));
	if (Want==TEXT("rules"))
	{
		if (File==Entry && Scope.Num()>=2 && Scope[0]==TEXT("parameters"))
		{
			auto Parameter=Resolve(Doc,{TEXT("parameters"),Scope[1]});
			if (Parameter && Parameter->Type==EJson::Object)
			{
				auto Rule=MakeShared<FJsonObject>(*Parameter->AsObject());
				const bool CanEdit=Scope.Num()==2 || Scope[2]==TEXT("authored_override") || Scope[2]==TEXT("value");
				Rule->SetBoolField(TEXT("editable"),CanEdit);
				Out->SetObjectField(TEXT("rule"),Rule);
				return true;
			}
		}
		const int32 Index=Scope.Find(TEXT("properties"));
		if (Index>=0 && Scope.IsValidIndex(Index+2) && Open())
		{
			UObject* PropertyOwner=Owner;
			if (File==Graph && Scope.Num()>1)
			{
				if (GraphState.Expressions.IsEmpty() && !GraphState.Capture(*Owner,Target,false,Issue)) return false;
				PropertyOwner=GraphState.Expressions.FindRef(Scope[1]);
			}
			if (PropertyOwner) if (auto* P=FindFProperty<FProperty>(PropertyOwner->GetClass(),*Scope[Index+2]))
			{
				Scope.SetNum(Index+3);auto Row=Resolve(Doc,Scope);bool Editable=true;
				if (Row && Row->Type==EJson::Object){Row->AsObject()->TryGetBoolField(TEXT("editable"),Editable);Out->SetObjectField(TEXT("rule"),ReflectedFieldRule(*P,*Row->AsObject(),Editable));return true;}
			}
		}
		if (Scope.Num()>=4 && Scope[2]==TEXT("inputs"))
		{auto Rule=MakeShared<FJsonObject>();Rule->SetStringField(TEXT("type"),TEXT("expression output"));Rule->SetStringField(TEXT("write"),TEXT("Set from to {node, pin}, or null to disconnect."));Out->SetObjectField(TEXT("rule"),Rule);return true;}
		return Fail(Issue,TEXT("field_required"),TEXT("Choose a declared property or graph input pin."));
	}
	if (Want==TEXT("relations"))
	{
		if (File==Graph && Keys.Num()>=2)
		{
			for (const auto& N:Doc->GetObjectField(TEXT("nodes"))->Values)
			{
				const FObject* Inputs=nullptr;if (!N.Value->AsObject()->TryGetObjectField(TEXT("inputs"),Inputs)) continue;
				for (const auto& P:(*Inputs)->Values)
				{
					const FObject* End=nullptr;if (P.Value->Type!=EJson::Object || !P.Value->AsObject()->TryGetObjectField(TEXT("from"),End)) continue;
					const auto Source=Field(**End,TEXT("node"));const bool Input=N.Key==Keys[1];if (!Input && Source!=Keys[1]) continue;
					auto Row=MakeShared<FJsonObject>();Row->SetStringField(TEXT("via"),Input ? TEXT("input_from") : TEXT("output_to"));Row->SetStringField(TEXT("pin"),Input ? P.Key : Field(**End,TEXT("pin")));
					Row->SetObjectField(TEXT("at"),Location(Root,File,{TEXT("nodes"),Input ? Source : N.Key}));Items.Add(MakeShared<FJsonValueObject>(Row));
				}
			}
		}
	}
	else if (Current->Type==EJson::Object)
	{
		TArray<FString> Names;Current->AsObject()->Values.GetKeys(Names);Names.Sort();
		for (const auto& Name:Names) if (Name.Contains(Text))
		{
			auto K=Scope;K.Add(Name);auto Row=MakeShared<FJsonObject>();Row->SetObjectField(TEXT("at"),Location(Root,File,K));
			Row->SetStringField(TEXT("_kind"),Scope.Num()==1 && Scope[0]==TEXT("nodes") ? TEXT("node") : TEXT("field"));Items.Add(MakeShared<FJsonValueObject>(Row));
		}
	}
	else {auto Row=MakeShared<FJsonObject>();Row->SetObjectField(TEXT("at"),Location(Root,File,Scope));Items.Add(MakeShared<FJsonValueObject>(Row));}
	Out->SetArrayField(TEXT("items"),Items);return true;
}
}
