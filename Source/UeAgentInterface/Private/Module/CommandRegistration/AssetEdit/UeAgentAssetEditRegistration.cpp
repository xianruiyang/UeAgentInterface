#include "Module/CommandRegistration/Active/UeAgentActiveCommandComposition.h"

#include "Core/Contract/UeAgentCommandJson.h"
#include "Core/HjsonWorkspace/UeAgentDraftServices.h"
#include "UeAgentAssetEdit.h"
#include "JsonUtils/JsonPointer.h"
#include "Module/CommandRegistration/AssetEdit/UeAgentAssetEditReceipt.h"
#include "Utilities/UeAgentEditorCPUThrottleScope.h"

namespace UE::UAI::Module::CommandRegistration::AssetEditCommands
{
	using namespace Active;
	using namespace CommandContract;
	using namespace CommandEdge;

	FUeAgentCommandResult Receipt(const FUeAgentCommandRequest& Request,TSharedRef<FJsonObject> Result)
	{
		Contract::FDiagnostic Error;
		FString Payload;
		if (Json::TryCanonicalize(Result, Payload, Error))
		{

			FString Status;
			Result->TryGetStringField(TEXT("status"), Status);
			if (Status != TEXT("rejected") && Status != TEXT("incomplete"))
				return FUeAgentCommandResult::Success(Request, MoveTemp(Payload));
			const TArray<TSharedPtr<FJsonValue>>* Issues = nullptr;
			Result->TryGetArrayField(TEXT("issues"), Issues);
			for (const TCHAR* ScopeName : {TEXT("content"), TEXT("preview")})
			{
				if (Issues && !Issues->IsEmpty()) break;
				const TSharedPtr<FJsonObject>* Scoped = nullptr;
				if (Result->TryGetObjectField(ScopeName, Scoped))
					(*Scoped)->TryGetArrayField(TEXT("issues"), Issues);
			}
			if (Issues && !Issues->IsEmpty())
			{
				const auto First = (*Issues)[0]->AsObject();
				FString Code, Message;
				First->TryGetStringField(TEXT("code"), Code);
				First->TryGetStringField(TEXT("message"), Message);
				if (Code.IsEmpty()) Code = TEXT("asset_edit_issue");
				if (Message.IsEmpty()) Message = TEXT("Asset application did not complete. Inspect the issue address and asset state in the receipt.");
				Error = Contract::FDiagnostic::Failure(Code, Message);
				First->TryGetStringField(TEXT("fix"), Error.RecoveryAction);
				const auto Fact = [&](const TCHAR* Name, const TCHAR* TypeName) -> TSharedPtr<FJsonValue>
				{
					if (const auto Value=First->TryGetField(Name)) return Value;
					const auto TypeNameValue=First->TryGetField(TypeName);
					if (!TypeNameValue) return nullptr;
					auto Type=MakeShared<FJsonObject>();
					Type->SetField(TEXT("type"),TypeNameValue);
					return MakeShared<FJsonValueObject>(Type);
				};
				Error.ExpectedValue = Fact(TEXT("expected"), TEXT("expected_type"));
				Error.ActualValue = Fact(TEXT("actual"), TEXT("actual_type"));
				Error.CandidateChoices = First->TryGetField(TEXT("choices"));
				if (!Error.ExpectedValue) Error.ExpectedValue = First->TryGetField(TEXT("options"));
				First->TryGetBoolField(TEXT("retry_safe"), Error.bRetrySafe);
				// SDK callers often use raise_for_error() without inspecting the
				// full receipt. Carry the same first business address on both paths.
				const TSharedPtr<FJsonObject>* At = nullptr;
				if (First->TryGetObjectField(TEXT("at"), At))
				{
					(*At)->TryGetStringField(TEXT("file"), Error.Source.SourceFile);
					const TArray<TSharedPtr<FJsonValue>>* Key = nullptr;
					if ((*At)->TryGetArrayField(TEXT("key"), Key))
						for (const auto& Part : *Key)
						{
							const FString Name = Part->Type == EJson::Number
								? FString::FromInt(static_cast<int32>(Part->AsNumber())) : Part->AsString();
							Error.Source.JsonPath += TEXT("/") + UE::Json::FJsonPointer::EscapePart(Name);
						}
				}
				First->TryGetNumberField(TEXT("line"), Error.Source.Line);
				First->TryGetNumberField(TEXT("column"), Error.Source.Column);
			}
			else Error = Contract::FDiagnostic::Failure(TEXT("asset_edit_incomplete"), TEXT("Check the recorded native status for each selected draft."));
			Error.TerminalStatus = Status;
			return FUeAgentCommandResult::Failure(Request, MoveTemp(Payload), MoveTemp(Error));
		}
		if (Error.IsEmpty())
			Error = Contract::FDiagnostic::Failure(TEXT("asset_edit_receipt_invalid"), TEXT("The application result could not be serialized. Reopen the selected assets before retrying."));
		return FUeAgentCommandResult::Failure(Request,TEXT("{}"),MoveTemp(Error));
	}

	namespace
	{
		const FString Owner = TEXT("asset-edit");

		FUeAgentCommandDeclaration Declaration(const FString& Method)
		{
			FUeAgentCommandDeclaration Out;
			Out.CommandId = TEXT("asset.") + Method;
			Out.PythonNamespace = TEXT("asset");
			Out.PythonFunction = Method;
			Out.ContractVersion = 1;
			Out.PublicOwner = Owner;
			Out.Availability = EUeAgentCommandAvailability::Enabled;
			Out.StateLayers = {TEXT("editor_state")};
			Out.Errors = {{TEXT("asset_edit_unavailable"), TEXT("The selected asset edit operation could not run in this context.")}};
			Out.Purpose.Target = TEXT("An Unreal asset or its editable HJSON draft.");
			Out.Purpose.Preconditions = {TEXT("Connect to the project's Unreal Editor.")};
			Out.Purpose.FailureGuidance = TEXT("Inspect issues and return to the reported draft file and key.");
			Out.Purpose.Keywords = {TEXT("asset"), TEXT("draft"), TEXT("HJSON")};
			Out.Purpose.RelatedFlows = {TEXT("asset.find"), TEXT("asset.open"), TEXT("asset.apply")};
			const bool bFind = Method == TEXT("find");
			const bool bOpen = Method == TEXT("open");
			if (bFind || bOpen)
				Out.InputFields.Add({TEXT("at"), TEXT("any"), bOpen, false, bOpen
					? TEXT("An asset path, draft directory, or a location with root, file and key.")
					: TEXT("Asset, draft, {folder}, or {root,key}. Omit file for the entry document. Specify file for a child.")});
			if (bFind)
			{
				Out.Purpose.Summary = TEXT("Find editable asset locations, creation candidates or field rules.");
				Out.Purpose.ParameterGuidance = TEXT("Use at.folder for factories or select an insertion collection. For several candidates in one location use want=addable and where.names=[name,{name,select},...]. Rows follow request order. Use each entry as supplied. Blueprint templates also describe input/output pins and connect-only inputs.");
				Out.Purpose.ResultGuidance = TEXT("Reuse create, at, or into and entry directly.");
				Out.Purpose.SideEffectGuidance = TEXT("Reads the selected source.");
				Out.Purpose.MinimumExample = TEXT("client.asset.find(at={'folder': '/Game'}, want='addable', text='Input Action')");
				Out.Purpose.Synonyms = {TEXT("find asset")};
				Out.InputFields.Append({
					{TEXT("want"), TEXT("string"), false, false, TEXT("existing, addable, relations or rules.")},
					{TEXT("text"), TEXT("string"), false, false, TEXT("Name or keyword to find.")},
					{TEXT("where"), TEXT("object"), false, false, TEXT("Filter by kind, category or links. For folder creation, kind matches a class name, class path or create.type. Use names for a batch.")},
					{TEXT("source"), TEXT("string"), false, false, TEXT("ue or draft.")},
					{TEXT("template"), TEXT("boolean"), false, false, TEXT("Return a writable candidate fragment.")},
					{TEXT("select"), TEXT("object"), false, false, TEXT("Readable selection returned by a prior query.")},
					{TEXT("page"), TEXT("integer"), false, false, TEXT("Result page, starting at one.")}
				});
				Out.ResultFields = {{TEXT("items"), TEXT("array"), false, false, TEXT("Locations or reusable creation selections.")},
					{TEXT("rule"), TEXT("object"), false, false, TEXT("Native field rule and allowed values.")},
					{TEXT("miss"), TEXT("object"), false, false, TEXT("Why a result page is empty and available scope choices.")}};
			}
			else if (bOpen)
			{
				Out.SideEffect = EUeAgentCommandSideEffect::ExternalState;
				Out.InputFields.Add({TEXT("create"), TEXT("object"), false, false, TEXT("The type and choices returned by asset.find.")});
				Out.InputFields.Add({TEXT("profile_id"), TEXT("string"), false, false, TEXT("Optional draft profile. Levels support scene_editing for placed actors and components; llm_authoring is the default.")});
				Out.ResultFields = {{TEXT("draft"), TEXT("string"), false, false, TEXT("Absolute editable directory.")},
					{TEXT("file"), TEXT("string"), false, false, TEXT("Relative business file.")},
					{TEXT("key"), TEXT("array"), false, false, TEXT("Selected member within the file.")}};
				Out.Purpose.Summary = TEXT("Open a complete editable HJSON draft for an existing or new asset.");
				Out.Purpose.ParameterGuidance = TEXT("Pass an asset path or selected location. Supply create to start a new asset.");
				Out.Purpose.ResultGuidance = TEXT("Edit the returned file. Pass its draft directory to asset.apply for the full change, or its absolute business file path for a scoped change on a saved document asset.");
				Out.Purpose.SideEffectGuidance = TEXT("Publishes local editable files. The target package is created only by apply.");
				Out.Purpose.MinimumExample = TEXT("client.asset.open('/Game/Input/IA_Jump', create={'type': 'Input Action'})");
				Out.Purpose.Synonyms = {TEXT("open asset draft")};
			}
			else
			{
				Out.SideEffect = EUeAgentCommandSideEffect::AssetState;
				Out.InputFields = {{TEXT("drafts"), TEXT("array"), true, false, TEXT("Absolute draft directories, or registered business file paths within a saved asset's document workspace.")},
					{TEXT("mode"), TEXT("string"), false, false, TEXT("commit or check.")},
					{TEXT("scope"), TEXT("string"), false, false, TEXT("content, preview or both.")},
					{TEXT("resolve"), TEXT("array"), false, false, TEXT("Per-location acknowledged conflict values.")}};
				Out.ResultFields = {{TEXT("status"), TEXT("string"), true, false, TEXT("checked, unchanged, applied, rejected or incomplete.")}};
				Out.ResultFields.Add({TEXT("effects"), TEXT("array"), false, false, TEXT("Expected or saved field activation, value and source where conditional.")});
				Out.ResultFields.Add({TEXT("readback"), TEXT("array"), false, false, TEXT("Saved asset state, observed edit samples and native status when available.")});
				Out.ResultFields.Add({TEXT("warnings"), TEXT("array"), false, false, TEXT("Pending refresh and post-write issues.")});
				Out.Purpose.Summary = TEXT("Check or commit the selected asset drafts through their native editors.");
				Out.Purpose.ParameterGuidance = TEXT("Pass draft directories for the complete change. For scoped content edits on saved document assets, pass one or more business file paths. Set mode to check for preflight.");
				Out.Purpose.ResultGuidance = TEXT("Read status and any issues, warnings or per-asset outcomes.");
				Out.Purpose.SideEffectGuidance = TEXT("Commit applies native operations and saves affected packages.");
				Out.Purpose.MinimumExample = TEXT("client.asset.apply([draft], mode='check')");
				Out.Purpose.Synonyms = {TEXT("commit asset draft")};
			}
			Out.ResultFields.Add({TEXT("issues"), TEXT("array"), false, false, TEXT("Diagnostics with readable locations.")});
			return Out;
		}

		class FHandler final : public IUeAgentExactCommandHandler
		{
		public:
			explicit FHandler(const FString& Method) : Id(TEXT("asset.") + Method),
				Scope(Method == TEXT("find") ? TEXT("uai:query") : Method == TEXT("open") ? TEXT("uai:export") : TEXT("uai:operate")) {}
			const FString& GetCommandId() const override { return Id; }
			const FString& GetPublicOwner() const override { return Owner; }
			FUeAgentCommandResult Submit(const FUeAgentCommandRequest& Request, const Contract::FUeAgentCallerContext& Caller,
				const TSharedRef<Contract::IUeAgentCancellationSignal>& Cancellation) override
			{
				Contract::FDiagnostic Error;
				TSharedPtr<FJsonObject> Params;
				const double Start=FPlatformTime::Seconds();
				if (!Caller.IsValid() || !Caller.GetAuthorityScopes().Contains(Scope))
					Error = Contract::FDiagnostic::Failure(TEXT("asset_edit_unavailable"), TEXT("The selected operation requires ") + Scope);
				else if (!IsInGameThread() || Cancellation->IsCancelled())
					Error = Contract::FDiagnostic::Failure(TEXT("asset_edit_unavailable"), TEXT("The request must run on the editor game thread and remain active."));
				else if (Json::TryParseObject(Request.GetParamsJson(), Params, Error))
				{
					const auto& Codec=HjsonWorkspace::GetDraftServices();
					HjsonWorkspace::FScopedDraftFactories Factories;
					const double Parsed=FPlatformTime::Seconds();
					auto Result = AssetEdit::Execute(FName(*Id), *Params, Codec);
					UE_LOG(LogTemp,Display,TEXT("Asset edit dispatch command=%s parse_s=%.6f handler_s=%.6f"),*Id,Parsed-Start,FPlatformTime::Seconds()-Parsed);
					auto Reply = Receipt(Request,MoveTemp(Result));
					// Subsequent draft reads often depend on this reply. Keep the
					// normal editor ticker responsive for the next local round trip
					// without holding a workspace or changing performance settings.
					using EditorRuntime::FScopedCPUThrottleExemption;
					FScopedCPUThrottleExemption::BridgeTicks(MakeShared<FScopedCPUThrottleExemption>(), .125);
					return Reply;
				}
				return FUeAgentCommandResult::Failure(Request, TEXT("{}"), MoveTemp(Error));
			}
		private:
			FString Id;
			FString Scope;
		};

		class FContribution final : public IUeAgentActiveCommandContribution
		{
		public:
			const FString& GetContributionId() const override { return Owner; }
			void CollectDeclarations(TArray<FUeAgentCommandDeclaration>& Out) const override
			{
				for (const TCHAR* Method : {TEXT("find"), TEXT("open"), TEXT("apply")}) Out.Add(Declaration(Method));
			}
			bool CreateHandlers(TSharedRef<const CommandRegistry::FUeAgentImmutableCommandRegistry>,
				TArray<TSharedRef<IUeAgentExactCommandHandler>>& Out, Contract::FDiagnostic& Error) const override
			{
				for (const TCHAR* Method : {TEXT("find"), TEXT("open"), TEXT("apply")}) Out.Add(MakeShared<FHandler>(Method));
				Error.Reset();
				return true;
			}
		};

		const FUeAgentActiveCommandContributionFactoryRegistration Registration(TEXT("asset-edit"),
			[](TSharedPtr<IUeAgentActiveCommandContribution>& Out, Contract::FDiagnostic& Error)
			{
				Out = MakeShared<FContribution>();
				Error.Reset();
				return true;
			});
	}
}
