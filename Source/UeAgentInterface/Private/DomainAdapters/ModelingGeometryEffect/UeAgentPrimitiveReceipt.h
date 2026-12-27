#pragma once

#include "CoreMinimal.h"

namespace UE::UAI::DomainAdapters::ModelingGeometryEffect
{
	// The native mutation and its command run synchronously on the game thread.
	// Keep the UE object name separate from the logical request label and the
	// canonical verification identity. Nested invocations get their own output.
	class FScopedPrimitiveReceipt
	{
	public:
		FScopedPrimitiveReceipt() : Scope(Current, this) {}
		FScopedPrimitiveReceipt(const FScopedPrimitiveReceipt&) = delete;
		FScopedPrimitiveReceipt& operator=(const FScopedPrimitiveReceipt&) = delete;

		static void Created(const UObject& Actor)
		{
			if (Current) Current->ActorRef = Actor.GetPathName();
		}
		const FString& GetActorRef() const { return ActorRef; }

	private:
		inline static thread_local FScopedPrimitiveReceipt* Current = nullptr;
		FString ActorRef;
		TGuardValue<FScopedPrimitiveReceipt*> Scope;
	};
}
