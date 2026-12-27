#pragma once

#include "UeAgentAssetEdit.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::UAI::DomainAdapters::AssetSimple
{
	bool FindBlackboardKeys(UObject& Asset, const FJsonObject& Request, const TArray<FString>& Key,
		const FJsonObject* Draft, TSharedPtr<FJsonObject>& Out, AssetEdit::FIssue& Issue);

	/** Bind readable StateTree/SmartObject names to the items captured from this native owner. */
	class FProfileItemLayout
	{
	public:
		// A strong UObject pointer alone cannot prevent the factory scope's explicit cleanup.
		TSharedPtr<AssetEdit::IDraftDeclaration> Declaration;
		TStrongObjectPtr<UObject> NativeOwner;
		void Project(const TSharedPtr<FJsonObject>& State,const TSharedPtr<FJsonObject>& Previous,TSharedPtr<FJsonObject>& Document);
		bool Find(const FJsonObject& Request, const TArray<FString>& Key, const FJsonObject* Draft,
			TSharedPtr<FJsonObject>& Out, AssetEdit::FIssue& Issue) const;
		bool ToNative(const TSharedPtr<FJsonObject>& Document,TSharedPtr<FJsonValue>& Native,AssetEdit::FIssue& Issue);
		TSharedPtr<FJsonObject> Bindings = MakeShared<FJsonObject>();
	private:
		TSharedPtr<FJsonObject> Original;
		TMap<FString,FString> PublicById;
	};
}
