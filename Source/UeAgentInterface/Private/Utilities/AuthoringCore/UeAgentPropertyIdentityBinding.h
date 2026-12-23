// Copyright Epic Games, Inc. All Rights Reserved.
#pragma once

#include "Utilities/AuthoringCore/UeAgentAuthoringIdentity.h"

namespace UeAgentAuthoringIdentity
{
	/** Synchronous native property enumeration. Only property_path varies; the
	 * first real field binds the registered grammar and exact normalized inputs. */
	class FPropertyIdentityBinding final
	{
	public:
		FPropertyIdentityBinding(const FString& InModel, const FString& InKind,
			TConstArrayView<TPair<FStringView, FStringView>> Inputs);
		bool Build(const FString& PropertyPath, FCanonicalIdentity& Out, FDiagnostic& Error);

	private:
		FString Model, Kind, Prefix, Suffix;
		TArray<TPair<FString, FString>, TInlineAllocator<8>> Fixed;
		TOptional<FCanonicalIdentity> Bound;
		bool bTrim = true, bLower = false;
	};
}

namespace UeAgentAuthoringTargetLocator
{
	UeAgentAuthoringIdentity::FPropertyIdentityBinding BindNativeObjectProperties(const FString& OwnerPath);
}
