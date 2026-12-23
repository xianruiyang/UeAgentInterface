#pragma once

namespace UeAgentReflectionAuthoring
{
	struct FAssetApplyRequest;
	struct FAssetApplyResult;
	bool CheckAssetDraft(const FAssetApplyRequest& Request, FAssetApplyResult& OutResult);
}
