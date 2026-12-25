#pragma once
#include "CoreMinimal.h"

namespace UE::UAI::AssetEdit
{
	/** A per-preflight hint. The provider still owns the instance, validation
	 * and value. Only author-selected locations are observed after commit. */
	class UEAGENTASSETAUTHORING_API FFieldEffectScope
	{
	public:
		explicit FFieldEffectScope(TSet<FName>& In);
		~FFieldEffectScope();
		FFieldEffectScope(const FFieldEffectScope&)=delete;
		FFieldEffectScope& operator=(const FFieldEffectScope&)=delete;
		static void Observe(FName Field);
	private:
		TSet<FName>* Previous;
	};
}
