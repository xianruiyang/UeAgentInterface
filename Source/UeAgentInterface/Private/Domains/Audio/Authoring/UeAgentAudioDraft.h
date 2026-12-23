#pragma once
#include "CoreMinimal.h"

class FJsonObject;

namespace UeAgentAudioAuthoring
{
	struct FAssetApplyRequest;
	struct FAssetApplyResult;
	bool ExecuteAssetDraft(const FAssetApplyRequest& Request,FAssetApplyResult& Out,const TSharedPtr<FJsonObject>& FactoryGraph,bool bCheck);
	void RegisterAudioDrafts();
}
