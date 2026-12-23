#pragma once

#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationValidation.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalDefinition.h"

namespace UE::UAI::BoneAuthoring::Relations
{
enum class EPattern : uint8 { Fit, Wrap, Interleave };
struct FSide
{
	FString Binding,Set,Region;
	Dynamics::FMemberSet Members;
	bool IsExternalObject() const {return Set.IsEmpty() && Region.IsEmpty();}
};
struct FRequest
{
	TArray<FString> Key;
	FSide Sides[2];
	EPattern Pattern = EPattern::Fit;
	bool Response = false;
	Input::FTimeWindow Range, Hold;
	TArray<TPair<int,FString>> Order;
	TMap<FString,double> Coverage;
};
bool Read(Source::FSourceValidator& V,const Source::FNode& Row,const Input::FTimeWindow& Window,TArray<FRequest>& Requests);
bool Describe(Source::FSourceValidator& V,const Source::FNode& Row,const Source::FPath& Key,const FString& Want,
	const FString& Text,bool Template,const Source::FObject& At,const Source::FObject& Out);
}
