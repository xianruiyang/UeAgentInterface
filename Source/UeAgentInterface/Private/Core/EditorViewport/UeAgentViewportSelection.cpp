#include "Core/EditorViewport/UeAgentViewportSelection.h"

#include "Editor.h"
#include "LevelEditorViewport.h"
#include "UnrealClient.h"

namespace UE::UAI::EditorViewport
{
	FLevelEditorViewportClient* GetPreferredLevelViewportClient(FString* OutSelectionReason)
	{
		auto SetReason = [OutSelectionReason](const TCHAR* Reason)
		{
			if (OutSelectionReason)
			{
				*OutSelectionReason = Reason;
			}
		};

		if (GEditor)
		{
			if (FViewport* ActiveViewport = GEditor->GetActiveViewport())
			{
				for (FLevelEditorViewportClient* ViewportClient : GEditor->GetLevelViewportClients())
				{
					if (ViewportClient && ViewportClient->Viewport == ActiveViewport)
					{
						SetReason(TEXT("active_viewport"));
						return ViewportClient;
					}
				}
			}
		}

		if (GCurrentLevelEditingViewportClient && GCurrentLevelEditingViewportClient->Viewport)
		{
			SetReason(TEXT("current_level_editing_viewport"));
			return GCurrentLevelEditingViewportClient;
		}

		if (GEditor)
		{
			FLevelEditorViewportClient* FirstValid = nullptr;

			FLevelEditorViewportClient* BestPerspectiveByArea = nullptr;
			int64 BestPerspectiveArea = -1;

			FLevelEditorViewportClient* BestAnyByArea = nullptr;
			int64 BestAnyArea = -1;
			for (FLevelEditorViewportClient* ViewportClient : GEditor->GetLevelViewportClients())
			{
				if (!ViewportClient || !ViewportClient->Viewport)
				{
					continue;
				}
				if (!FirstValid)
				{
					FirstValid = ViewportClient;
				}

				const FIntPoint Size = ViewportClient->Viewport->GetSizeXY();
				const int64 Area = (int64)Size.X * (int64)Size.Y;
				if (Area > BestAnyArea)
				{
					BestAnyArea = Area;
					BestAnyByArea = ViewportClient;
				}
				if (ViewportClient->ViewportType == LVT_Perspective && Area > BestPerspectiveArea)
				{
					BestPerspectiveArea = Area;
					BestPerspectiveByArea = ViewportClient;
				}
			}
			if (BestPerspectiveByArea)
			{
				SetReason(TEXT("largest_perspective_viewport"));
				return BestPerspectiveByArea;
			}
			if (BestAnyByArea)
			{
				SetReason(TEXT("largest_any_viewport"));
				return BestAnyByArea;
			}
			if (FirstValid)
			{
				SetReason(TEXT("first_valid_viewport"));
				return FirstValid;
			}
		}

		SetReason(TEXT("fallback_current_level_editing_viewport"));
		return GCurrentLevelEditingViewportClient;
	}
}
