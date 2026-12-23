#pragma once

#include "UeAgentAssetEdit.h"
#include "Domains/Reflection/Authoring/UeAgentReflectionAuthoringApplyProvider.h"

namespace UeAgentReflectionAuthoring { struct FProfile; }
namespace UE::UAI::DomainAdapters::AssetSimple
{
	class FReflectionDraftWrite final : public AssetEdit::IPreparedWrite
	{
	public:
		UeAgentReflectionAuthoring::FAssetApplyRequest Request;
		TMap<FString,TSharedPtr<FJsonObject>> Bindings;
		AssetEdit::FWriteResult Commit() override;
	};
	TSharedRef<AssetEdit::IRootProvider> WithProfileDocuments(const UeAgentReflectionAuthoring::FProfile& Profile,
		TSharedRef<AssetEdit::IRootProvider> Properties);
}
