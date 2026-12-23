#pragma once

#include "UeAgentDocumentProvider.h"

class UNiagaraNodeFunctionCall;
namespace UeAgentNiagaraAuthoring
{
bool IsEffectRelationQuery(const FJsonObject& Request, const TArray<FString>& Key, bool IsSystem);
using FReadModule = TFunctionRef<UNiagaraNodeFunctionCall*(const FString& Stage, const FString& Name, FJsonObject& EffectiveInputs)>;
void QueryEffectRelations(const FJsonObject& Request,const TArray<FString>& Key,const FString& Package,
	const FJsonObject& Document,FReadModule Module,TSharedPtr<FJsonObject>& Out);
}
