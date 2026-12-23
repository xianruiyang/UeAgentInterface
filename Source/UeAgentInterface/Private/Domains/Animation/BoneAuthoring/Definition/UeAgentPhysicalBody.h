#pragma once
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalDefinition.h"

class UBodySetup;
class UPhysicalMaterial;
namespace UE::UAI::BoneAuthoring::Dynamics
{
bool ReadNativeBody(const UBodySetup& Setup,FBody& Out,FString& Why);
void ReadMaterial(const UPhysicalMaterial& Native,FMaterial& Out);
bool EstimateInertia(FBody& Body,double Density,bool GivenCenter,bool GivenInertia,FString& Why);
TSharedPtr<FJsonObject> MaterialValues(const FMaterial& M);
bool ApplyMaterialFields(const FJsonObject& O,FMaterial& M,FString& Why);
bool ReadBodyParameters(const FJsonObject& O,const UBodySetup* Native,bool Dynamic,FBody& B,FString& Field,FString& Why,const UPhysicalMaterial* Instance=nullptr);
}
