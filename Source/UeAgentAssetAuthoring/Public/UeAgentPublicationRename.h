#pragma once

#include "HAL/PlatformFileManager.h"
#include "GenericPlatform/GenericPlatformFile.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"

namespace UE::UAI::AssetEdit
{
	// Callers own the staging directory and the sibling destination. Never copy a
	// partly published tree or delete an occupied destination to make a move work.
	struct FPublicationRename
	{
		int32 Attempts = 0;
		uint32 PlatformError = 0;
		bool bSourceExists = false;
		bool bDestinationExists = false;

		template<typename FSkipAttempt>
		bool Install(IPlatformFile& Files, const FString& Source, const FString& Destination, FSkipAttempt&& SkipAttempt)
		{
			for (Attempts = 1; ; ++Attempts)
			{
				const bool bSkipped = SkipAttempt();
				if (!bSkipped && Files.MoveFile(*Destination, *Source)) return true;
				// An existence probe can replace the thread's last OS error.
				PlatformError = bSkipped ? 0 : FPlatformMisc::GetLastError();
				bSourceExists = Files.FileExists(*Source) || Files.DirectoryExists(*Source);
				bDestinationExists = Files.FileExists(*Destination) || Files.DirectoryExists(*Destination);
				if (!bSourceExists || bDestinationExists || Attempts == 3) return false;
				FPlatformProcess::SleepNoStats(Attempts == 1 ? 0.01f : 0.05f);
			}
		}

		bool Install(IPlatformFile& Files, const FString& Source, const FString& Destination)
		{
			return Install(Files, Source, Destination, [] { return false; });
		}
	};
}
