#include "AssetEditDocuments.h"
#include "HAL/FileManager.h"
#include "Misc/Paths.h"
#include "UeAgentJsonFields.h"
#include "AssetEditMerge.h"

namespace UE::UAI::AssetEdit
{
	namespace
	{
		using FValue = TSharedPtr<FJsonValue>;

		FValue AcknowledgeSaved(const FValue& Opened,const FValue& Authored,const FValue& Intent,const FValue& Current)
		{
			if (!Intent || !Authored) return Opened;
			if (SameDocumentValue(Current,Intent)) return Current;
			if (SameDocumentValue(Authored,Intent)) return Authored;
			if (!Opened || Opened->Type!=EJson::Object || Authored->Type!=EJson::Object || Intent->Type!=EJson::Object) return Opened;
			auto Base=MakeShared<FJsonObject>(*Opened->AsObject());
			for (const auto& P : Intent->AsObject()->Values)
			{
				const auto Native=Current && Current->Type==EJson::Object ? Current->AsObject()->TryGetField(P.Key) : nullptr;
				auto Accepted=AcknowledgeSaved(Base->TryGetField(P.Key),Authored->AsObject()->TryGetField(P.Key),P.Value,Native);
				if (Accepted) Base->SetField(P.Key,Accepted);
			}
			return MakeShared<FJsonValueObject>(Base);
		}
		bool Collect(const FString& File,TArray<FString>& Key,const FValue& Opened,const FValue& Desired,
			const TSharedPtr<FJsonObject>& Bindings,TArray<FDocumentEdit>& Out,FIssue& Issue)
		{
			// Object fields are visited below. A deep comparison here re-walks the
			// same descendants at every level on the way to a changed leaf.
			if (Opened == Desired) return true;
			const bool bObjects = Opened && Opened->Type == EJson::Object && Desired && Desired->Type == EJson::Object;
			// Both the expanded and compact reflection records represent one
			// editable value. Do not split structs into implementation subfields.
			if (bObjects && Key.Num() >= 3 && Key[Key.Num()-3] == TEXT("properties")
				&& Opened->AsObject()->HasField(TEXT("value"))
				&& (Opened->AsObject()->HasField(TEXT("kind")) || Opened->AsObject()->HasField(TEXT("type"))))
			{
				const auto Before = Opened->AsObject(), After = Desired->AsObject();
				for (const auto& Field : After->Values)
					if (Field.Key != TEXT("value") && !SameDocumentValue(Before->TryGetField(Field.Key),Field.Value))
					{
						Issue = {TEXT("immutable_field"),TEXT("A native field declaration cannot be changed."),Key};
						Issue.File=File;
						Issue.Key.Add(UaiJson::Name(Field.Key));
						DescribeInvalidField(Issue, Field.Value, Before->TryGetField(Field.Key));
						return false;
					}
				const auto Value = After->TryGetField(TEXT("value"));
				if (!Value || SameDocumentValue(Before->TryGetField(TEXT("value")),Value)) return true;
				if (Before->HasField(TEXT("editable")) && !Before->GetBoolField(TEXT("editable")))
				{
					Issue={TEXT("read_only_field"),TEXT("The selected native field is read-only."),Key};
					Issue.File=File;
					Issue.Key.Add(TEXT("value"));
					DescribeInvalidField(Issue, Value, Before->TryGetField(TEXT("value")));
					return false;
				}
				Key.Add(TEXT("value"));
				Out.Add({File,Key,Before->TryGetField(TEXT("value")),Value,nullptr,Bindings});
				Key.Pop(EAllowShrinking::No);
				return true;
			}
			const bool bStateValue = Key.Num()>=2 && Key[Key.Num()-2]==TEXT("state");
			const bool bRecipe=Key.Num()>=2 && Key.Last()==TEXT("recipe") && Key[Key.Num()-2]==TEXT("geometry");
			const bool bInputSource=Key.Num()>=3 && Key.Last()==TEXT("from") && Key[Key.Num()-3]==TEXT("inputs");
			if (!bObjects || bStateValue || bRecipe || bInputSource || Desired->AsObject()->HasField(TEXT("$delete")))
			{
				if (SameDocumentValue(Opened, Desired)) return true;
				Out.Add({File,Key,Opened,Desired,nullptr,Bindings});
				return true;
			}
			for (const auto& Field : Desired->AsObject()->Values)
			{
				Key.Add(UaiJson::Name(Field.Key));
				if (!Collect(File,Key,Opened->AsObject()->TryGetField(Field.Key),Field.Value,Bindings,Out,Issue)) return false;
				Key.Pop(EAllowShrinking::No);
			}
			return true;
		}
	}

	bool GatherDeclaredChildren(FDraft& Draft,const IRootProvider& Provider,const IDraftServices& Services,
		TMap<FString,FEditedDocument>& Documents,FIssue& Issue,const FString* Selection)
	{
		const auto* Entry=Provider.ShardedEntry();
		if (!Entry) return true;
		auto* Declaration=Documents.Find(Entry);
		if (!Declaration || !Declaration->Authored || !Declaration->Opened) return true;
		TMap<FString,TSharedPtr<FJsonObject>> Requested;
		if (!Provider.DeclaredChildren(*Declaration->Opened,*Declaration->Authored,Requested,Issue)) return false;
		const auto Bound=Draft.Baseline->GetObjectField(TEXT("documents"));
		for (const auto& Pair:Requested)
		{
			const auto& File=Pair.Key;
			if (Selection && *Selection!=File) continue;
			if (Bound->HasField(File) || Documents.Contains(File) || File.IsEmpty() || File.Contains(TEXT(".."))
				|| !FPaths::IsRelative(File) || !File.EndsWith(TEXT(".hjson")) || !Pair.Value)
			{
				Issue={TEXT("ambiguous_shard"),TEXT("Choose an unused relative document name for the declared member.")};
				Issue.File=File;
				return false;
			}
			FEditedDocument Doc;
			Doc.Opened=Pair.Value;
			Doc.bNew=true;
			if (IFileManager::Get().FileExists(*(Draft.Directory/File)))
			{
				TOptional<TArray<uint8>> Author;
				if (!Services.ReadCandidate(Draft.Directory,File,FIoHash{},Author,Issue)) return false;
				if (!Author) {Issue={TEXT("draft_source_changed"),TEXT("The declared file changed during reading.")};Issue.File=File;return false;}
				Doc.AuthorBytes=MoveTemp(Author.GetValue());
				if (!DecodeEditedDocument(Doc,File,Services,Issue)) {Issue.File=File;return false;}
			}
			else Doc.Authored=MakeShared<FJsonObject>(*Doc.Opened);
			Documents.Add(File,MoveTemp(Doc));
		}
		return true;
	}

	static bool SelectDocumentIntents(FDraft& Draft,const IRootProvider& Provider,const IDraftServices& Services,
		const FJsonObject& Request,FDocumentPlan& Plan,TArray<FDocumentEdit>& Effective,FIssue& Issue)
	{
	if (!ReadEditedDocuments(Draft,Services,Plan.Documents,Issue,Plan.SelectedFiles.IsEmpty() ? nullptr : &Plan.SelectedFiles)) return false;
		if (!GatherDeclaredChildren(Draft,Provider,Services,Plan.Documents,Issue)) return false;
		for (const auto& Pair : Plan.Documents)
		{
			TArray<FString> Key;
			if (!Collect(Pair.Key,Key,MakeShared<FJsonValueObject>(Pair.Value.Opened),MakeShared<FJsonValueObject>(Pair.Value.Authored),
				Pair.Value.Bindings,Plan.Edits,Issue)) return false;
		}
		UE_LOG(LogTemp,Display,TEXT("Asset edit document plan selected_documents=%d edit_candidates=%d"),Plan.Documents.Num(),Plan.Edits.Num());
		if (Plan.Edits.IsEmpty()) return true;
		FTarget Previous=Draft.Target;
		if (!ObserveSourcePackages(Previous,Services,Draft.Target.ChangedSourcePackages,Issue)) return false;
		if (!Provider.ObserveEdits(Draft.Target,Plan.Edits,Issue)) return false;
		for (auto& Edit : Plan.Edits)
		{
			Draft.MergeFile=Edit.File;
			const TSharedPtr<FJsonObject>* Saved=nullptr;
			if (Draft.SavedIntent && Draft.SavedIntent->TryGetObjectField(Edit.File,Saved))
				Edit.Opened=AcknowledgeSaved(Edit.Opened,Edit.Desired,ReadDraftValue(*Saved,Edit.Key),Edit.Current);
			TArray<FIssue> Issues;
			auto Requested=ReconcileDocumentValue(Draft,&Request,Edit,Issues);
			if (!Issues.IsEmpty()) { Issue=MoveTemp(Issues[0]); return false; }
			if (SameDocumentValue(Requested,Edit.Current)) continue;
			Edit.Desired=Requested;
			Effective.Add(Edit);
		}
		return true;
	}

	bool PlanDocuments(FDraft& Draft,const IRootProvider& Provider,const IDraftServices& Services,
		const FJsonObject& Request,FDocumentPlan& Plan,TUniquePtr<IPreparedWrite>& Write,FIssue& Issue)
	{
		TArray<FDocumentEdit> Effective;
		if (!SelectDocumentIntents(Draft,Provider,Services,Request,Plan,Effective,Issue)) return false;
		if (!Draft.Target.Create && Effective.IsEmpty()) return Provider.PrepareRelated(Draft.Target,Plan.SelectedFiles,Write,Issue);
		if (!Provider.PrepareEdits(Draft.Target,Effective,Write,Issue))
		{
			LocateEditError(Issue, Effective);
			return false;
		}
		for (const auto& Edit : Effective) Plan.Feedback.Select(Edit.File, Edit.Key);
		return true;
	}

	bool IsAssetDraftDirectory(const FString& Directory)
	{
		FString Full;
		return TryResolveDraftPath(Directory, Full);
	}

	bool ReadDocumentIntents(const FString& Directory,const FString& Package,const IRootProvider& Provider,
		const IDraftServices& Services,FTarget& Target,TArray<FDocumentEdit>& Edits,FIssue& Issue)
	{
		FDraft Draft;
		if (!ReadDraft(Directory,Draft,Services,Issue)) return false;
		if (Draft.Provider!=Provider.TypeId() || Draft.Target.Package!=Package)
		{ Issue={TEXT("draft_world_mismatch"),TEXT("Select the draft bound to the requested asset.")}; return false; }
		FDocumentPlan Plan;
		FJsonObject Request;
		if (!SelectDocumentIntents(Draft,Provider,Services,Request,Plan,Edits,Issue)) return false;
		Target=MoveTemp(Draft.Target);
		return true;
	}

	bool ReadLocalInputs(const FString& Directory,const FString& File,TArray<FDocumentEdit>& Inputs,const IDraftServices& Services,FIssue& Issue)
	{
		FDraft Draft;
		if (!ReadDraft(Directory,Draft,Services,Issue)) return false;
		TMap<FString,FEditedDocument> Docs;
		TSet<FString> Selected{File};
		if (!ReadEditedDocuments(Draft,Services,Docs,Issue,&Selected)) return false;
		const auto* Doc=Docs.Find(File);
		if (!Doc) { Issue={TEXT("unbound_input"),TEXT("The operation input document is unavailable.")}; Issue.File=File; return false; }
		for (auto& Input : Inputs)
		{
			Input.Opened=ReadDraftValue(Doc->Opened,Input.Key); Input.Desired=ReadDraftValue(Doc->Authored,Input.Key);
		}
		Inputs.RemoveAll([](const FDocumentEdit& E){return !E.Desired || SameDocumentValue(E.Opened,E.Desired);});
		return true;
	}

	TSharedRef<FJsonObject> DocumentIntent(const FDocumentPlan& Plan)
	{
		auto Out=MakeShared<FJsonObject>();
		for (const auto& Edit : Plan.Edits)
		{
			const TSharedPtr<FJsonObject>* Old = nullptr;
			auto Doc=Out->TryGetObjectField(Edit.File,Old) ? *Old : MakeShared<FJsonObject>();
			WriteDraftValue(Doc,Edit.Key,Edit.Desired);
			Out->SetObjectField(Edit.File,Doc);
		}
		return Out;
	}

	bool UpdateDocuments(FDraft& Draft,const IRootProvider& Provider,const IDraftServices& Services,
		FDocumentPlan& Plan,TArray<FIssue>& Conflicts,FIssue& Issue,bool bAfterCommit)
	{
		const double Begin=FPlatformTime::Seconds();
		if (bAfterCommit && Plan.SelectedFiles.IsEmpty())
		{
			TSet<FString> Packages;
			if (!ObserveSourcePackages(Draft.Target,Services,Packages,Issue) ||
				!Provider.ChangesSince(Draft.Target,Draft.Directory,Packages,Plan.Edits,Issue)) return false;
		}
		if (!Plan.Edits.IsEmpty() && !Provider.ObserveAffected(Draft.Target,Plan.Edits,Issue)) return false;
		if (bAfterCommit) Plan.Feedback.Observe(Plan.Edits, Plan.Documents);
		const double Observed=FPlatformTime::Seconds();
		TSet<FString> Extra;
		for (const auto& E : Plan.Edits) if (!Plan.Documents.Contains(E.File)) Extra.Add(E.File);
		if (!Extra.IsEmpty() && !ReadEditedDocuments(Draft,Services,Plan.Documents,Issue,&Extra)) return false;
		// A sync still observes the actual native document and validates
		// the machine file. Reuse the clean receipt only for unchanged
		// top-level values. Any write, deletion or changed binding takes
		// the usual independent HJSON decode and three-way merge.
		for (auto& Pair : Plan.Documents)
		{
			auto& Doc=Pair.Value;
			if (!Doc.bCleanBytes) continue;
			FJsonObject Current;
			bool Same=true;
			for (const auto& Edit : Plan.Edits) if (Edit.File==Pair.Key)
			{
				if (Edit.Key.Num()!=1 || !Edit.Current || !Edit.Replaced.IsEmpty() || Edit.Key[0]==TEXT("levels") ||
					Current.HasField(Edit.Key[0]) || Doc.Bindings.IsValid()!=Edit.Bindings.IsValid() ||
					(Doc.Bindings && !SameDocumentValue(FJsonValueObject(Doc.Bindings),FJsonValueObject(Edit.Bindings))))
				{ Same=false; break; }
				Current.SetField(Edit.Key[0],Edit.Current);
			}
			if (!CompareCleanOpening(Doc,Pair.Key,Current,Same,Issue)) return false;
			if (!Same && !DecodeEditedDocument(Doc,Pair.Key,Services,Issue)) return false;
		}
		for (auto& Edit : Plan.Edits)
		{
			auto* Doc=Plan.Documents.Find(Edit.File);
			if (Doc && Doc->bCleanBytes)
			{
				// The complete key set, typed values and bindings were compared
				// above. Keep the validated original shard and its representation.
				continue;
			}
			if (Doc && Edit.Key.IsEmpty() && !Edit.Current)
		{
			if (!SameDocumentValue(FJsonValueObject(Doc->Opened),FJsonValueObject(Doc->Authored)))
			{
				FIssue Conflict{TEXT("document_removed"),TEXT("The native owner was removed while this document has local edits.")};
				Conflict.File=Edit.File; Conflicts.Add(MoveTemp(Conflict));
			}
			else Doc->bRetire=true;
			continue;
		}
			if (Doc && Doc->bNew && Edit.Current)
				Draft.Baseline->GetObjectField(TEXT("documents"))->SetBoolField(Edit.File,true);
			if (!Doc && Edit.Current && !Edit.Key.IsEmpty())
			{
				FEditedDocument Added;
				Added.Opened=MakeShared<FJsonObject>(); Added.Authored=MakeShared<FJsonObject>(); Added.bNew=true;
				Doc=&Plan.Documents.Add(Edit.File,MoveTemp(Added));
				Draft.Baseline->GetObjectField(TEXT("documents"))->SetBoolField(Edit.File,true);
			}
			if (!Doc || Edit.Key.IsEmpty()) { Issue={TEXT("document_unobserved"),TEXT("A changed native owner has no observed document.")}; Issue.File=Edit.File; return false; }
			auto Opened=ReadDraftValue(Doc->Opened,Edit.Key), Desired=ReadDraftValue(Doc->Authored,Edit.Key);
			bool bReplacedIntent=false;
			for (const auto& Replaced : Edit.Replaced)
			{
				const auto Was=ReadDraftValue(Doc->Opened,Replaced), Local=ReadDraftValue(Doc->Authored,Replaced);
				if (!Was || !Local || SameDocumentValue(Was,Local)) continue;
				FIssue Conflict{TEXT("member_replaced"),TEXT("The draft edits a component whose native instance has been replaced."),Replaced};
				Conflict.File=Edit.File; Conflict.Opened=Was; Conflict.Desired=Local;
				Conflicts.Add(MoveTemp(Conflict));
				bReplacedIntent=true;
			}
			if (bReplacedIntent)
			{
				if (Edit.Bindings && Doc->Bindings && !Edit.Key.IsEmpty())
					if (auto Previous=Doc->Bindings->TryGetField(Edit.Key.Last())) Edit.Bindings->SetField(Edit.Key.Last(),Previous);
				continue;
			}
			const TSharedPtr<FJsonObject>* Saved=nullptr;
			if (Draft.SavedIntent && Draft.SavedIntent->TryGetObjectField(Edit.File,Saved))
				Opened=AcknowledgeSaved(Opened,Desired,ReadDraftValue(*Saved,Edit.Key),Edit.Current);
			Draft.MergeFile=Edit.File;
			Edit.Opened=Opened; Edit.Desired=Desired;
			const int32 Before=Conflicts.Num();
			auto Merged=ReconcileDocumentValue(Draft,nullptr,Edit,Conflicts);
			if (!SameDocumentValue(Desired,Merged)) { WriteDraftValue(Doc->Authored,Edit.Key,Merged); Doc->bAuthorChanged=true; }
			if (Before==Conflicts.Num()) WriteDraftValue(Doc->Opened,Edit.Key,Edit.Current);
			if (Edit.Bindings && Draft.Target.Bindings && Before==Conflicts.Num())
				Draft.Target.Bindings->SetObjectField(Edit.File,Edit.Bindings);
			if (Edit.Key.Num()==1 && Edit.Key[0]==TEXT("levels") && Edit.Current && Edit.Current->Type==EJson::Object)
			{
				TMap<FString,FIoHash> Sources;
				for (const auto& Row : Edit.Current->AsObject()->Values)
				{
					FString P;
					if (Row.Value->Type==EJson::Object && Row.Value->AsObject()->TryGetStringField(TEXT("package"),P))
						Sources.Add(P,Draft.Target.SourcePackages.FindRef(P));
				}
				Draft.Target.SourcePackages=MoveTemp(Sources);
			}
		}
		if (Plan.SelectedFiles.IsEmpty())
		{
			TSet<FString> ChangedPackages;
			Provider.RefreshSourcePackages(Draft.Target);
			if (!ObserveSourcePackages(Draft.Target,Services,ChangedPackages,Issue)) return false;
		}
		if (Plan.PendingRevision>0 && Conflicts.IsEmpty())
			Draft.Baseline->SetNumberField(TEXT("projection"),Plan.PendingRevision);
		const double MergedAt=FPlatformTime::Seconds();
		if (!RefreshEditedDocuments(Draft,Plan.Documents,Services,Issue,Plan.SelectedFiles,Conflicts.IsEmpty())) return false;
		const double Written=FPlatformTime::Seconds();
		UE_CLOG(Written-Begin>.1,LogTemp,Display,TEXT("Document refresh asset=%s observe_ms=%.3f merge_ms=%.3f write_ms=%.3f"),
		    *Draft.Target.Package,1000.*(Observed-Begin),1000.*(MergedAt-Observed),1000.*(Written-MergedAt));
		if (Plan.SelectedFiles.IsEmpty() && Conflicts.IsEmpty()) Provider.AcceptChanges(Draft.Target,Draft.Directory);
		return true;
	}

	bool SyncDocuments(FDraft& Draft,const IRootProvider& Provider,const IDraftServices& Services,TArray<FIssue>& Conflicts,FIssue& Issue,bool bPublish,
		const TSet<FString>& SelectedFiles)
	{
		if (!SelectedFiles.IsEmpty())
		{
			FDocumentPlan Plan;
			Plan.SelectedFiles=SelectedFiles;
			for (const FString& File:SelectedFiles) Plan.Edits.Add({File,{}});
			// Observe only these owners. The package-wide source watermark and other saved intents
			// remain pending for a later open or an explicit edit of those documents.
			if (!bPublish) return true;
			if (!ReadEditedDocuments(Draft,Services,Plan.Documents,Issue,&SelectedFiles,true)) return false;
			for (auto& Edit:Plan.Edits)
				if (const auto* Doc=Plan.Documents.Find(Edit.File)) Edit.Bindings=Doc->Bindings;
			return UpdateDocuments(Draft,Provider,Services,Plan,Conflicts,Issue);
		}
		TSet<FString> Packages;
		if (Draft.Target.SourcePackages.IsEmpty())
		{
			if (Provider.TypeId()==TEXT("level"))
			{ if (!AdoptShardIndex(Draft,Services,Issue)) return false; }
			else Draft.Target.SourcePackages.Add(Draft.Target.Package,{});
		}
		Provider.RefreshSourcePackages(Draft.Target);
		if (!ObserveSourcePackages(Draft.Target,Services,Packages,Issue)) return false;
		Draft.Target.ChangedSourcePackages=Packages;
		FDocumentPlan Plan;
		// Use the provider's existing package-level observation and three-way merge.
		// A projection change is local to the draft, not a mutation of any UE package.
		if (const int32 Revision=Provider.DocumentRevision(); bPublish && Revision>0)
		{
			int32 Previous=0;
			Draft.Baseline->TryGetNumberField(TEXT("projection"),Previous);
			if (Previous<Revision)
			{
				Packages.Add(Draft.Target.Package);
				Plan.PendingRevision=Revision;
			}
		}
		if (!Provider.ChangesSince(Draft.Target,Draft.Directory,Packages,Plan.Edits,Issue)) return false;
		if (Draft.SavedIntent)
			for (const auto& Doc : Draft.SavedIntent->Values)
			{
				const FString& DocName = UaiJson::Name(Doc.Key);
				const TSharedPtr<FJsonObject>* Actors=nullptr;
				if (Doc.Value->Type!=EJson::Object) continue;
				if (Doc.Value->AsObject()->TryGetObjectField(TEXT("actors"),Actors))
					for (const auto& Actor : (*Actors)->Values) Plan.Edits.Add({DocName,{TEXT("actors"),UaiJson::Name(Actor.Key)}});
				else for (const auto& Field : Doc.Value->AsObject()->Values)
					if (Field.Value->Type==EJson::Object) for (const auto& Part : Field.Value->AsObject()->Values)
						Plan.Edits.Add({DocName,{UaiJson::Name(Field.Key),UaiJson::Name(Part.Key)}});
			}
		if (!bPublish) return true;
		if (Plan.Edits.IsEmpty() && Packages.IsEmpty() && !Draft.SavedIntent) { Provider.AcceptChanges(Draft.Target,Draft.Directory); return true; }
		TSet<FString> Files;
		for (const auto& E : Plan.Edits) Files.Add(E.File);
		if (!ReadEditedDocuments(Draft,Services,Plan.Documents,Issue,&Files)) return false;
		if (Draft.SavedIntent && !GatherDeclaredChildren(Draft,Provider,Services,Plan.Documents,Issue)) return false;
		for (auto& E : Plan.Edits)
			if (const auto* Doc=Plan.Documents.Find(E.File))
			{
				E.Bindings=Doc->Bindings; E.Opened=ReadDraftValue(Doc->Opened,E.Key); E.Desired=ReadDraftValue(Doc->Authored,E.Key);
			}
		return UpdateDocuments(Draft,Provider,Services,Plan,Conflicts,Issue);
	}
}
