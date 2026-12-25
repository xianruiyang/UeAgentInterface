#pragma once
#include "UeAgentAssetEdit.h"

class IAssetTools;
class UFactory;

namespace UE::UAI::HjsonWorkspace
{
	// UE enumerates all loaded classes to build the menu. Share only its raw
	// observations within this synchronous request, never across commands.
	class FScopedDraftFactories final
	{
	public:
		FScopedDraftFactories();
		~FScopedDraftFactories();
		FScopedDraftFactories(const FScopedDraftFactories&) = delete;
		FScopedDraftFactories& operator=(const FScopedDraftFactories&) = delete;
		static TArray<UFactory*> Enumerate(IAssetTools& Tools);
	private:
		TOptional<TArray<UFactory*>> Menu;
		FScopedDraftFactories* Previous;
	};
	UEAGENTINTERFACE_API const AssetEdit::IDraftServices& GetDraftServices();
}
