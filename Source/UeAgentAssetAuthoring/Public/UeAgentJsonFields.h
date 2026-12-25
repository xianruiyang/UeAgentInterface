// Copyright Epic Games, Inc. All Rights Reserved.
#pragma once

#include "Dom/JsonObject.h"
#include <type_traits>
#include <utility>

// JSON object keys can be owned (5.6) or shared (5.9). Leave the engine's
// storage and ABI intact. Convert only when a consumer needs an owned key.
namespace UaiJson
{
	using FFields = decltype(FJsonObject::Values);
using FMember = std::remove_cvref_t<decltype(*std::declval<const FFields&>().CreateConstIterator())>;
using FKey = std::remove_cvref_t<decltype(std::declval<const FMember&>().Key)>;

	inline const FString& Name(const FString& Key) { return Key; }
#if defined(UE_JSONOBJECT_LEGACY_STRING_KEYS) && !UE_JSONOBJECT_LEGACY_STRING_KEYS
	inline FString Name(const UE::FSharedString& Key) { return FString(Key.Len(), *Key); }
#endif

	template <typename TKeys>
	inline int32 GetKeys(const FFields& Fields, TKeys& Keys)
	{
		Keys.Reset();
		Keys.Reserve(Fields.Num());
		for (const auto& Pair : Fields) Keys.Add(Name(Pair.Key));
		return Keys.Num();
	}

	// Match FJsonObject's heterogeneous lookup. Returning the slot preserves
	// the distinction between an absent field and an existing empty value.
	template <typename TFields>
	inline auto Find(TFields& Fields, FStringView Key)
	{
		return Fields.FindByHash(GetTypeHash(Key), Key);
	}

	inline TSharedPtr<FJsonValue> FindRef(const FFields& Fields, FStringView Key)
	{
		const auto* Slot = Find(Fields, Key);
		return Slot ? *Slot : nullptr;
	}

	template <typename TFields>
	inline auto& FindChecked(TFields& Fields, FStringView Key)
	{
		auto* Slot = Find(Fields, Key);
		check(Slot);
		return *Slot;
	}
}
