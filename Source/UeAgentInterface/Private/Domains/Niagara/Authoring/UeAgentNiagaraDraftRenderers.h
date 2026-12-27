#pragma once

#include "UeAgentDocumentProvider.h"

struct FVersionedNiagaraEmitter;
namespace UeAgentNiagaraAuthoring
{
struct FAssetApplyRequest;
void ReadDraftRenderers(const FVersionedNiagaraEmitter& Emitter, FJsonObject& Owner);
void FindRendererTypes(const FJsonObject& Request,TSharedPtr<FJsonObject>& Out,const FJsonObject* Existing);
bool DescribeRendererBindings(const FJsonObject&,const TArray<FString>&,int32,TSharedPtr<FJsonObject>&,UE::UAI::AssetEdit::FIssue&);
bool PlanRendererBinding(UObject& Asset, const UE::UAI::AssetEdit::FDocumentEdit& Edit,
	FAssetApplyRequest& Request, UE::UAI::AssetEdit::FIssue& Issue);
}
