#include "Utilities/AuthoringCore/UeAgentAuthoringMemberStorage.h"

#include "Components/BaseDynamicMeshComponent.h"
#include "Materials/MaterialInterface.h"
#include <type_traits>

namespace UeAgentAuthoringMemberStorage
{
    // UBaseDynamicMeshComponent inherits the editable UMeshComponent array,
    // but GetMaterial()/SetMaterial() exclusively use its own BaseMaterials.
    using FMaterialSlots = decltype(UBaseDynamicMeshComponent::BaseMaterials);
    static_assert(std::is_same_v<FMaterialSlots, decltype(UMeshComponent::OverrideMaterials)>);

    const FProperty* ResolveMappedField(const FProperty& Member, const UObject& Object)
    {
        static const FName MaterialsName = GET_MEMBER_NAME_CHECKED(UMeshComponent, OverrideMaterials);
        if (Member.GetFName() != MaterialsName || Member.GetOwnerClass() != UMeshComponent::StaticClass()
            || !Object.IsA<UBaseDynamicMeshComponent>()) return nullptr;
        // Resolve against the current native declaration, never cache a reinstanced property.
        return FindFProperty<FArrayProperty>(UBaseDynamicMeshComponent::StaticClass(),
            GET_MEMBER_NAME_CHECKED(UBaseDynamicMeshComponent, BaseMaterials));
    }

    bool WriteMappedValue(UObject* Object, const FProperty* Field, void* Target, const void* Source)
    {
        if (!Object || !Field) return false;
        const auto* Member = CastField<FArrayProperty>(Field->GetOwnerProperty());
        if (!Member || !ResolveMappedField(*Member, *Object)) return false;
        auto* Mesh = CastChecked<UBaseDynamicMeshComponent>(Object);
        if (Field == Member && Target == &Mesh->BaseMaterials)
        {
            const auto& Slots = *static_cast<const FMaterialSlots*>(Source);
            const int32 Before = Mesh->GetNumMaterials();
            for (int32 Index = 0; Index < Slots.Num(); ++Index)
                if (Index >= Before || Mesh->GetMaterial(Index) != Slots[Index].Get())
                    Mesh->SetMaterial(Index, Slots[Index].Get());
            if (Before > Slots.Num())
            {
                Mesh->SetNumMaterials(Slots.Num());
                Mesh->MarkRenderStateDirty();
            }
            return true;
        }
        if (Field == Member->Inner)
        {
            for (int32 Index = 0; Index < Mesh->BaseMaterials.Num(); ++Index)
                if (&Mesh->BaseMaterials[Index] == Target)
                {
                    Mesh->SetMaterial(Index, static_cast<const FMaterialSlots::ElementType*>(Source)->Get());
                    return true;
                }
        }
        return false;
    }
}
