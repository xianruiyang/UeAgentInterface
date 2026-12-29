#pragma once

#include "UeAgentDocumentProvider.h"

struct FVersionedNiagaraEmitter;
namespace UeAgentNiagaraAuthoring
{
struct FAssetApplyRequest;
bool ReadDraftRenderers(const FVersionedNiagaraEmitter& Emitter, FJsonObject& Owner, UE::UAI::AssetEdit::FIssue& Issue);
void FindRendererTypes(const FJsonObject& Request,TSharedPtr<FJsonObject>& Out,const FJsonObject* Existing);
bool DescribeRenderer(UObject&,const FJsonObject&,const TArray<FString>&,int32,const FJsonObject*,TSharedPtr<FJsonObject>&,UE::UAI::AssetEdit::FIssue&);
bool PlanRendererEdit(UObject& Asset, const UE::UAI::AssetEdit::FDocumentEdit& Edit,
	FAssetApplyRequest& Request, UE::UAI::AssetEdit::FIssue& Issue);
}
