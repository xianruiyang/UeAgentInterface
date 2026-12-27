#include "Core/HjsonWorkspace/UeAgentDraftServices.h"
#include "Core/ArtifactPublisher/UeAgentDraftPublication.h"
#include "Core/HjsonWorkspace/UeAgentWorkspaceFileProof.h"
#include "AssetToolsModule.h"
#include "Factories/Factory.h"
#include "IAssetTools.h"
#include "JsonUtils/JsonPointer.h"
#include "Misc/FileHelper.h"
#include "Utilities/UeAgentStructuredHjsonFormatter.h"

namespace UE::UAI::HjsonWorkspace
{
	static thread_local FScopedDraftFactories* ActiveMenu = nullptr;
	FScopedDraftFactories::FScopedDraftFactories() : Previous(ActiveMenu) { ActiveMenu = this; }
	FScopedDraftFactories::~FScopedDraftFactories() { ActiveMenu = Previous; }

	TArray<UFactory*> FScopedDraftFactories::Enumerate(IAssetTools& Tools)
	{
		if (!ActiveMenu) return Tools.GetNewAssetFactories();
		if (!ActiveMenu->Menu) ActiveMenu->Menu.Emplace(Tools.GetNewAssetFactories());
		return ActiveMenu->Menu.GetValue();
	}

	namespace
	{
		class FDraftServices final : public AssetEdit::IDraftServices
		{
		public:
			bool CreationMenu(const FString& Folder,TArray<TSharedPtr<FJsonObject>>& Choices,AssetEdit::FIssue& Issue) const override
			{
				auto& Assets=FAssetToolsModule::GetModule().Get();
				if (!Assets.AllPassWritableFolderFilter({Folder}))
				{ Issue={TEXT("folder_read_only"),TEXT("The native content browser does not allow creation in this folder.")}; return false; }
				TMap<FString,TArray<TPair<UFactory*,FText>>> Names;
				for (UFactory* Factory : FScopedDraftFactories::Enumerate(Assets))
					if (Factory && Factory->CanCreateNew() && Factory->ShouldShowInNewMenu() && Factory->GetSupportedClass())
					{
						const FText Display=Factory->GetDisplayName();
						auto& Group=Names.FindOrAdd(Display.ToString());
						if (!Group.ContainsByPredicate([Factory](const auto& Item){ return Item.Key==Factory; }))
							Group.Emplace(Factory,Display);
					}
				TArray<FString> Labels; Names.GetKeys(Labels); Labels.Sort();
				for (const auto& Label : Labels)
				{
					const auto& Factories=Names.FindChecked(Label);
					for (const auto& Entry : Factories)
					{
						const auto* Factory=Entry.Key;
						auto Item=MakeShared<FJsonObject>(),Create=MakeShared<FJsonObject>();
						Create->SetStringField(TEXT("type"),Label);
						if (Factories.Num()>1)
						{
							auto Select=MakeShared<FJsonObject>();
							Select->SetStringField(TEXT("factory"),Factory->GetClass()->GetPathName());
							Create->SetObjectField(TEXT("select"),Select);
						}
						Item->SetObjectField(TEXT("create"),Create);
						Item->SetStringField(TEXT("_kind"),Factory->GetSupportedClass()->GetName());
						Item->SetStringField(TEXT("_class_path"),Factory->GetSupportedClass()->GetPathName());
						const FString SourceLabel=Entry.Value.BuildSourceString();
						if (!SourceLabel.IsEmpty() && SourceLabel!=Label)
							Item->SetStringField(TEXT("_source_label"),SourceLabel);
						Item->SetStringField(TEXT("_factory"),Factory->GetClass()->GetPathName());
						Choices.Add(Item);
					}
				}
				return true;
			}
			bool ReadCandidate(const FString& Directory, const FString& File, FIoHash Accepted,
				TOptional<TArray<uint8>>& Changed, AssetEdit::FIssue& Issue, FIoHash* Digest) const override
			{
				using namespace HjsonWorkspace;
				struct FObservedFile { FWorkspaceFileProofPtr Proof; FIoHash Hash; };
				static TMap<FString,FObservedFile> Observed;
				const FString Path = Directory / File;
				Changed.Reset();
				auto* Previous = Observed.Find(Path);
				if (Previous && Previous->Hash == Accepted && Previous->Proof->IsCurrent()) { if (Digest) *Digest=Accepted; return true; }
				Observed.Remove(Path);
				auto Proof = TryBeginWorkspaceFileObservation(Path);
				TArray<uint8> Bytes;
				FWorkspaceReadPathScope Scope(Directory);
				bool bRead = Scope.IsAvailable() ? Scope.ObserveHandle(Path,[&](void* Handle) {
					return FWorkspaceReadPathScope::ReadBytes(Handle,Bytes);
				}) && Scope.IsCurrent() : !Scope.IsRejected() && FFileHelper::LoadFileToArray(Bytes,*Path);
				if (!bRead)
				{
					Issue = {TEXT("file_unavailable"), TEXT("The current editable file could not be observed.")};
					Issue.File = File;
					return false;
				}
				const FIoHash Actual = FIoHash::HashBuffer(Bytes.GetData(),Bytes.Num());
				if (Digest) *Digest=Actual;
				if (Proof && Proof->IsCurrent())
				{
					// The native proof index is weak. Retire this reader's strong
					// references when drafts are renamed or deleted and never read again.
					// Amortize the sweep over new observations; never reopen paths here.
					static int32 SinceSweep = 0;
					if (++SinceSweep >= FMath::Max(256, Observed.Num()))
					{
						SinceSweep = 0;
						for (auto It = Observed.CreateIterator(); It; ++It)
							if (!It.Value().Proof->IsLeasePending()) It.RemoveCurrent();
					}
					Observed.Add(Path, {MoveTemp(Proof), Actual});
				}
				if (Actual != Accepted) Changed.Emplace(MoveTemp(Bytes));
				return true;
			}
			bool Install(const FString& Directory, TArray<AssetEdit::FFileChange>& Changes, AssetEdit::FIssue& Issue) const override
			{
				return ArtifactPublisher::InstallDraftFiles(Directory, Changes, Issue);
			}

			bool Recover(const FString& Directory, AssetEdit::FIssue& Issue) const override
			{
				return ArtifactPublisher::RecoverDraftFiles(Directory, Issue);
			}

			bool Decode(const FString& Text, const FString& File, TSharedPtr<FJsonObject>& Out, AssetEdit::FIssue& Issue) const override
			{
				Contract::FDiagnostic Error;
				if (FUeAgentStructuredHjsonParser::ParseObject(Text, File, Out, Error)) return true;
				Issue = {Error.Code, Error.PublicMessage, {}, Error.Source.Line, Error.Source.Column};
				Issue.File = File;
				// Preserve the parser's address as well as its line and column.
				// A numeric token alone cannot distinguish an array from a named key.
				const FString& Pointer = Error.Source.JsonPath.IsEmpty() ? Error.SemanticPointer : Error.Source.JsonPath;
				if (Pointer.Len() > 1 && Pointer.StartsWith(TEXT("/")))
				{
					Pointer.Mid(1).ParseIntoArray(Issue.Key, TEXT("/"), false);
					for (FString& Part : Issue.Key) Part = UE::Json::FJsonPointer::UnescapePart(Part);
				}
				return false;
			}

			bool Encode(const TSharedRef<FJsonObject>& Object, FString& Text, AssetEdit::FIssue& Issue) const override
			{
				Contract::FDiagnostic Error;
				if (FUeAgentStructuredHjsonFormatter::TryWriteObject(Object, Text, Error)) return true;
				Issue = {Error.Code, Error.PublicMessage};
				return false;
			}
		};
	}
	const AssetEdit::IDraftServices& GetDraftServices()
	{
		static const FDraftServices Services;
		return Services;
	}
}
