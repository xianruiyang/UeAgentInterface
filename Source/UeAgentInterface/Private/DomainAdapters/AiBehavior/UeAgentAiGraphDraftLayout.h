#pragma once
#include "UeAgentDocumentProvider.h"

namespace UE::UAI::DomainAdapters::AiBehavior
{
class FAiGraphDraftLayout
{
public:
	static bool Read(UObject& Asset,TSharedPtr<FJsonValue>& Native,AssetEdit::FIssue& Issue);
	void Project(UObject& Asset,const TSharedPtr<FJsonObject>& Graph,const TSharedPtr<FJsonObject>& Previous,TSharedPtr<FJsonObject>& Visible);
	bool Resolve(const TSharedPtr<FJsonObject>& Edited,TSharedPtr<FJsonValue>& Value,AssetEdit::FIssue& Issue);
	bool Find(UObject& Asset,const FJsonObject& Request,const TArray<FString>& Key,const FJsonObject* Draft,TSharedPtr<FJsonObject>& Out,AssetEdit::FIssue& Issue);
	TSharedPtr<FJsonObject> Bindings=MakeShared<FJsonObject>();
private:
	TStrongObjectPtr<UObject> NativeOwner;
	TSharedPtr<FJsonObject> Native;
};
}
