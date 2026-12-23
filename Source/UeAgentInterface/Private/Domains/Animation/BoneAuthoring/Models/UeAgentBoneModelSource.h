#pragma once

#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationValidation.h"

namespace UE::UAI::BoneAuthoring::Models
{
/** Use the same authored field and interval that rules/apply inspect. A solve adds its measured boundary
 *  and active hard constraints, then supplies the operation and both selections to FBatch::Run. */
bool PrepareOperation(Source::FSourceValidator &Validator, const Source::FNode &Binding, const Source::FPath &Field,
                      FOperation &Out, FObject &LocalModels, FObject &BindingModels);
} // namespace UE::UAI::BoneAuthoring::Models
