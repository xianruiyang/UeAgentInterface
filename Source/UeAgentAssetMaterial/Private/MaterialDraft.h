#pragma once

#include "UeAgentDocumentProvider.h"
#include "Domains/Material/Authoring/UeAgentMaterialGraphAuthoring.h"

class UMaterialExpression;
namespace UeAgentAuthoringNativeDefaults { class FScratchScope; }
namespace UE::UAI::MaterialDraft
{
using namespace AssetEdit;
using FObject=TSharedPtr<FJsonObject>;
using FValue=TSharedPtr<FJsonValue>;
inline constexpr TCHAR Entry[]=TEXT("material.hjson");
inline constexpr TCHAR Graph[]=TEXT("graph.hjson");

bool Fail(FIssue&,const FString& Code,const FString& Message);
FString Field(const FJsonObject&,const TCHAR* Key);
FObject SourceEndpoint(const FValue& From);
UObject* Native(const FTarget&,const FString& Kind,UeAgentAuthoringNativeDefaults::FScratchScope&,FIssue&);
struct FGraph
{
	FObject Doc=MakeShared<FJsonObject>();
	FObject Ids=MakeShared<FJsonObject>();
	TMap<FString,UMaterialExpression*> Expressions;
	UeAgentMaterialAuthoring::FGraphApplyContext Context;
	bool Capture(UObject&,const FTarget&,bool bProperties,FIssue&);
	bool Prepare(UObject& Owner,const TArray<FDocumentEdit>&,FObject& Graph,FIssue&);
};
FString ExpressionName(UMaterialExpression&);
void CapturePins(UMaterialExpression&,const FString& Alias,FJsonObject& Node);
bool CreateNodePrototype(UObject& Owner,UClass* Class,UeAgentAuthoringNativeDefaults::FScratchScope& Scratch,
	UMaterialExpression*& Expression,FIssue& Issue);
bool NodeDefaults(UObject& Owner,const FObject& Row,UeAgentAuthoringNativeDefaults::FScratchScope& Scratch,
	UMaterialExpression*& Expression,FObject& Defaults,FObject& Identity,FIssue& Issue);
bool ProjectNodePosition(const FValue& Value,FJsonObject& Spec,FIssue& Issue);
bool PrepareNewNode(UObject& Owner,const FGraph& GraphState,const FDocumentEdit& Edit,FObject& Spec,FObject& Model,FIssue& Issue);
bool ProjectLayerEdit(const FDocumentEdit&,int32 PathLength,FValue& Stack,FIssue&);
bool CaptureEntry(UObject&,FObject&,FIssue&);
bool CaptureFields(UObject&,FObject&,FIssue&);
bool ProjectField(UObject&,const FDocumentEdit&,int32 Index,TArray<FValue>&,FIssue&);
bool PrepareMaterial(const FString&,const FTarget&,const TArray<FDocumentEdit>&,TUniquePtr<IPreparedWrite>&,FIssue&);
bool QueryMaterial(const FString&,const FTarget&,const FJsonObject&,const TArray<FString>&,const FJsonObject*,FObject&,FIssue&);
}
