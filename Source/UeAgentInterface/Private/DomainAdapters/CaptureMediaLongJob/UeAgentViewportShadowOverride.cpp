#include "DomainAdapters/CaptureMediaLongJob/UeAgentViewportShadowOverride.h"

#include "Dom/JsonObject.h"
#include "HAL/IConsoleManager.h"
#include "Misc/Guid.h"

namespace UE::UAI::DomainAdapters::CaptureMediaLongJob
{
    namespace
    {
        constexpr const TCHAR* OnePassName = TEXT("r.Shadow.Virtual.OnePassProjection");

        bool Unavailable(UE::UAI::Contract::FDiagnostic& Error, const FString& Message)
        {
            Error = UE::UAI::Contract::FDiagnostic::Failure(TEXT("viewport_shadow_override_unavailable"), Message, TEXT("capture_prepare"));
            Error.PropertyPath = TEXT("shadow_onepass");
            Error.Source.JsonPath = TEXT("/shadow_onepass");
            Error.SemanticPointer = Error.Source.JsonPath;
            Error.SourceKind = TEXT("native_result");
            return false;
        }
    }

    FScopedViewportOnePassOverride::~FScopedViewportOnePassOverride() { Restore(); }

    bool FScopedViewportOnePassOverride::Apply(const FString& InRequestId, UE::UAI::Contract::FDiagnostic& OutError)
    {
        check(IsInGameThread());
        RequestId = InRequestId;
        auto* Candidate = IConsoleManager::Get().FindConsoleVariable(OnePassName);
        if (!Candidate || !Candidate->AsVariableInt() || Candidate->TestFlags(ECVF_ReadOnly))
            return Unavailable(OutError, TEXT("The existing integer OnePass renderer control is unavailable or read-only."));
        Variable = Candidate;
        FlagsBefore = Variable->GetFlags();
        ValueBefore = Variable->GetInt();
        FlagsAfter = FlagsBefore;
        ValueAfter = ValueBefore;
        // Preview is an ARRAY priority in UE's console history. Code/Console are
        // single values: tagging those would not preserve their old entries.
        if ((FlagsBefore & ECVF_SetByMask) > static_cast<uint32>(ECVF_SetByPreview))
        {
            if (ValueBefore == 0) return true;
            return Unavailable(OutError, TEXT("A command-line, code or console setting has higher priority than the reversible Preview diagnostic. It is left unchanged."));
        }
        Tag = FName(*FString::Printf(TEXT("UAI.Capture.OnePass.%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits)));
        Variable->Set(TEXT("0"), ECVF_SetByPreview, Tag);
        bOwnsTag = true;
        bTagWasApplied = true;
        UE_LOG(LogTemp, Display, TEXT("UAI viewport shadow override req=%s action=preview_tag_applied value_before=%d flags_before=0x%08x value=%d flags=0x%08x"),
            *RequestId, ValueBefore, FlagsBefore, Variable->GetInt(), Variable->GetFlags());
        if (Variable->GetInt() != 0)
        {
            Restore();
            return Unavailable(OutError, TEXT("The renderer did not accept the temporary Preview OnePass-off value."));
        }
        return true;
    }

    void FScopedViewportOnePassOverride::Restore()
    {
        if (!Variable || bRestored) return;
        check(IsInGameThread());
        if (bOwnsTag)
        {
            // Remove only this operation's entry. UE recomputes the highest
            // remaining history, including later same-value/user writes.
            // The manager also retires its tagged-registration set; per-variable
            // Unset alone would leave that engine bookkeeping allocated.
            IConsoleManager::Get().UnsetAllConsoleVariablesWithTag(Tag, ECVF_SetByPreview);
            bOwnsTag = false;
        }
        FlagsAfter = Variable->GetFlags();
        ValueAfter = Variable->GetInt();
        bRestored = true;
        UE_LOG(LogTemp, Display, TEXT("UAI viewport shadow override req=%s action=owned_tag_cleanup applied=%s value_after=%d flags_after=0x%08x original_value_flags=%s"),
            *RequestId, bTagWasApplied ? TEXT("true") : TEXT("false"), ValueAfter, FlagsAfter,
            ValueBefore == ValueAfter && FlagsBefore == FlagsAfter ? TEXT("true") : TEXT("false"));
    }

    TSharedPtr<FJsonObject> FScopedViewportOnePassOverride::Describe() const
    {
        auto Json = MakeShared<FJsonObject>();
        Json->SetStringField(TEXT("variable"), OnePassName);
        Json->SetStringField(TEXT("request"), TEXT("off"));
        Json->SetStringField(TEXT("control_thread"), TEXT("game_thread"));
        Json->SetStringField(TEXT("requested_priority"), TEXT("SetByPreview (tagged history)"));
        Json->SetBoolField(TEXT("override_applied"), bTagWasApplied);
        Json->SetNumberField(TEXT("value_before"), ValueBefore);
        Json->SetNumberField(TEXT("flags_before"), FlagsBefore);
        Json->SetNumberField(TEXT("value_after_cleanup"), ValueAfter);
        Json->SetNumberField(TEXT("flags_after_cleanup"), FlagsAfter);
        Json->SetBoolField(TEXT("cleanup_completed"), bRestored);
        Json->SetBoolField(TEXT("original_value_and_flags_observed_after_cleanup"), bRestored && ValueBefore == ValueAfter && FlagsBefore == FlagsAfter);
        Json->SetStringField(TEXT("cleanup_policy"), TEXT("unset only the owned Preview tag; retain remaining/new history, not a forced old-value write"));
        Json->SetStringField(TEXT("render_thread_propagation"), TEXT("queued native CVar propagation; sampled frame values are reported by the bound render-thread observer"));
        return Json;
    }
}
