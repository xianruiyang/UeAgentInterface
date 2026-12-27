#pragma once

#include "CoreMinimal.h"
class FJsonObject;
class FJsonValue;
namespace UE::UAI::Contract { struct FDiagnostic; }
namespace UE::UAI::AssetEdit { struct FIssue; }
namespace UeAgentDeformerAuthoring::GraphDocument
{
	UObject* CreateSeed(UPackage& Package,const FJsonObject& Inputs,FName Name,EObjectFlags Flags,UE::UAI::Contract::FDiagnostic& Error);
	bool Read(UObject& Asset,TSharedPtr<FJsonValue>& Value,UE::UAI::Contract::FDiagnostic& Error);
	bool Apply(UObject& Asset,const TSharedPtr<FJsonValue>& Value,const FString& Target,UE::UAI::Contract::FDiagnostic& Error);
	bool Compile(UObject& Asset,UE::UAI::Contract::FDiagnostic& Error);
	TSharedRef<FJsonObject> Candidates(const FJsonObject& Request,const FJsonObject* Draft);
	bool DescribeSettings(const FJsonObject& Request,const TArray<FString>& Key,const FJsonObject* Draft,
		TSharedPtr<FJsonObject>& Out,UE::UAI::AssetEdit::FIssue& Issue);
	TSharedPtr<FJsonObject> ProjectDraft(const TSharedPtr<FJsonObject>& Graph,const TSharedPtr<FJsonObject>& Previous,TSharedPtr<FJsonObject>& Bindings);
	TSharedPtr<FJsonObject> ResolveDraft(const TSharedPtr<FJsonObject>& Graph,TSharedPtr<FJsonObject>& Bindings);
	bool WithDraftBindings(const FString& Target,FJsonObject& Bindings,TFunctionRef<bool()> Execute);
}
