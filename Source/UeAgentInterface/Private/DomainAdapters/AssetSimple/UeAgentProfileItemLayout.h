#pragma once

#include "UeAgentAssetEdit.h"

namespace UE::UAI::DomainAdapters::AssetSimple
{
	/** Bind readable StateTree/SmartObject names to the items captured from this native owner. */
	class FProfileItemLayout
	{
	public:
		void Project(const TSharedPtr<FJsonObject>& State,const TSharedPtr<FJsonObject>& Previous,TSharedPtr<FJsonObject>& Document);
		bool ToNative(const TSharedPtr<FJsonObject>& Document,TSharedPtr<FJsonValue>& Native,AssetEdit::FIssue& Issue);
		TSharedPtr<FJsonObject> Bindings = MakeShared<FJsonObject>();
	private:
		TSharedPtr<FJsonObject> Original;
		TMap<FString,FString> PublicById;
	};
}
