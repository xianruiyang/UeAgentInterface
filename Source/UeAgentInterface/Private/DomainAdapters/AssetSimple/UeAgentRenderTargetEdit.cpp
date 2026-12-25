#include "DomainAdapters/AssetSimple/UeAgentRenderTargetEdit.h"
#include "Dom/JsonObject.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Misc/App.h"
#include "Misc/EngineVersionComparison.h"
#include "TextureResource.h"
#include "RenderingThread.h"
#include "RHICommandList.h"
#include "UObject/UObjectGlobals.h"

namespace UE::UAI::RenderTargetEdit
{
	void Notify(UObject& Owner,TFunctionRef<void()> Dispatch)
	{
#if !UE_VERSION_OLDER_THAN(5,9,0)
		auto* RT=Cast<UTextureRenderTarget2D>(&Owner);
		constexpr int32 NativePrompt=2048;
		if (RT && (RT->SizeX>NativePrompt || RT->SizeY>NativePrompt))
		{
			// The UE 5.9 unattended YesNo defaults to No. Keep native format
			// alignment and bounds. A patched engine already returns these sizes.
			const auto& Format=GPixelFormats[RT->GetFormat()];
			auto Aligned=[](int32 Size,int32 Block) { return FMath::Clamp(Size-Size%FMath::Max(Block,1),1,16384); };
			const int32 X=Aligned(RT->SizeX,Format.BlockSizeX);
			const int32 Y=Aligned(RT->SizeY,Format.BlockSizeY);
			const auto RestoreExtent=[&]()
			{
				if ((RT->SizeX==X && RT->SizeY==Y) ||
					RT->SizeX!=FMath::Min(X,NativePrompt) || RT->SizeY!=FMath::Min(Y,NativePrompt)) return;
				RT->ResizeTarget(X,Y);
				UE_LOG(LogTemp,Verbose,TEXT("Asset edit RT native resize %dx%d"),X,Y);
			};
			// The superclass broadcasts before deferred scene captures are scheduled.
			// Scope this listener to one synchronous edit and to the exact object.
			const auto Handle=FCoreUObjectDelegates::OnObjectPropertyChanged.AddLambda(
				[&](UObject* Changed,FPropertyChangedEvent&) { if (Changed==RT) RestoreExtent(); });
			{
				TGuardValue<bool> Script(GIsRunningUnattendedScript,GIsRunningUnattendedScript || !FApp::IsUnattended());
				Dispatch();
			}
			FCoreUObjectDelegates::OnObjectPropertyChanged.Remove(Handle);
			RestoreExtent();
			return;
		}
#endif
		Dispatch();
	}

	void Inspect(UObject& Owner,FJsonObject& Rule)
	{
		auto* RT=Cast<UTextureRenderTarget2D>(&Owner);
		if (!RT) return;
		Rule.SetStringField(TEXT("pixel_format"),GetPixelFormatString(RT->GetFormat()));
		auto* Resource=RT->GameThread_GetRenderTargetResource();
		if (!Resource || !FApp::CanEverRender())
		{
			Rule.SetStringField(TEXT("resource"),TEXT("unavailable"));
			return;
		}
		FIntPoint Extent=FIntPoint::ZeroValue;
		ENQUEUE_RENDER_COMMAND(UaiReadTargetExtent)([Resource,&Extent](FRHICommandListImmediate&)
		{
			const auto& Image=Resource->GetRenderTargetTexture();
			if (Image.IsValid()) Extent=Image->GetDesc().Extent;
		});
		FlushRenderingCommands();
		if (Extent.X>0 && Extent.Y>0)
		{
			Rule.SetNumberField(TEXT("pixel_width"),Extent.X);
			Rule.SetNumberField(TEXT("pixel_height"),Extent.Y);
		}
		else Rule.SetStringField(TEXT("resource"),TEXT("pending"));
	}
}
