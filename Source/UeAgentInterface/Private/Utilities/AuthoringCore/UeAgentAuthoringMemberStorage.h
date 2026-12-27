#pragma once

#include "CoreMinimal.h"
#include "UObject/UnrealType.h"

namespace UeAgentAuthoringMemberStorage
{
    // The editable declaration, path and policy stay on the public member.
    // Use its native storage at every point where that member is resolved.
    const FProperty* ResolveMappedField(const FProperty& Member, const UObject& Object);
    bool WriteMappedValue(UObject* Object, const FProperty* Field, void* Target, const void* Source);

    inline const FProperty& Effective(const FProperty& Member, const UObject& Object)
    {
        if (Member.IsA<FArrayProperty>())
            if (const auto* Field = ResolveMappedField(Member, Object)) return *Field;
        return Member;
    }

    template <typename TObject>
    auto ValuePtr(const FProperty& Member, TObject* Object, int32 Index = 0)
    {
        return Effective(Member, *Object).ContainerPtrToValuePtr<void>(Object, Index);
    }
}
