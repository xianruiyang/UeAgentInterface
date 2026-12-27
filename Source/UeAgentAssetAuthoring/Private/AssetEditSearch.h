#pragma once
#include "UeAgentAssetEdit.h"

namespace UE::UAI::AssetEdit
{
	using FDirectSearch=TFunctionRef<TSharedRef<FJsonObject>(const FJsonObject&)>;
	FString SearchRoot(const FString& Root);
	bool MatchesSearchKind(const FJsonObject& Row, const FString& Kind);
	TSharedRef<FJsonObject> Search(const FJsonObject& Request,FDirectSearch Direct);
}
