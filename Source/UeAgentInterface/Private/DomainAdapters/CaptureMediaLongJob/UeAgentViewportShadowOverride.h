#pragma once

#include "CoreMinimal.h"
#include "Core/Contract/UeAgentDiagnostic.h"

class FJsonObject;
class IConsoleVariable;

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
    /** Only the explicit viewport OnePass-off diagnostic owns this tagged override. */
    class FScopedViewportOnePassOverride final
    {
    public:
        FScopedViewportOnePassOverride() = default;
        FScopedViewportOnePassOverride(const FScopedViewportOnePassOverride&) = delete;
        FScopedViewportOnePassOverride& operator=(const FScopedViewportOnePassOverride&) = delete;
        ~FScopedViewportOnePassOverride();

        bool Apply(const FString& InRequestId, UE::UAI::Contract::FDiagnostic& OutError);
        void Restore();
        TSharedPtr<FJsonObject> Describe() const;

    private:
        IConsoleVariable* Variable = nullptr;
        FName Tag;
        FString RequestId;
        uint32 FlagsBefore = 0, FlagsAfter = 0;
        int32 ValueBefore = 0, ValueAfter = 0;
        bool bOwnsTag = false, bTagWasApplied = false, bRestored = false;
    };
}
