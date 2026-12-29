#include "MaterialDraft.h"
#include "UeAgentAssetSearchText.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "UeAgentDocumentProvider.h"
#include "UeAgentEditDiscovery.h"
#include "UeAgentJsonFields.h"
#include "Core/ContentDiscovery/PaletteSearch/UeAgentPaletteSearchTypes.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionCustom.h"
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
}
bool QueryMaterial(const FString& Kind,const FTarget& Target,const FJsonObject& Request,const TArray<FString>& Keys,const FJsonObject* Draft,FObject& Out,FIssue& Issue)
{
	const FObject* At=nullptr;
	FString Root=Target.Package,File=Entry;
	if (Request.TryGetObjectField(TEXT("at"),At)){(*At)->TryGetStringField(TEXT("root"),Root);(*At)->TryGetStringField(TEXT("file"),File);}
	else Request.TryGetStringField(TEXT("at"),Root);
	const auto Text=Field(Request,TEXT("text"));
	const UE::UAI::FAssetSearchText SearchText(Text);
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
		Params.bSuggestOnMiss=!Request.HasField(TEXT("select"));
		if (Keys.Num()>=4 && Keys[0]==TEXT("nodes"))
		{
			if (!GraphState.Capture(*Owner,Target,false,Issue)) return false;
			auto* E=GraphState.Expressions.FindRef(Keys[1]);
			if (E) Params.NodeGuid=E->MaterialExpressionGuid.ToString();
			Params.PinName=Keys[3];
		}
		UeAgentPaletteSearch::FSearchResult Results;Contract::FDiagnostic Error;
		if (!UeAgentPaletteSearch::ExecuteSearch(Params,Results,Error)) return AssetEdit::NativeDraftError(Issue, Error);
		bool Template=false;Request.TryGetBoolField(TEXT("template"),Template);
		const FObject* Select=nullptr;Request.TryGetObjectField(TEXT("select"),Select);
		TMap<FString,FString> Fields;
		if (Select) for (const auto& P:(*Select)->Values){if (P.Value->Type!=EJson::String) return Fail(Issue,TEXT("invalid_selection"),TEXT("Use the returned selection fields."));Fields.Add(UaiJson::Name(P.Key),P.Value->AsString());}
		TArray<FString> Names;
		for (const auto& Candidate:Results.MatchingCandidates) Names.AddUnique(Candidate.Name);
		auto KeyBase=[](FString Name){Name.RemoveSpacesInline();return Name;};
		if (Select && Names.Contains(Text)) Names={Text};
		else if (Template && !Select && Results.TotalMatching==Results.MatchingCandidates.Num())
			SearchText.PreferFullNames(Names);
		for (const auto& Name:Names)
		{
			auto Row=MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("_kind"), TEXT("node"));
			if (Names.Num()!=1 || (!Template && !Select)) Row->SetStringField(TEXT("name"),Name);
			else
			{
				UeAgentPaletteSearch::FCandidate Resolved;
				if (!UeAgentPaletteSearch::TryResolveMaterialActionCandidate(Params,Name,Fields,FString(),Resolved,Error))
				{
					if (!Error.CandidateChoices) return AssetEdit::NativeDraftError(Issue, Error);
					Row->SetStringField(TEXT("name"),Name);Row->SetField(TEXT("choose"),Error.CandidateChoices);
				}
				else
				{
					auto C=MakeShared<FJsonObject>(),Node=MakeShared<FJsonObject>();
					C->SetStringField(TEXT("name"),Name);if (Select) C->SetObjectField(TEXT("select"),*Select);
					Node->SetObjectField(TEXT("candidate"),C);
					FString Title = Name;
					SearchText.PreferTitle(Title,Resolved.DisplayName);
					if (Title != Name) Row->SetStringField(TEXT("matched_name"),Title);
					const FString Base=KeyBase(Name);
					const FObject* Existing=nullptr;
					if (Draft) Draft->TryGetObjectField(TEXT("nodes"),Existing);
					const FString Alias=AssetEdit::AvailableKey(Base,TEXT("#"),[&](const FString& Id){return Existing && (*Existing)->HasField(Id);});
					AssetEdit::SetCandidateEntry(*Row,Location(Root,File,{TEXT("nodes")}),Alias,Node);
					// Only an explicitly resolved, loaded expression gets initial pins.
					// Broad menu searches and function assets must not load dependencies.
					// Keep the hints outside entry so adding a node writes no default wires.
					if (Resolved.Kind==TEXT("material_expression"))
					{
						UClass* Type=FindObject<UClass>(nullptr,*Resolved.FullName);
						if (Type && Type->IsChildOf<UMaterialExpression>() &&
							!Type->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists))
						{
							UMaterialExpression* Instance=nullptr;
							FIssue Preview;
							if (CreateNodePrototype(*Owner,Type,Scratch,Instance,Preview))
							{
								// A new Custom expression contains an unnamed UI placeholder.
								// Declare an empty input list so the draft, preview and applied
								// expression all start with the same usable ports.
								if (auto* Custom=Cast<UMaterialExpressionCustom>(Instance);
									Custom && Custom->Inputs.Num()==1 && Custom->Inputs[0].InputName.IsNone())
								{
									Node->SetArrayField(TEXT("custom_inputs"),TArray<FValue>{});
									Custom->Inputs.Reset();
								}
								CapturePins(*Instance,Alias,*Row);
							}
							else
								Row->SetStringField(TEXT("pin_preview_error"),Preview.Code);
						}
					}
				}
			}
			Items.Add(MakeShared<FJsonValueObject>(Row));
		}
		Out->SetArrayField(TEXT("items"),Items);
		if (!Select && Items.IsEmpty()) AssetEdit::SuggestCandidateNames(*Out,Results.SuggestedNames);
		return true;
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
	if (File==Graph && Want==TEXT("rules") && AssetEdit::TryDescribeNodeLayout(Doc,Scope,*Out,true)) return true;
	UMaterialExpression* Prototype=nullptr;
	if (File==Graph && Want==TEXT("rules") && Scope.Num()>=2 && Scope[0]==TEXT("nodes") &&
		(Scope.Num()==2 || Scope[2]==TEXT("properties") || Scope[2]==TEXT("inputs") ||
		 Scope[2]==TEXT("outputs") || Scope[2]==TEXT("custom_inputs")))
	{
		auto Row=AssetEdit::ReadDraftValue(Doc,{Scope[0],Scope[1]});
		const bool bInterface=Scope.Num()>=3 && (Scope[2]==TEXT("inputs") || Scope[2]==TEXT("outputs"));
		const bool bCustomNames=Scope.Num()==3 && Scope[2]==TEXT("custom_inputs");
		const TCHAR* CustomWrite=TEXT("Set custom_inputs to an array of unique non-empty names. Use the same names in Code and inputs.<name>.from.");
		auto DescribeNames=[&](const FJsonObject& Node)
		{
			auto Rule=MakeShared<FJsonObject>();
			Rule->SetBoolField(TEXT("editable"),true);
			Rule->SetStringField(TEXT("type"),TEXT("array"));
			Rule->SetStringField(TEXT("write"),CustomWrite);
			if (auto Names=Node.TryGetField(TEXT("custom_inputs"))) Rule->SetField(TEXT("value"),Names);
			else Rule->SetArrayField(TEXT("value"),TArray<FValue>{});
			Out->SetObjectField(TEXT("rule"),Rule);
			return true;
		};
		if (Row && Row->Type==EJson::Object)
		{
			const FObject Authored=Row->AsObject();
			const bool bNew=Authored->HasField(TEXT("candidate"));
			const bool bPins=bInterface || Scope.Num()==2;
			auto Node=bNew ? MakeShared<FJsonObject>() : MakeShared<FJsonObject>(*Authored);
			Issue.File=File;Issue.Key={Scope[0],Scope[1]};
			if (bNew)
			{
				if (!Open()) return false;
				FObject Defaults,Identity;
				if (!NodeDefaults(*Owner,Authored,Scratch,Prototype,Defaults,Identity,Issue)) return false;
				Node->SetObjectField(TEXT("properties"),Defaults);
			}

			// Never rebuild a live graph while answering a draft query. Both new
			// and existing dynamic interfaces use the authored values on scratch.
			const bool bCustom=bNew ? Prototype->IsA<UMaterialExpressionCustom>() :
				Field(*Authored,TEXT("class"))==UMaterialExpressionCustom::StaticClass()->GetPathName();
			if (bCustom && bCustomNames) return DescribeNames(*Authored);
			if (bCustom && bPins)
			{
				Contract::FDiagnostic Error;
				if (!Prototype)
				{
					Prototype=Cast<UMaterialExpressionCustom>(Scratch.CreateObject(
						UMaterialExpressionCustom::StaticClass(),nullptr,nullptr,Error));
					if (!Prototype) return AssetEdit::NativeDraftError(Issue,Error);
				}
				auto* Custom=CastChecked<UMaterialExpressionCustom>(Prototype);
				TArray<FName> Names;
				if (!UeAgentMaterialAuthoring::ReadCustomInputNames(*Authored,Scope[1],Names,Error))
				{
					Issue.Key.Add(TEXT("custom_inputs"));
					return AssetEdit::NativeDraftError(Issue,Error);
				}
				Custom->Inputs.Reset();
				for (const FName Name:Names) Custom->Inputs.AddDefaulted_GetRef().InputName=Name;
				const TArray<FString> OutputPath={TEXT("properties"),UMaterialExpressionCustom::StaticClass()->GetName(),
					GET_MEMBER_NAME_CHECKED(UMaterialExpressionCustom,AdditionalOutputs).ToString(),TEXT("value")};
				if (auto Outputs=AssetEdit::ReadDraftValue(Authored,OutputPath))
				{
					FDocumentEdit Edit;
					Edit.File=File;Edit.Key=OutputPath;Edit.Desired=Outputs;
					TArray<FValue> Changes;
					Issue.Key.Append(OutputPath);
					if (!ProjectField(*Custom,Edit,0,Changes,Issue)) return false;
					if (!UeAgentMaterialAuthoring::PreviewPinProperties(*Custom,Changes,Error))
						return AssetEdit::NativeDraftError(Issue,Error);
					Issue.Key.SetNum(2);
				}
			}
			if (Prototype && bPins) CapturePins(*Prototype,Scope[1],*Node);
			if (Scope.Num()==2 || (bNew && Scope.Num()==3 && Scope[2]==TEXT("properties")))
			{
				auto Rule=MakeShared<FJsonObject>();
				Rule->SetStringField(TEXT("write"),Scope[1]==TEXT("Material") ? TEXT("Connect inputs.<pin>.from to {node, pin}.") :
					TEXT("Keep identity. Set properties.<group>.<field>.value and inputs.<pin>.from: {node, pin}. Outputs are read-only."));
				if (bCustom) Rule->SetStringField(TEXT("custom_inputs"),CustomWrite);
				for (const TCHAR* Section:{TEXT("inputs"),TEXT("outputs"),TEXT("properties")})
					if (auto Value=Node->TryGetField(Section)) Rule->SetField(Section,Value);
				Out->SetObjectField(TEXT("rule"),Rule);
				return true;
			}
			if (Prototype)
			{
				auto Group=MakeShared<FJsonObject>();
				Group->SetObjectField(Scope[1],Node);
				Doc=MakeShared<FJsonObject>();
				Doc->SetObjectField(TEXT("nodes"),Group);
			}
		}
		if (bInterface && Scope.Num()==3)
		{
			if (auto Pins=AssetEdit::ReadDraftValue(Doc,Scope))
			{
				auto Rule=MakeShared<FJsonObject>();
				const bool bInput=Scope[2]==TEXT("inputs");
				Rule->SetBoolField(TEXT("editable"),bInput);
				Rule->SetField(Scope[2],Pins);
				Rule->SetStringField(TEXT("write"),bInput ? TEXT("Set inputs.<pin>.from to {node, pin} or null.") : TEXT("Read-only. Connect on the destination input."));
				Out->SetObjectField(TEXT("rule"),Rule);
				return true;
			}
		}
		// The connection field is optional even on a declared, connectable pin.
		if (Scope.Num()==5 && Scope[2]==TEXT("inputs") && Scope[4]==TEXT("from")) Scope.Pop();
	}
	auto Current=AssetEdit::ReadDraftValue(Doc,Scope);
	if (!Current) return Fail(Issue,TEXT("location_not_found"),TEXT("The selected material location is unavailable."));
	if (Want==TEXT("rules"))
	{
		if (File==Entry && Scope.Num()>=2 && Scope[0]==TEXT("parameters"))
		{
			auto Parameter=AssetEdit::ReadDraftValue(Doc,{TEXT("parameters"),Scope[1]});
			if (Parameter && Parameter->Type==EJson::Object)
			{
				auto Rule=MakeShared<FJsonObject>(*Parameter->AsObject());
				const bool CanEdit=Scope.Num()==2 || Scope[2]==TEXT("authored_override") || Scope[2]==TEXT("value");
				Rule->SetBoolField(TEXT("editable"),CanEdit);
				Out->SetObjectField(TEXT("rule"),Rule);
				return true;
			}
		}
		if (AssetEdit::TryDescribePropertyDirectory(Doc,Scope,Request,*Out)) return true;
		const int32 Index=Scope.Find(TEXT("properties"));
		if (Index>=0 && Scope.IsValidIndex(Index+2) && Open())
		{
			UObject* PropertyOwner=Owner;
			if (Prototype) PropertyOwner=Prototype;
			else if (File==Graph && Scope.Num()>1)
			{
				if (GraphState.Expressions.IsEmpty() && !GraphState.Capture(*Owner,Target,false,Issue)) return false;
				PropertyOwner=GraphState.Expressions.FindRef(Scope[1]);
			}
			if (PropertyOwner) if (auto* P=FindFProperty<FProperty>(PropertyOwner->GetClass(),*Scope[Index+2]))
			{
				Scope.SetNum(Index+3);auto Row=AssetEdit::ReadDraftValue(Doc,Scope);bool Editable=true;
				if (Row && Row->Type==EJson::Object)
				{
					Row->AsObject()->TryGetBoolField(TEXT("editable"),Editable);
					auto OwnerKey=Scope;
					OwnerKey.SetNum(Index+1);
					auto Groups=AssetEdit::ReadDraftValue(Doc,OwnerKey);
					Out->SetObjectField(TEXT("rule"),ReflectedFieldRule(*P,*Row->AsObject(),Editable,
						{PropertyOwner->GetClass(),Groups && Groups->Type==EJson::Object ? Groups->AsObject().Get() : nullptr,PropertyOwner,&Request,&Keys,Draft!=nullptr,Index}));
					return true;
				}
			}
		}
		if (Scope.Num()>=4 && Scope[2]==TEXT("inputs"))
		{auto Rule=MakeShared<FJsonObject>();Rule->SetStringField(TEXT("type"),TEXT("expression output"));Rule->SetStringField(TEXT("write"),TEXT("Set from to one {node, pin} or [{node, pin}], or null to disconnect."));Out->SetObjectField(TEXT("rule"),Rule);return true;}
		if (File==Graph && Scope.Num()==4 && Scope[0]==TEXT("nodes") && Scope[2]==TEXT("outputs") && Current->Type==EJson::String)
		{
			auto Rule=MakeShared<FJsonObject>();
			Rule->SetStringField(TEXT("name"),Current->AsString());
			Rule->SetStringField(TEXT("direction"),TEXT("output"));
			Rule->SetStringField(TEXT("write"),TEXT("Read-only. Connect on the destination input."));
			Out->SetObjectField(TEXT("rule"),Rule);
			return true;
		}
		return Fail(Issue,TEXT("field_required"),TEXT("Choose a declared property or graph input pin."));
	}
	if (Want==TEXT("relations"))
	{
		if (File==Graph && Keys.Num()>=2)
		{
			for (const auto& N:Doc->GetObjectField(TEXT("nodes"))->Values)
			{
				const FString& NFieldName = UaiJson::Name(N.Key);
				const FObject* Inputs=nullptr;if (!N.Value->AsObject()->TryGetObjectField(TEXT("inputs"),Inputs)) continue;
				for (const auto& P:(*Inputs)->Values)
				{
					if (P.Value->Type!=EJson::Object) continue;
					auto End=SourceEndpoint(P.Value->AsObject()->TryGetField(TEXT("from")));
					if (!End) continue;
					const auto Source=Field(*End,TEXT("node"));const bool Input=NFieldName==Keys[1];if (!Input && Source!=Keys[1]) continue;
					auto Row=MakeShared<FJsonObject>();Row->SetStringField(TEXT("via"),Input ? TEXT("input_from") : TEXT("output_to"));Row->SetStringField(TEXT("pin"),Input ? UaiJson::Name(P.Key) : Field(*End,TEXT("pin")));
					Row->SetObjectField(TEXT("at"),Location(Root,File,{TEXT("nodes"),Input ? Source : NFieldName}));Items.Add(MakeShared<FJsonValueObject>(Row));
				}
			}
		}
	}
	else if (Current->Type==EJson::Object)
	{
		const bool bParameters = Field(Request,TEXT("_kind_filter")).Equals(TEXT("parameter"),ESearchCase::IgnoreCase);
		if (File==Entry && Want==TEXT("existing") && (Scope.IsEmpty() || (bParameters && Scope==TArray<FString>{TEXT("parameters")})) &&
			(!Text.IsEmpty() || bParameters))
			AssetEdit::AppendParameterMatches(*Doc,Root,File,Text,Items);
		TArray<FString> Names;UaiJson::GetKeys(Current->AsObject()->Values, Names);Names.Sort();
		for (const auto& Name:Names) if (SearchText.Matches(Name))
		{
			auto K=Scope;K.Add(Name);auto Row=MakeShared<FJsonObject>();Row->SetObjectField(TEXT("at"),Location(Root,File,K));
			Row->SetStringField(TEXT("_kind"),Scope.Num()==1 && Scope[0]==TEXT("nodes") ? TEXT("node") : TEXT("field"));Items.Add(MakeShared<FJsonValueObject>(Row));
		}
	}
	else
	{
		auto Row=MakeShared<FJsonObject>();
		auto Address=Location(Root,File,Scope);
		if (At && (*At)->HasField(TEXT("key"))) Address->SetField(TEXT("key"),(*At)->TryGetField(TEXT("key")));
		Row->SetObjectField(TEXT("at"),Address);
		Items.Add(MakeShared<FJsonValueObject>(Row));
	}
	Out->SetArrayField(TEXT("items"),Items);return true;
}
}
