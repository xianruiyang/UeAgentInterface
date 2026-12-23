#pragma once

#include "Core/HjsonWorkspace/UeAgentHjsonWorkspace.h"

// Private selective/streaming views over the workspace grammar. Keep these
// short-lived parser contracts out of the general document and export API.
namespace UE::UAI::HjsonWorkspace
{
	/** Value-only consumers use the same grammar without retaining a source tree. */
	bool TryParseHjsonValue(const FString& Text, const FString& SourceUnit,
		TSharedPtr<FJsonValue>& OutValue, int32& RootLine, int32& RootColumn, FWorkspaceError& OutError);

	/** Same parser for a sealed formatter UTF-8 span. The caller must bind the
	 * span to that producer's actual bytes; this grants no current-file proof. */
	bool TryParseGeneratedHjsonSpan(const TArray<uint8>& Utf8, const FSourceProvenance& Span,
		FUeAgentResourceTracker& Resources, FHjsonDocumentPtr& OutDocument, FWorkspaceError& OutError,
		TFunctionRef<bool(const FString&, const FString&)>* IncludeSubtree = nullptr);
	/** Consume a generated fragment without exporting its temporary syntax.
	 * Successful metadata consumers do not need absolute line/column. The same
	 * parser resolves them only for an actual failure, preserving diagnostics. */
	bool TryConsumeGeneratedHjsonSpan(const TArray<uint8>& Utf8, const FSourceProvenance& Span,
		FUeAgentResourceTracker& Resources, TFunctionRef<bool(const FHjsonNode&, FWorkspaceError&)> Consumer,
		FWorkspaceError& OutError, TFunctionRef<bool(const FString&, const FString&)>* IncludeSubtree = nullptr);
	/** The same parser on already addressed bytes, preserving absolute byte
	 * provenance. A real failure may resolve missing line/column separately. */
	struct FHjsonFragmentConsumeTimes {
		double Decode = 0, Parse = 0, Retire = 0;
	};
	bool TryConsumeGeneratedHjsonFragment(TConstArrayView<uint8> Bytes, const FSourceProvenance& Span,
		FUeAgentResourceTracker& Resources, TFunctionRef<bool(const FHjsonNode&, FWorkspaceError&)> Consumer,
		FWorkspaceError& OutError, TFunctionRef<bool(const FString&, const FString&)>* IncludeSubtree = nullptr,
		FHjsonFragmentConsumeTimes* Times = nullptr);
	void RelocateGeneratedHjsonFragmentError(const TArray<uint8>& PrefixBytes, const FSourceProvenance& Span,
		FWorkspaceError& OutError);
	/** Same complete grammar/diagnostics, but materialize only selected
	 * descendants. The root is retained. This is deliberately not a complete
	 * Document or syntax-cache entry. Containing nodes keep their actual source
	 * spans; omitted values are read by the original span parser on demand. */
	bool TryParseHjsonSelectedNodes(const FString& Text, const FString& SourceUnit,
		FUeAgentResourceTracker& Resources, FHjsonNodePtr& OutRoot, FWorkspaceError& OutError,
		TFunctionRef<bool(const FString& Pointer, const FString& Key)> IncludeSubtree,
		const FHjsonOperationCheckpoint* Checkpoint = nullptr);

	// A synchronous projection of the same grammar. Selected scalar storage is
	// borrowed from this parse's input/token owner until ConsumeRoot returns. Selection
	// omits only that scalar's AST node; syntax/duplicates are still checked.
	// ConsumeRoot runs only after complete syntax success. Its failure is final.
	struct FHjsonParsedScalar
	{
		EHjsonNodeKind Kind;
		FStringView Text;
		FStringView Lexeme;
		bool bBoolean;
		int32 Line, Column;
		int64 ByteStart, ByteEnd;
		bool bBorrowedText = false, bBorrowedLexeme = false;
	};
	// The original grammar already knows the parent and member/array ordinal.
	// This synchronous view does not require a success-only concatenated path.
	struct FHjsonScalarLocation
	{
		FStringView ParentPointer, Key;
		int32 ArrayIndex = INDEX_NONE;
	};
	bool TryConsumeHjsonScalarProjection(const FString& Text, const FString& SourceUnit,
		FUeAgentResourceTracker& Resources,
		TFunctionRef<bool(const FHjsonScalarLocation&, const FHjsonParsedScalar&)> SelectScalar,
		TFunctionRef<bool(const FHjsonNode&, FWorkspaceError&)> ConsumeRoot,
		FWorkspaceError& OutError, const FHjsonOperationCheckpoint* Checkpoint = nullptr);

	/** Format a native JSON producer's value without intermediate author syntax.
	 * Unsupported native spellings are returned to the canonical parser for
	 * exactly its original validation, source location and failure semantics. */
	bool TryWriteReadableNativeObject(const TSharedRef<FJsonObject>& Object, const FString& SourceUnit,
		FUeAgentResourceTracker& Resources, TArray<uint8>& OutBytes, bool& bHandled, FWorkspaceError& OutError);
}
