#pragma once
#include "CoreMinimal.h"

namespace UE::UAI::BoneAuthoring::Input {struct FInputSnapshot;}
namespace UE::UAI::BoneAuthoring::Relations
{
struct FRelationPath;
void ResumeRelease(FRelationPath& Path,const Input::FInputSnapshot& Snap);
TFunction<void(FGuid)> OnPublished(const FRelationPath& Path,const Input::FInputSnapshot& Snap);
}
