#include "Domains/Niagara/Authoring/UeAgentNiagaraDraftRelations.h"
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
		const auto* Input=Child(Inputs,Pair.Key);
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
	if (Key.IsEmpty())
		return bLinks || String(Request,TEXT("_kind_filter"))==TEXT("emitter") ||
			(IsSystem && !String(Request,TEXT("text")).IsEmpty());
	return Key[0]==TEXT("emitters") && (Key.Num()==1 || Key.Num()==2);
}

void QueryEffectRelations(const FJsonObject& Request,const FKeys& Key,const FString& Package,
	const FJsonObject& Doc,FReadModule Module,TSharedPtr<FJsonObject>& Out)
{
	const bool bDirect=String(Request,TEXT("want"))==TEXT("relations");
	bool bEdges=bDirect;
	if (!bDirect) Request.TryGetBoolField(TEXT("_include_relations"),bEdges);
	const FString Text=String(Request,TEXT("text"));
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
	const auto* Emitters=Child(Doc,TEXT("emitters"));
	const bool bEmitterList=Emitters && (Key.IsEmpty() || Key==FKeys{TEXT("emitters")});
	if (bEmitterList)
	{
		for (const auto& Pair:Emitters->Values)
		{
			if (!Pair.Key.Contains(Text)) continue;
			auto Row=MakeShared<FJsonObject>();
			Row->SetStringField(TEXT("name"),Pair.Key);
			Row->SetStringField(TEXT("_kind"),TEXT("emitter"));
			Row->SetObjectField(TEXT("at"),Address({TEXT("emitters"),Pair.Key}));
			Rows.Add(MakeShared<FJsonValueObject>(Row));
		}
		Out->SetArrayField(TEXT("items"),MoveTemp(Rows));
		return;
	}
	const FString SelectedEmitter=Key.Num()>=2 && Key[0]==TEXT("emitters") ? Key[1] : FString();
	const FJsonObject* Owner=Emitters ? Child(*Emitters,SelectedEmitter) : &Doc;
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
	if (const auto* Stages=Child(Doc,TEXT("stages")))
	for (const auto& Stage:Stages->Values)
	{
		if (!SelectedEmitter.IsEmpty() && !Stage.Key.StartsWith(SelectedEmitter+TEXT("."))) continue;
		if (bDirect && (Key.Num()!=4 || Key[0]!=TEXT("stages") || Key[1]!=Stage.Key)) continue;
		const auto* StageRow=Child(*Stages,Stage.Key);
		const auto* Modules=StageRow ? Child(*StageRow,TEXT("modules")) : nullptr;
		if (!Modules) continue;
		for (const auto& Pair:Modules->Values)
		{
			FKeys Path{TEXT("stages"),Stage.Key,TEXT("modules"),Pair.Key};
			if ((bDirect && Key!=Path) || !Pair.Key.Contains(Text)) continue;
			const auto* Item=Child(*Modules,Pair.Key);
			if (!Item) continue;
			bool bDeleted=false; Item->TryGetBoolField(TEXT("$delete"),bDeleted);
			if (bDeleted) continue;
			TSet<FString> Reads,Writes,Unknown;
			if (bEdges)
			{
				FJsonObject Inputs;
				auto* Native=Module(Stage.Key,Pair.Key,Inputs);
				if (const auto* Override=Child(*Item,TEXT("inputs")))
					for (const auto& Field:Override->Values) Inputs.SetField(Field.Key,Field.Value);
				InputUses(Inputs,Reads,Unknown);
				if (const auto* Declared=Child(*Item,TEXT("writes")))
					for (const auto& Field:Declared->Values) Writes.Add(Field.Key);
				else if (Native && String(*Item,TEXT("script"))==UeAgentNiagaraStageModuleAuthoring::GetModuleScriptPath(*Native))
					UeAgentNiagaraStageModuleAuthoring::CollectScriptAttributeUses(*Native,Reads,Writes,Unknown);
				else Unknown.Add(TEXT("unapplied_module_script"));
			}
			FString Emitter,Usage;
			if (Emitters) Stage.Key.Split(TEXT("."),&Emitter,&Usage,ESearchCase::CaseSensitive,ESearchDir::FromEnd);
			Add(Path,Emitter,TEXT("module"),Pair.Key,Reads,Writes,Unknown);
		}
	}
	if (Owner)
	if (const auto* Renderers=Child(*Owner,TEXT("renderers")))
	for (const auto& Pair:Renderers->Values)
	{
		const auto* Renderer=Child(*Renderers,Pair.Key);
		const auto* Bindings=Renderer ? Child(*Renderer,TEXT("bindings")) : nullptr;
		if (!Bindings) continue;
		for (const auto& Field:Bindings->Values)
		{
			FKeys Path;
			if (Emitters) Path={TEXT("emitters"),SelectedEmitter};
			Path.Append({TEXT("renderers"),Pair.Key,TEXT("bindings"),Field.Key});
			if ((bDirect && Path!=Key) || !Field.Key.Contains(Text)) continue;
			const auto* Binding=Child(*Bindings,Field.Key);
			FString From;
			TSet<FString> Reads;
			if (bEdges && Binding && Binding->TryGetStringField(TEXT("from"),From) && !From.IsEmpty()) Reads.Add(From);
			Add(Path,SelectedEmitter,TEXT("renderer_binding"),Field.Key,Reads,{},{});
		}
	}
	Rows.Sort([](const auto& A,const auto& B){return String(*A->AsObject(),TEXT("name"))<String(*B->AsObject(),TEXT("name"));});
	Out->SetArrayField(TEXT("items"),bDirect ? MoveTemp(DirectEdges) : MoveTemp(Rows));
}
}
