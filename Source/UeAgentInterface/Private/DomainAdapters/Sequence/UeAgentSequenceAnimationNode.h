#pragma once

#include "DomainAdapters/Sequence/UeAgentSequenceAnimation.h"

namespace UE::UAI::DomainAdapters::Sequence::Animation
{
struct FNode
{
	FValue Value;
	TArray<FString> Key;

	FObject Object() const { return Value && Value->Type == EJson::Object ? Value->AsObject() : nullptr; }
	FNode At(const FString& Name) const
	{
		auto Path = Key;
		Path.Add(Name);
		return {Object() ? Object()->TryGetField(Name) : nullptr, MoveTemp(Path)};
	}
	FNode At(int32 Index) const
	{
		auto Path = Key;
		Path.Add(FString::FromInt(Index));
		return {Value->AsArray()[Index], MoveTemp(Path)};
	}
	bool Number() const { return Value && Value->Type == EJson::Number && FMath::IsFinite(Value->AsNumber()); }
	bool Text() const { return Value && Value->Type == EJson::String && !Value->AsString().IsEmpty(); }
	bool Null() const { return !Value || Value->Type == EJson::Null; }
	bool Named(std::initializer_list<const TCHAR*> Names) const
	{
		if (!Text()) return false;
		for (const auto* Name : Names) if (Value->AsString() == Name) return true;
		return false;
	}
};
bool ValidateModelFields(ULevelSequence& Sequence,const FNode& Node,std::initializer_list<const TCHAR*> Roles,AssetEdit::FIssue& Issue);
}
