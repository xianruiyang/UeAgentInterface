#include "Utilities/AuthoringCore/UeAgentDraftFieldRule.h"

#include "Utilities/AuthoringCore/UeAgentAuthoringReflectionDescriptors.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringTypeDescriptors.h"
#include "UObject/UnrealType.h"

namespace UE::UAI::AssetEdit
{
	TSharedRef<FJsonObject> ReflectedFieldRule(const FProperty& Property, const FJsonObject& Row, bool bEditable)
	{
		auto Rule = MakeShared<FJsonObject>();
		FString Kind;
		Row.TryGetStringField(TEXT("kind"), Kind);
		Rule->SetStringField(TEXT("type"), Kind.IsEmpty() ? Property.GetCPPType() : Kind);
		Rule->SetBoolField(TEXT("editable"), bEditable);
		if (const auto Value = Row.TryGetField(TEXT("value"))) Rule->SetField(TEXT("value"), Value);
		if (const UEnum* Enum = UeAgentAuthoringTypeDescriptors::GetPropertyEnum(&Property))
		{
			TArray<TSharedPtr<FJsonValue>> Choices;
			for (const auto& Name : UeAgentAuthoringTypeDescriptors::ReadEnumCandidateNames(Enum, &Property))
				Choices.Add(MakeShared<FJsonValueString>(Name));
			Rule->SetArrayField(TEXT("choices"), MoveTemp(Choices));
		}
		if (const auto* Array = CastField<FArrayProperty>(&Property))
		{
			auto Element = MakeShared<FJsonObject>();
			Element->SetStringField(TEXT("kind"), Array->Inner->GetCPPType());
			Rule->SetObjectField(TEXT("element_type"), Element);
		}
		TMap<FString,FString> Constraints;
		UeAgentAuthoringReflection::ReadConstraints(&Property, Constraints);
		if (const auto* Unit = Constraints.Find(TEXT("units"))) Rule->SetStringField(TEXT("unit"), *Unit);
		auto Range = MakeShared<FJsonObject>();
		if (const auto* Min = Constraints.Find(TEXT("clamp_min"))) Range->SetStringField(TEXT("min"), *Min);
		if (const auto* Max = Constraints.Find(TEXT("clamp_max"))) Range->SetStringField(TEXT("max"), *Max);
		if (!Range->Values.IsEmpty()) Rule->SetObjectField(TEXT("range"), Range);
		return Rule;
	}
}
