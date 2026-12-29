#include "Domains/Animation/Authoring/UeAgentAnimationDraft.h"
#include "UeAgentAssetSearchText.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "UeAgentEditDiscovery.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/Analysis/UeAgentNativeMotionScan.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentBoneSelectedOutput.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimMontage.h"
#include "Animation/AnimSequence.h"
#include "Animation/BlendSpace.h"
#include "Animation/BlendSpace1D.h"
#include "Animation/PoseAsset.h"
#include "Animation/Skeleton.h"
#include "Utilities/AuthoringCore/UeAgentDetailsAuthoringService.h"
#include "Domains/Animation/Authoring/UeAgentAnimationAuthoringApplyProvider.h"
#include "Domains/Animation/Authoring/UeAgentAnimationAuthoringRegistration.h"
#include "Domains/Animation/Authoring/UeAgentAnimationAuthoringState.h"
#include "Domains/Animation/Authoring/UeAgentAnimationSequenceStructure.h"
#include "Factories/AnimSequenceFactory.h"
#include "Factories/AnimBlueprintFactory.h"
#include "JsonUtils/JsonPointer.h"
#include "Misc/PackageName.h"
#include "UObject/Package.h"
#include "Utilities/AuthoringCore/UeAgentNativeDocumentDraft.h"

namespace UeAgentAnimationAuthoring
{
using namespace UE::UAI;
using namespace AssetEdit;
namespace
{
using FObject = TSharedPtr<FJsonObject>;
using FValue = TSharedPtr<FJsonValue>;
constexpr TCHAR AnimationDocumentFile[] = TEXT("animation.hjson");

bool Fail(FIssue& Issue, const Contract::FDiagnostic& Error, const FObject& Document = nullptr)
{
	NativeDraftError(Issue, Error);
	if (Document)
	{
		// PrepareEdits leaves the last edit's address in Issue. Plan and Commit
		// report locations in the provider document that actually failed.
		Issue.File = AnimationDocumentFile;
		Issue.Key.Reset();
		Issue.ArrayKeyParts.Reset();
		FString Path = Error.SemanticPointer.IsEmpty() ? Error.Source.JsonPath : Error.SemanticPointer;
		if (Path.RemoveFromStart(TEXT("/provider_extension/"), ESearchCase::CaseSensitive))
		{
			TArray<FString> Parts;
			Path.ParseIntoArray(Parts, TEXT("/"), false);
			FValue Parent = MakeShared<FJsonValueObject>(Document);
			for (const FString& Part : Parts)
			{
				Issue.Key.Add(UE::Json::FJsonPointer::UnescapePart(Part));
				if (auto Child = ReadDraftValue(Document, Issue.Key))
				{
					if (Parent->Type == EJson::Array) Issue.ArrayKeyParts.Add(Issue.Key.Num() - 1);
					Parent = MoveTemp(Child);
				}
				else
				{
					Issue.Key.Pop();
					break;
				}
			}
		}
	}
	return false;
}

class FAnimationWrite final : public IPreparedWrite
{
public:
	FAssetApplyRequest Request;

	FWriteResult Commit() override
	{
		FAssetApplyResult Native;
		FWriteResult Result;
		Result.bSaved = ApplyAsset(Request, Native, FGuid::NewGuid().ToString()) && Native.IsApplied() && Native.Asset;
		if (Result.bSaved)
		{
			Result.State = TEXT("saved");
			Result.PackageIdentity = Native.Asset->GetOutermost()->GetPersistentGuid();
			if (UE::UAI::BoneAuthoring::Output::HasProduct(Request.AssetPath))
				Result.Readback = [Package=Request.AssetPath] { return UE::UAI::BoneAuthoring::Output::MotionReport(Package); };
		}
		else
		{
			Result.State = Native.bRollbackSucceeded ? TEXT("restored") :
				Native.Diagnostic.MutationStarted.Get(false) ? TEXT("unknown") : TEXT("not_started");
			if (!UE::UAI::BoneAuthoring::Output::ReadIssue(Request.AssetPath, Native.Diagnostic.Code, Result.Issue))
				Fail(Result.Issue, Native.Diagnostic, Request.Document);
		}
		return Result;
	}
};

class FAnimationDraft final : public FNativeDocumentDraft
{
public:
	FAnimationDraft(const TCHAR* Id, const TCHAR* Label, UClass* Class, EAssetKind InKind, int32 InDimension = 0)
		: FNativeDocumentDraft(Id, Label, AnimationDocumentFile, Class), Kind(InKind), Dimension(InDimension) {}
	bool UsesCompleteMap(const TArray<FString>& Key) const override
	{
		return Kind == EAssetKind::AnimSequence && Key.Num() == 2 &&
			(Key[0] == TEXT("bone_tracks") || Key[0] == TEXT("float_curves") || Key[0] == TEXT("transform_curves"));
	}
	TArray<FDocumentCollection> Collections() const override
	{
		if (Kind!=EAssetKind::AnimSequence) return {FDocumentCollection::Properties(ShardedEntry())};
		return {
			FDocumentCollection::Properties(ShardedEntry()),
			{ShardedEntry(),{TEXT("float_curves")},TEXT("float_curve"),true,TEXT("name")},
			{ShardedEntry(),{TEXT("transform_curves")},TEXT("transform_curve"),true,TEXT("name")}
		};
	}

	FObject CreationCandidate(const FString& Folder) const override
	{
		// The Content Browser normally offers this factory from the skeleton context menu.
		if(Kind==EAssetKind::AnimSequence)
		{
			auto Candidate=MakeShared<FJsonObject>();
			Candidate->SetStringField(TEXT("type"),TEXT("Animation Sequence"));
			Candidate->SetStringField(TEXT("_factory"),UAnimSequenceFactory::StaticClass()->GetPathName());
			Candidate->SetStringField(TEXT("_context_class"),UAnimSequence::StaticClass()->GetName());
			Candidate->SetStringField(TEXT("_class_path"),UAnimSequence::StaticClass()->GetPathName());
			return Candidate;
		}
		// New skeletons are normally derived from an imported skeletal mesh.
		return Kind == EAssetKind::Skeleton ? nullptr : FNativeDocumentDraft::CreationCandidate(Folder);
	}

	int32 PreparationPhase() const override {return Kind==EAssetKind::AnimSequence ? 2 : 0;}
	bool PrepareRelated(const FTarget& Target,const TSet<FString>& Files,TUniquePtr<IPreparedWrite>& Out,FIssue& Issue) const override
	{
		if(Kind!=EAssetKind::AnimSequence || (!Files.IsEmpty() && !Files.Contains(AnimationDocumentFile)) ||
			!UE::UAI::BoneAuthoring::Output::HasProduct(Target.Package))return true;
		TSharedPtr<IDraftDeclaration> Seed;
		auto* Object=Native(Target,Seed,Issue);
		return Object && Plan(*Object,Target,MakeShared<FJsonObject>(),{},Out,Issue);
	}
	TArray<FValue> CreationInputs() const override
	{
		if (Kind == EAssetKind::Skeleton) return {};
		const bool SourceAnimation = Kind == EAssetKind::AnimMontage || Kind == EAssetKind::PoseAsset;
		auto Need = MakeShared<FJsonObject>();
		Need->SetArrayField(TEXT("key"), {MakeShared<FJsonValueString>(TEXT("inputs")),
			MakeShared<FJsonValueString>(SourceAnimation ? TEXT("source_animation") : TEXT("skeleton"))});
		Need->SetStringField(TEXT("type"), SourceAnimation ? TEXT("AnimSequence") : TEXT("Skeleton"));
		Need->SetStringField(TEXT("reason"), SourceAnimation ? TEXT("Choose the animation used by the native factory.") :
			TEXT("Choose the native skeleton for this animation."));
		return {MakeShared<FJsonValueObject>(Need)};
	}

	bool MatchesCreation(const FJsonObject& Create) const override
	{
		FJsonObject Selection(Create);
		Selection.RemoveField(TEXT("inputs"));
		if (Kind == EAssetKind::AnimSequence)
		{
			FString Name;
			if (!Selection.TryGetStringField(TEXT("type"), Name)) return false;
			const auto* Factory = GetDefault<UAnimSequenceFactory>();
			const FObject* Selected = nullptr;
			if (Selection.TryGetObjectField(TEXT("select"), Selected) &&
				(*Selected)->GetStringField(TEXT("factory")) != Factory->GetClass()->GetPathName()) return false;
			return Name == TEXT("Animation Sequence") || Name == Factory->GetDisplayName().ToString();
		}
		return FNativeDocumentDraft::MatchesCreation(Selection);
	}

	TSharedPtr<IDraftDeclaration> Declare(const FTarget& Target, FIssue& Issue) const override
	{
		FObject SeedDocument = MakeShared<FJsonObject>();
		if (!SetFactoryInputs(Target, SeedDocument, Issue)) return nullptr;
		auto Result = MakeShared<FDraftFactoryDeclaration>();
		Contract::FDiagnostic Error;
		auto* Outer = Result->Scope.CreateScratchPackage(Error);
		if (Outer) Result->Seed = CreateFactorySeed(Kind, Outer, FName(*FPackageName::GetShortName(Target.Package)),
			RF_Transactional | RF_Public, SeedDocument, Error);
		if (!Result->Seed || !Result->Scope.AdoptObjectFromScratchPackage(Result->Seed, Error))
		{
			Fail(Issue, Error);
			return nullptr;
		}
		return Result;
	}

	bool Query(const FTarget& Target, const FJsonObject& Request, const TArray<FString>& Key,
		const FJsonObject* Draft, FObject& Out, FIssue& Issue) const override
	{
		FString QueryText, QuerySource;
		if (Kind == EAssetKind::AnimSequence && Key.IsEmpty() && !Target.Create &&
			Request.GetStringField(TEXT("want")) == TEXT("rules") &&
			Request.TryGetStringField(TEXT("text"), QueryText) && QueryText == TEXT("motion_analysis") &&
			Request.TryGetStringField(TEXT("source"), QuerySource) && QuerySource == TEXT("ue"))
		{
			TSharedPtr<IDraftDeclaration> Seed;
			auto* Sequence = Cast<UAnimSequence>(Native(Target, Seed, Issue));
			if (!Sequence) return false;
			const FObject* Options = nullptr;
			Request.TryGetObjectField(TEXT("_motion"), Options);
			auto Rule = MakeShared<FJsonObject>();
			Rule->SetField(TEXT("at"), Request.TryGetField(TEXT("at")));
			Rule->SetObjectField(TEXT("motion_analysis"),
				BoneAuthoring::Readback::Scan(*Sequence, Options ? Options->Get() : nullptr));
			Out = MakeShared<FJsonObject>();
			Out->SetObjectField(TEXT("rule"), Rule);
			return true;
		}
		if (Kind == EAssetKind::Skeleton && Key.IsEmpty() && Request.GetStringField(TEXT("want")) == TEXT("addable"))
		{
			FString Search;
			Request.TryGetStringField(TEXT("text"), Search);
			const UE::UAI::FAssetSearchText SearchText(Search);
			TArray<FValue> Rows;
			auto Add = [&](const UFactory& Factory, const FString& English)
			{
				const FString Label = Factory.GetDisplayName().ToString();
				if (!SearchText.MatchesAny({Label, English, Factory.GetClass()->GetName()})) return;
				const auto Create = MakeShared<FJsonObject>();
				Create->SetStringField(TEXT("type"), Label);
				const auto Inputs = MakeShared<FJsonObject>();
				Inputs->SetStringField(TEXT("skeleton"), ObjectPath(Target));
				Create->SetObjectField(TEXT("inputs"), Inputs);
				const auto Row = MakeShared<FJsonObject>();
				Row->SetObjectField(TEXT("create"), Create);
				Rows.Add(MakeShared<FJsonValueObject>(Row));
			};
			Add(*GetDefault<UAnimSequenceFactory>(), TEXT("Animation Sequence"));
			Add(*GetDefault<UAnimBlueprintFactory>(), TEXT("Animation Blueprint"));
			Out = MakeShared<FJsonObject>();
			Out->SetArrayField(TEXT("items"), Rows);
			return true;
		}
		if (Kind != EAssetKind::AnimSequence || Key.Num() != 1 ||
			(Key[0] != TEXT("float_curves") && Key[0] != TEXT("transform_curves")) || Request.GetStringField(TEXT("want")) != TEXT("addable"))
			return QueryWithRootProperties(Target, Request, Key, Draft, Out, Issue, PropertyPolicy());
		const bool Transform = Key[0] == TEXT("transform_curves");
		auto Row = MakeShared<FJsonObject>();
		bool bTemplate = false;
		Request.TryGetBoolField(TEXT("template"), bTemplate);
		const FString Base = Transform ? TEXT("TransformCurve") : TEXT("FloatCurve");
		const FObject* Existing = nullptr;
		if (Draft) Draft->TryGetObjectField(Key[0], Existing);
		const FString Name=AvailableKey(Base,{},[&](const FString& Id){return Existing && (*Existing)->HasField(Id);});
		if (bTemplate)
		{
			auto Curve = Transform ? BuildSequenceTransformCurveExample() : BuildSequenceCurveAuthoringExample(false, 0.f);
			const FObject* At=nullptr;
			Request.TryGetObjectField(TEXT("at"),At);
			SetCandidateEntry(*Row,At ? *At : nullptr,Name,Curve);
		}
		else Row->SetStringField(TEXT("name"), Name);
		Out = MakeShared<FJsonObject>();
		Out->SetArrayField(TEXT("items"), {MakeShared<FJsonValueObject>(Row)});
		return true;
	}

private:
	EAssetKind Kind;
	int32 Dimension;

	UeAgentDetailsAuthoringService::FCapturePolicy PropertyPolicy() const
	{
		UeAgentDetailsAuthoringService::FCapturePolicy Policy;
		Policy.ExcludedProperties = GetDomainOwnedRootProperties(Kind);
		if (Kind == EAssetKind::AnimSequence || Kind == EAssetKind::BlendSpace)
			Policy.ExcludedProperties.Add(TEXT("Skeleton"));
		if (Kind == EAssetKind::AnimSequence)
			Policy.ExcludedProperties.Append({TEXT("Notifies"), TEXT("AnimNotifyTracks"), TEXT("AuthoredSyncMarkers"), TEXT("DataModel")});
		return Policy;
	}

	bool SetFactoryInputs(const FTarget& Target, const FObject& Document, FIssue& Issue) const
	{
		if (!Target.Create) return true;
		const FObject* Inputs = nullptr;
		const bool bHasInputs = Target.Create->TryGetObjectField(TEXT("inputs"), Inputs);
		const bool bSettings = Kind == EAssetKind::AnimMontage || Kind == EAssetKind::PoseAsset;
		auto Settings = MakeShared<FJsonObject>();
		const FObject* Existing = nullptr;
		if (Document->TryGetObjectField(TEXT("settings"), Existing)) Settings->Values = (*Existing)->Values;
		if (!bHasInputs || (*Inputs)->Values.IsEmpty())
		{
			Issue = {TEXT("factory_input_required"), bSettings ? TEXT("Supply inputs.source_animation or the montage target skeleton.") :
				TEXT("Supply inputs.skeleton for the native animation factory.")};
			return false;
		}
		for (const auto& Input : (*Inputs)->Values)
		{
			const bool Accepted = bSettings ? (Input.Key == TEXT("source_animation") ||
				(Kind == EAssetKind::AnimMontage && Input.Key == TEXT("target_skeleton"))) : Input.Key == TEXT("skeleton");
			if (!Accepted || Input.Value->Type != EJson::String || Input.Value->AsString().IsEmpty())
			{
				Issue = {TEXT("invalid_factory_input"), TEXT("Supply a native asset reference for the selected factory input."), {TEXT("inputs"), UaiJson::Name(Input.Key)}};
				return false;
			}
			if (bSettings) Settings->SetField(Input.Key, Input.Value);
			else Document->SetField(Input.Key, Input.Value);
		}
		if (bSettings) Document->SetObjectField(TEXT("settings"), Settings);
		if (Dimension) Document->SetNumberField(TEXT("dimension"), Dimension);
		return true;
	}

	bool Read(UObject& Object, const FTarget& Target, FObject& Document, FIssue& Issue) const override
	{
		Contract::FDiagnostic Error;
		if (!RegisterAuthoring(Error) || !BuildDocument(Kind, Object, Document, Error, Target.Package)) return Fail(Issue, Error);
		Document->RemoveField(TEXT("pose_data_definitions"));
		return CaptureRootProperties(Object, *Document, PropertyPolicy(), Issue);
	}

	bool Plan(UObject& Object, const FTarget& Target, const TSharedRef<FJsonObject>& Edited, const TArray<FDocumentEdit>& Edits,
		TUniquePtr<IPreparedWrite>& Out, FIssue& Issue) const override
	{
		auto Write = MakeUnique<FAnimationWrite>();
		auto& Request = Write->Request;
		Request.AssetPath = Target.Package;
		Request.Kind = Kind;
		Request.Operation = Target.Create ? UeAgentApplyInputContract::EOperation::Create : UeAgentApplyInputContract::EOperation::Update;
		Request.bSave = true;
		if (!CollectRootPropertyEdits(Object, Edited, Edits, PropertyPolicy(), Request.Properties, Issue)) return false;
		Request.Document = MakeShared<FJsonObject>();
		for (const auto& Edit : Edits)
			if (auto Value = Edited->TryGetField(Edit.Key[0])) Request.Document->SetField(Edit.Key[0], Value);
		// The pose container is a reflected record. Validate only changed complete
		// property rows as input. Native validation still checks the entire proposed
		// container (including the correspondence of names, tracks and samples).
		if (Kind == EAssetKind::PoseAsset && !Target.Create && Request.Document->HasField(TEXT("pose_data")))
		{
			auto Rows = MakeShared<FJsonObject>();
			bool bWhole = false;
			for (const auto& Edit : Edits)
			{
				if (Edit.Key[0] != TEXT("pose_data")) continue;
				if (Edit.Key.Num() < 4 || Edit.Key[3] != TEXT("value") || !Edit.Desired) { bWhole = true; break; }
				const auto Row = ReadDraftValue(Edited, {Edit.Key[0], Edit.Key[1], Edit.Key[2]});
				if (!Row || Row->Type != EJson::Object) { bWhole = true; break; }
				const TSharedPtr<FJsonObject>* Group = nullptr;
				if (!Rows->TryGetObjectField(Edit.Key[1], Group))
				{
					Rows->SetObjectField(Edit.Key[1], MakeShared<FJsonObject>());
					Rows->TryGetObjectField(Edit.Key[1], Group);
				}
				(*Group)->SetField(Edit.Key[2], Row);
			}
			if (!bWhole && !Rows->Values.IsEmpty()) Request.Document->SetObjectField(TEXT("pose_data"), Rows);
		}
		if (!SetFactoryInputs(Target, Request.Document, Issue)) return false;
		namespace Output=UE::UAI::BoneAuthoring::Output;
		const bool Generated=Kind==EAssetKind::AnimSequence && Output::HasProduct(Target.Package);
		if(Generated && !Output::SetNativeEdits(Target.Package,Edits,Issue))return false;
		Contract::FDiagnostic Registration;
		if (!RegisterAuthoring(Registration)) return Fail(Issue, Registration);
		Request.FinalReadback = [Package=Target.Package,Generated](auto& Failure)
		{
			if(!Generated)return true;
			const FString Path=Package+TEXT(".")+FPackageName::GetShortName(Package);
			auto* A=LoadObject<UAnimSequence>(nullptr,*Path);
			FIssue Read;
			if(A && Output::VerifySelected(*A,Package,Read)){Output::ObservePublished(*A,Package);return true;}
			Failure.Diagnostic=Contract::FDiagnostic::Failure(Read.Code.IsEmpty()?TEXT("animation_output_missing"):Read.Code,Read.Message,TEXT("native_readback"));
			return false;
		};
		const auto* Selection=FDraftBindings::Current();
		if (Generated && Selection && Selection->Joined.Contains(Target.Package))
		{
			if (!Output::StageSelected(Request,Issue)) return false;
		}
		else
		{
			FWorkspaceInspectResult Inspection;
			if (!InspectAssetDraft(Request, Inspection))
			{
				if (Generated && Output::ReadIssue(Target.Package, Inspection.Diagnostic.Code, Issue)) return false;
				return Fail(Issue, Inspection.Diagnostic, Request.Document);
			}
		}
		if (Generated && !Target.Create && Edits.IsEmpty() && !Output::ChangedProduct(Target.Package)) return true;
		Out = MoveTemp(Write);
		return true;
	}
};
}

void RegisterAnimationDrafts()
{
	RegisterProvider(MakeShared<FAnimationDraft>(TEXT("anim_sequence"), TEXT("Animation Sequence"), UAnimSequence::StaticClass(), EAssetKind::AnimSequence));
	RegisterProvider(MakeShared<FAnimationDraft>(TEXT("anim_montage"), TEXT("Animation Montage"), UAnimMontage::StaticClass(), EAssetKind::AnimMontage));
	RegisterProvider(MakeShared<FAnimationDraft>(TEXT("pose_asset"), TEXT("Pose Asset"), UPoseAsset::StaticClass(), EAssetKind::PoseAsset));
	RegisterProvider(MakeShared<FAnimationDraft>(TEXT("blend_space"), TEXT("Blend Space"), UBlendSpace::StaticClass(), EAssetKind::BlendSpace, 2));
	RegisterProvider(MakeShared<FAnimationDraft>(TEXT("blend_space_1d"), TEXT("Blend Space 1D"), UBlendSpace1D::StaticClass(), EAssetKind::BlendSpace, 1));
	RegisterProvider(MakeShared<FAnimationDraft>(TEXT("skeleton"), TEXT("Skeleton"), USkeleton::StaticClass(), EAssetKind::Skeleton));
}
}
