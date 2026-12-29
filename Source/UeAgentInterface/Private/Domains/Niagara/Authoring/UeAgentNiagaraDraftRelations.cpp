#include "Domains/Niagara/Authoring/UeAgentNiagaraDraftRelations.h"
#include "UeAgentAssetSearchText.h"
#include "UeAgentJsonFields.h"
#include "Domains/Niagara/Authoring/UeAgentNiagaraStageModuleAuthoring.h"
#include "NiagaraNodeFunctionCall.h"

namespace UeAgentNiagaraAuthoring
{
namespace
{
using FObject=TSharedPtr<FJsonObject>;
using FItems=TArray<TSharedPtr<FJsonValue>>;
using FKeys=TArray<FString>;

FString String(const FJsonObject& Doc,const TCHAR* Field)
{
	FString Value;
	Doc.TryGetStringField(Field,Value);
	return Value;
}
const FJsonObject* Child(const FJsonObject& Doc,const FString& Field)
{
	const FObject* Object=nullptr;
	return Doc.TryGetObjectField(Field,Object) ? Object->Get() : nullptr;
}
void InputUses(const FJsonObject& Inputs,TSet<FString>& Reads,TSet<FString>& Unknown)
{
	for (const auto& Pair:Inputs.Values)
	{
		const auto* Input=Child(Inputs,UaiJson::Name(Pair.Key));
		if (!Input) continue;
		FString From;
		if (Input->TryGetStringField(TEXT("from"),From) && !From.IsEmpty()) Reads.Add(From);
		if (Input->HasField(TEXT("$inherit"))) Unknown.Add(TEXT("pending_parent_resolution"));
		if (Input->HasField(TEXT("dynamic"))) Unknown.Add(TEXT("dynamic_script_internal_access"));
		if (const auto* Nested=Child(*Input,TEXT("inputs"))) InputUses(*Nested,Reads,Unknown);
	}
}
}

bool IsEffectRelationQuery(const FJsonObject& Request,const FKeys& Key,bool IsSystem)
{
	const auto Want=String(Request,TEXT("want"));
	if (Want==TEXT("relations"))
		return Key.Contains(TEXT("attributes")) || (Key.Num()>=4 && Key[0]==TEXT("stages") && Key[2]==TEXT("modules")) ||
			Key.Contains(TEXT("bindings")) || (Key.Num()==2 && Key[0]==TEXT("parameters"));
	if (!Want.IsEmpty() && Want!=TEXT("existing")) return false;
	bool bLinks=false;
	Request.TryGetBoolField(TEXT("_include_relations"),bLinks);
	const FString Kind=String(Request,TEXT("_kind_filter")).ToLower();
	if (Key.IsEmpty())
		return bLinks || Kind==TEXT("emitter") || Kind==TEXT("parameter") ||
			(IsSystem && !String(Request,TEXT("text")).IsEmpty());
	if (Key==FKeys{TEXT("parameters")} && Kind==TEXT("parameter")) return true;
	return Key[0]==TEXT("emitters") && (Key.Num()==1 || Key.Num()==2);
}

void QueryEffectRelations(const FJsonObject& Request,const FKeys& Key,const FString& Package,
	const FJsonObject& Doc,FReadModule Module,TSharedPtr<FJsonObject>& Out)
{
	const bool bDirect=String(Request,TEXT("want"))==TEXT("relations");
	bool bEdges=bDirect;
	if (!bDirect) Request.TryGetBoolField(TEXT("_include_relations"),bEdges);
	const FString Text=String(Request,TEXT("text"));
	const UE::UAI::FAssetSearchText SearchText(Text);
	FString Root=Package;
	if (const auto* At=Child(Request,TEXT("at"))) At->TryGetStringField(TEXT("root"),Root);
	else Request.TryGetStringField(TEXT("at"),Root);
	auto Address=[&](const FKeys& Path)
	{
		auto At=MakeShared<FJsonObject>();
		At->SetStringField(TEXT("root"),Root);
		At->SetStringField(TEXT("file"),TEXT("effect.hjson"));
		FItems Parts;
		for (const auto& Part:Path) Parts.Add(MakeShared<FJsonValueString>(Part));
		At->SetArrayField(TEXT("key"),MoveTemp(Parts));
		return At;
	};
	Out=MakeShared<FJsonObject>();
	Out->SetObjectField(TEXT("scope"),Address(Key));
	FItems Rows,DirectEdges;
	const FString Kind=String(Request,TEXT("_kind_filter")).ToLower();
	if (!bDirect && (Key.IsEmpty() || Key==FKeys{TEXT("parameters")}) &&
		(Kind==TEXT("parameter") || (Kind.IsEmpty() && !Text.IsEmpty())))
	{
		UE::UAI::AssetEdit::AppendParameterMatches(Doc,Root,TEXT("effect.hjson"),Text,Rows);
		if (Kind==TEXT("parameter"))
		{
			Out->SetArrayField(TEXT("items"),MoveTemp(Rows));
			return;
		}
	}
	const auto* Emitters=Child(Doc,TEXT("emitters"));
	const bool bEmitterList=Emitters && (Key.IsEmpty() || Key==FKeys{TEXT("emitters")}) &&
		(Kind.IsEmpty() || Kind==TEXT("emitter"));
	if (bEmitterList)
	{
		for (const auto& Pair:Emitters->Values)
		{
			const FString& PairName = UaiJson::Name(Pair.Key);
			if (!SearchText.Matches(PairName)) continue;
			auto Row=MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("name"),PairName);
			Row->SetStringField(TEXT("_kind"),TEXT("emitter"));
			Row->SetObjectField(TEXT("at"),Address({TEXT("emitters"),PairName}));
			Rows.Add(MakeShared<FJsonValueObject>(Row));
		}
		Out->SetArrayField(TEXT("items"),MoveTemp(Rows));
		return;
	}
	const FString SelectedEmitter=Key.Num()>=2 && Key[0]==TEXT("emitters") ? Key[1] : FString();
	auto Add=[&](const FKeys& Path,const FString& Emitter,const TCHAR* Kind,const FString& Name,
		const TSet<FString>& Reads,const TSet<FString>& Writes,const TSet<FString>& Unknown)
	{
		auto Row=MakeShared<FJsonObject>();
		auto At=Address(Path);
		Row->SetObjectField(TEXT("at"),At); Row->SetStringField(TEXT("name"),Name); Row->SetStringField(TEXT("_kind"),Kind);
		FItems Relations,Missing;
		auto Edges=[&](const TCHAR* Via,const TSet<FString>& Parameters)
		{
			for (const auto& Attribute:Parameters)
			{
				FKeys To;
				if (!Emitter.IsEmpty() && (Attribute.StartsWith(TEXT("Particles.")) || Attribute.StartsWith(TEXT("Emitter."))))
					To={TEXT("emitters"),Emitter};
				To.Add(Attribute.StartsWith(TEXT("User.")) ? TEXT("parameters") : TEXT("attributes")); To.Add(Attribute);
				auto Relation=MakeShared<FJsonObject>();
				Relation->SetStringField(TEXT("via"),Via); Relation->SetObjectField(TEXT("at"),Address(To));
				Relations.Add(MakeShared<FJsonValueObject>(Relation));
			}
		};
		if (bEdges)
		{
			Edges(TEXT("reads"),Reads); Edges(TEXT("writes"),Writes);
			for (const auto& Reason:Unknown)
			{
				auto Gap=MakeShared<FJsonObject>(); Gap->SetObjectField(TEXT("at"),At); Gap->SetStringField(TEXT("reason"),Reason);
				Missing.Add(MakeShared<FJsonValueObject>(Gap));
			}
		}
		if (bDirect)
		{
			DirectEdges.Append(Relations);
			if (!Missing.IsEmpty()) Out->SetArrayField(TEXT("unexamined"),MoveTemp(Missing));
		}
		else
		{
			if (bEdges) Row->SetArrayField(TEXT("_relations"),MoveTemp(Relations));
			if (!Missing.IsEmpty()) Row->SetArrayField(TEXT("unexamined"),MoveTemp(Missing));
			Rows.Add(MakeShared<FJsonValueObject>(Row));
		}
	};
	if (Kind.IsEmpty() || Kind==TEXT("module"))
	if (const auto* Stages=Child(Doc,TEXT("stages")))
	for (const auto& Stage:Stages->Values)
	{
		const FString& StageName = UaiJson::Name(Stage.Key);
		if (!SelectedEmitter.IsEmpty() && !StageName.StartsWith(SelectedEmitter+TEXT("."))) continue;
		if (bDirect && (Key.Num()!=4 || Key[0]!=TEXT("stages") || Key[1]!=StageName)) continue;
		const auto* StageRow=Child(*Stages,StageName);
		const auto* Modules=StageRow ? Child(*StageRow,TEXT("modules")) : nullptr;
		if (!Modules) continue;
		for (const auto& Pair:Modules->Values)
		{
			const FString& PairName = UaiJson::Name(Pair.Key);
			FKeys Path{TEXT("stages"),StageName,TEXT("modules"),PairName};
			if ((bDirect && Key!=Path) || !SearchText.Matches(PairName)) continue;
			const auto* Item=Child(*Modules,PairName);
			if (!Item) continue;
			bool bDeleted=false; Item->TryGetBoolField(TEXT("$delete"),bDeleted);
			if (bDeleted) continue;
			TSet<FString> Reads,Writes,Unknown;
			if (bEdges)
			{
				FJsonObject Inputs;
				auto* Native=Module(StageName,PairName,Inputs);
				if (const auto* Override=Child(*Item,TEXT("inputs")))
					for (const auto& Field:Override->Values) Inputs.SetField(Field.Key,Field.Value);
				InputUses(Inputs,Reads,Unknown);
				if (const auto* Declared=Child(*Item,TEXT("writes")))
					for (const auto& Field:Declared->Values) Writes.Add(UaiJson::Name(Field.Key));
				else if (Native && String(*Item,TEXT("script"))==UeAgentNiagaraStageModuleAuthoring::GetModuleScriptPath(*Native))
					UeAgentNiagaraStageModuleAuthoring::CollectScriptAttributeUses(*Native,Reads,Writes,Unknown);
				else Unknown.Add(TEXT("unapplied_module_script"));
			}
			FString Emitter,Usage;
			if (Emitters) StageName.Split(TEXT("."),&Emitter,&Usage,ESearchCase::CaseSensitive,ESearchDir::FromEnd);
			Add(Path,Emitter,TEXT("module"),PairName,Reads,Writes,Unknown);
		}
	}
	const auto CollectBindings=[&](const FJsonObject& Owner,const FString& EmitterName)
	{
		if (const auto* Renderers=Child(Owner,TEXT("renderers")))
		for (const auto& Pair:Renderers->Values)
		{
			const FString& PairName = UaiJson::Name(Pair.Key);
			const auto* Renderer=Child(*Renderers,PairName);
			const auto* Bindings=Renderer ? Child(*Renderer,TEXT("bindings")) : nullptr;
			if (!Bindings) continue;
			for (const auto& Field:Bindings->Values)
			{
				const FString& FieldName = UaiJson::Name(Field.Key);
				FKeys Path;
				if (Emitters) Path={TEXT("emitters"),EmitterName};
				Path.Append({TEXT("renderers"),PairName,TEXT("bindings"),FieldName});
				if ((bDirect && Path!=Key) || !SearchText.Matches(FieldName)) continue;
				const auto* Binding=Child(*Bindings,FieldName);
				FString From;
				TSet<FString> Reads;
				if (bEdges && Binding && Binding->TryGetStringField(TEXT("from"),From) && !From.IsEmpty()) Reads.Add(From);
				Add(Path,EmitterName,TEXT("renderer_binding"),FieldName,Reads,{},{});
			}
		}
	};
	if (Kind.IsEmpty() || Kind==TEXT("renderer_binding"))
	{
		if (!Emitters) CollectBindings(Doc,{});
		else if (!SelectedEmitter.IsEmpty())
		{
			if (const auto* Owner=Child(*Emitters,SelectedEmitter)) CollectBindings(*Owner,SelectedEmitter);
		}
		else if (!bDirect)
			for (const auto& Pair:Emitters->Values)
			{
				const FString Name=UaiJson::Name(Pair.Key);
				if (const auto* Owner=Child(*Emitters,Name)) CollectBindings(*Owner,Name);
			}
	}
	Rows.Sort([](const auto& A,const auto& B){return String(*A->AsObject(),TEXT("name"))<String(*B->AsObject(),TEXT("name"));});
	Out->SetArrayField(TEXT("items"),bDirect ? MoveTemp(DirectEdges) : MoveTemp(Rows));
}
}
