#include "Domains/Animation/BoneAuthoring/Definition/UeAgentSkeletonDefinitionDraft.h"
#include "UeAgentAssetSearchText.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneSelectedSource.h"
#include "Domains/Animation/BoneAuthoring/Output/UeAgentBoneSelectedOutput.h"

#include "Animation/Skeleton.h"
#include "DomainAdapters/AssetSimple/UeAgentReflectionProfileDocuments.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentSkeletonDefinition.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentCompiledSkeletonDefinition.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentJointFieldQuery.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentBoneConstraints.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentSkeletonDefinitionFactory.h"
#include "Engine/SkeletalMesh.h"
#include "Domains/Reflection/Authoring/UeAgentReflectionAuthoringRegistration.h"
#include "Domains/Reflection/Authoring/UeAgentReflectionDraftApply.h"
#include "Misc/PackageName.h"
#include "ReferenceSkeleton.h"
#include "Serialization/JsonSerializer.h"
#include "UeAgentDocumentProvider.h"
#include "UeAgentDraftBindings.h"
#include "Utilities/AuthoringCore/UeAgentDraftFactoryDeclaration.h"
#include "UObject/Package.h"

namespace UE::UAI::BoneAuthoring
{
namespace
{
using namespace AssetEdit;
using FObject = TSharedPtr<FJsonObject>;
using FValue = TSharedPtr<FJsonValue>;
constexpr auto Entry = TEXT("skeleton-definition.hjson");
constexpr auto Type = TEXT("skeleton_definition");

bool Invalid(FIssue& Issue, const TArray<FString>& Key, FString Message)
{
	Issue = {TEXT("invalid_skeleton_definition"), MoveTemp(Message), Key};
	Issue.File = Entry;
	return false;
}

FObject ObjectField(const FJsonObject& Owner, const FString& Name)
{
	const FObject* Value = nullptr;
	return Owner.TryGetObjectField(Name, Value) ? *Value : nullptr;
}

FObject DefaultBone()
{
	auto Bone = MakeShared<FJsonObject>();
	Bone->SetStringField(TEXT("rotation"), TEXT("orientation"));
	Bone->SetStringField(TEXT("joint_basis"), TEXT("reference"));
	Bone->SetArrayField(TEXT("translation"), {});
	Bone->SetArrayField(TEXT("scale"), {});
	return Bone;
}

struct FDefinitionSource
{
	USkeleton* Skeleton = nullptr;
	USkeletalMesh* Mesh = nullptr;
	TSharedPtr<const FJsonObject> Overrides;
};

template<typename T>
bool ResolveReference(const FString& Path, const FString& Field, T*& Out, FIssue& Issue)
{
	FString Native;
	if (!FDraftBindings::Resolve(Path, false, false, Native, Issue)) return false;
	if (!Native.IsEmpty() && FPackageName::IsValidLongPackageName(Native))
		Native += TEXT(".") + FPackageName::GetLongPackageAssetName(Native);
	Out = Native.IsEmpty() ? nullptr : LoadObject<T>(nullptr, *Native);
	return Out || Invalid(Issue, {Field}, FString::Printf(TEXT("Choose a real %s asset. Unable to load '%s'."), *T::StaticClass()->GetName(), *Path));
}

bool ReadSource(const FTarget& Target, FDefinitionSource& Source, FIssue& Issue)
{
	if (Target.Create)
	{
		const auto Inputs = ObjectField(*Target.Create, TEXT("inputs"));
		FString Skeleton, Mesh;
		if (!Inputs || !Inputs->TryGetStringField(TEXT("skeleton"), Skeleton))
			return Invalid(Issue, {TEXT("inputs"), TEXT("skeleton")}, TEXT("Choose the source Skeleton."));
		for (const auto& Input : Inputs->Values)
			if (Input.Key != TEXT("skeleton") && Input.Key != TEXT("target_mesh"))
				return Invalid(Issue, {TEXT("inputs"), UaiJson::Name(Input.Key)}, TEXT("Unknown SkeletonDefinition creation input."));
		if (!ResolveReference(Skeleton, TEXT("skeleton"), Source.Skeleton, Issue)) return false;
		if (Inputs->HasField(TEXT("target_mesh")))
		{
			if (!Inputs->TryGetStringField(TEXT("target_mesh"), Mesh))
				return Invalid(Issue, {TEXT("inputs"), TEXT("target_mesh")}, TEXT("Supply a SkeletalMesh reference or omit target_mesh."));
			if (!ResolveReference(Mesh, TEXT("target_mesh"), Source.Mesh, Issue)) return false;
		}
		Source.Overrides = MakeShared<FJsonObject>();
	}
	else
	{
		const FString Path = Target.Package + TEXT(".") + FPackageName::GetLongPackageAssetName(Target.Package);
		const auto* Asset = LoadObject<UUeAgentSkeletonDefinition>(nullptr, *Path);
		if (!Asset) return Invalid(Issue, {}, TEXT("The selected skeleton definition could not be loaded."));
		Source.Skeleton = Asset->Skeleton.LoadSynchronous();
		Source.Mesh = Asset->TargetMesh.LoadSynchronous();
		if (!Source.Skeleton) return Invalid(Issue, {TEXT("skeleton")}, TEXT("The referenced Skeleton is unavailable."));
		if (!Asset->TargetMesh.IsNull() && !Source.Mesh)
			return Invalid(Issue, {TEXT("target_mesh")}, TEXT("The referenced SkeletalMesh is unavailable."));
		Source.Overrides = Asset->ReadOverrides();
		if (!Source.Overrides) return Invalid(Issue, {}, TEXT("The saved skeleton definition fields could not be decoded."));
	}
	return !Source.Mesh || Source.Mesh->GetSkeleton() == Source.Skeleton
		|| Invalid(Issue, {TEXT("target_mesh")}, TEXT("The selected mesh must use the referenced Skeleton."));
}

// A shallow copy keeps untouched calibration and rule trees immutable and shared.
FObject ProjectBone(const FObject& Overrides, const FString& Name, const FObject& Defaults)
{
	const FObject Row = Overrides ? ObjectField(*Overrides, Name) : nullptr;
	if (!Row) return Defaults;
	auto Result = MakeShared<FJsonObject>(*Defaults);
	Result->Values.Append(Row->Values);
	return Result;
}

FObject Header(const FDefinitionSource& Source)
{
	auto Doc = MakeShared<FJsonObject>(*Source.Overrides);
	Doc->RemoveField(TEXT("bones"));
	Doc->SetNumberField(TEXT("version"), 1);
	Doc->SetStringField(TEXT("skeleton"), FDraftBindings::AuthoredPath(Source.Skeleton->GetPathName()));
	if (Source.Mesh) Doc->SetStringField(TEXT("target_mesh"), FDraftBindings::AuthoredPath(Source.Mesh->GetPathName()));
	if (!Doc->HasField(TEXT("reference_pose")))
	{
		auto Pose = MakeShared<FJsonObject>();
		Pose->SetStringField(TEXT("source"), TEXT("skeleton"));
		Doc->SetObjectField(TEXT("reference_pose"), Pose);
	}
	if (!Doc->HasField(TEXT("couplings"))) Doc->SetObjectField(TEXT("couplings"), MakeShared<FJsonObject>());
	if (!Doc->HasField(TEXT("calibration"))) Doc->SetObjectField(TEXT("calibration"), MakeShared<FJsonObject>());
	return Doc;
}

bool DeleteValue(const FValue& Value, bool& IsDeleted, const TArray<FString>& Key, FIssue& Issue)
{
	IsDeleted = false;
	if (!Value || Value->Type != EJson::Object || !Value->AsObject()->HasField(TEXT("$delete"))) return true;
	const auto Marker = Value->AsObject();
	return (Marker->Values.Num() == 1 && Marker->TryGetBoolField(TEXT("$delete"), IsDeleted) && IsDeleted)
		|| Invalid(Issue, Key, TEXT("Use {$delete:true} alone to remove an override."));
}

bool ValidateBone(const FString& Name, const FObject& Row, FIssue& Issue)
{
	static const TSet<FString> Fields = {TEXT("rotation"), TEXT("joint_basis"), TEXT("translation"), TEXT("scale"),
		TEXT("zero_pose"), TEXT("limits"), TEXT("derived"), TEXT("rest"), TEXT("stiffness"), TEXT("margin")};
	for (const auto& Field : Row->Values)
	{
		const FString& FieldName = UaiJson::Name(Field.Key);
		const TArray<FString> Key = {TEXT("bones"), Name, FieldName};
		if (!Fields.Contains(FieldName)) return Invalid(Issue, Key, TEXT("Unknown bone definition field."));
		if (Field.Key == TEXT("rotation") || Field.Key == TEXT("translation") || Field.Key == TEXT("scale") ||
			Field.Key == TEXT("joint_basis") || Field.Key == TEXT("zero_pose")) continue; // Compiled against the actual native reference.
		if (Field.Key == TEXT("stiffness"))
		{
			double Number = 0;
			if (Field.Value->Type != EJson::Number || !Field.Value->TryGetNumber(Number) || !(Number >= 0 && Number <= 1))
				return Invalid(Issue, Key, TEXT("Stiffness must be a number between 0 and 1."));
		}
		else if (Field.Value->Type != EJson::Object) return Invalid(Issue, Key, TEXT("Expected a definition object."));
	}
	return true;
}

void AddProperty(UeAgentReflectionAuthoring::FAssetApplyRequest& Request, FName Name, const FValue& Value)
{
	auto Descriptor = MakeShared<FJsonObject>();
	Descriptor->SetStringField(TEXT("property_path"), Name.ToString());
	Descriptor->SetField(TEXT("value"), Value);
	Request.Properties.Add(MakeShared<FJsonValueObject>(Descriptor));
}

class FDefinitionDraft final : public IDocumentProvider
{
public:
	FString TypeId() const override { return Type; }
	const TCHAR* ShardedEntry() const override { return Entry; }
	bool Supports(const UClass& Class) const override { return &Class == UUeAgentSkeletonDefinition::StaticClass(); }

	FObject CreationCandidate(const FString&) const override
	{
		const auto* Factory = GetDefault<UUeAgentSkeletonDefinitionFactory>();
		auto Result = MakeShared<FJsonObject>();
		Result->SetStringField(TEXT("type"), Factory->GetDisplayName().ToString());
		Result->SetStringField(TEXT("_factory"), Factory->GetClass()->GetPathName());
		return Result;
	}
	bool MatchesCreation(const FJsonObject& Create) const override
	{
		FString Name;
		const auto Select = ObjectField(Create, TEXT("select"));
		return Create.TryGetStringField(TEXT("type"), Name) && Name == TEXT("SkeletonDefinition")
			&& (!Select || Select->GetStringField(TEXT("factory")) == UUeAgentSkeletonDefinitionFactory::StaticClass()->GetPathName());
	}
	TArray<FValue> CreationInputs() const override
	{
		TArray<FValue> Needs;
		for (const bool Optional : {false, true})
		{
			auto Need = MakeShared<FJsonObject>();
			Need->SetArrayField(TEXT("key"), {MakeShared<FJsonValueString>(TEXT("inputs")),
				MakeShared<FJsonValueString>(Optional ? TEXT("target_mesh") : TEXT("skeleton"))});
			Need->SetStringField(TEXT("type"), Optional ? TEXT("SkeletalMesh") : TEXT("Skeleton"));
			Need->SetBoolField(TEXT("required"), !Optional);
			Need->SetStringField(TEXT("reason"), Optional ? TEXT("Optional mesh-specific calibration.") : TEXT("Source of native bone names and reference pose."));
			Needs.Add(MakeShared<FJsonValueObject>(Need));
		}
		return Needs;
	}
	TSharedPtr<IDraftDeclaration> Declare(const FTarget& Target, FIssue& Issue) const override
	{
		FDefinitionSource Source;
		if (!ReadSource(Target, Source, Issue)) return nullptr;
		auto Declaration = MakeShared<FDraftFactoryDeclaration>();
		Contract::FDiagnostic Error;
		auto* Package = Declaration->Scope.CreateScratchPackage(Error);
		if (Package)
		{
			auto* Factory = NewObject<UUeAgentSkeletonDefinitionFactory>();
			Factory->Skeleton = Source.Skeleton;
			Factory->TargetMesh = Source.Mesh;
			Declaration->Seed = Factory->FactoryCreateNew(UUeAgentSkeletonDefinition::StaticClass(), Package,
				TEXT("SkeletonDefinition"), RF_Transactional, nullptr, GWarn);
			if (Declaration->Seed && Declaration->Scope.AdoptObjectFromScratchPackage(Declaration->Seed, Error)) return Declaration;
		}
		Issue = {Error.Code, Error.PublicMessage};
		return nullptr;
	}

	bool CaptureDocuments(const FTarget& Target, const TSet<FString>* Selection, IShardWriter& Writer, FIssue& Issue) const override
	{
		if (Selection && !Selection->Contains(Entry)) return true;
		FDefinitionSource Source;
		if (!ReadSource(Target, Source, Issue)) return false;
		Writer.TrackPackage(Source.Skeleton->GetOutermost()->GetName());
		const FObject Overrides = ObjectField(*Source.Overrides, TEXT("bones"));
		const FReferenceSkeleton& Ref = Source.Skeleton->GetReferenceSkeleton();
		const auto Defaults = DefaultBone();
		auto Bones = MakeShared<FJsonObject>();
		Bones->Values.Reserve(Ref.GetRawBoneNum());
		for (const auto& Info : Ref.GetRawRefBoneInfo())
		{
			const FString Name = Info.Name.ToString();
			Bones->SetObjectField(Name, ProjectBone(Overrides, Name, Defaults));
		}
		auto Doc = Header(Source);
		Doc->SetObjectField(TEXT("bones"), Bones);
		return Writer.Put(Entry, Doc.ToSharedRef(), nullptr, Issue);
	}

	bool Query(const FTarget& Target, const FJsonObject& Request, const TArray<FString>& Key,
		const FJsonObject* Draft, FObject& Out, FIssue& Issue) const override
	{
		FString Want = TEXT("existing"), Text;
		Request.TryGetStringField(TEXT("want"), Want);
		Request.TryGetStringField(TEXT("text"), Text);
	const bool Physical=!Key.IsEmpty() && Key[0]==TEXT("physics") &&
		(Want==TEXT("rules") || Want==TEXT("existing") || Want==TEXT("addable")) &&
		(Key.Num()==1 || (Key.Num()<=3 && (Key[1]==TEXT("sites") || Key[1]==TEXT("sets") || Key[1]==TEXT("regions") || Key[1]==TEXT("layers") || Key[1]==TEXT("posture") ||
				Key[1]==TEXT("load_cases") || Key[1]==TEXT("joints") || Key[1]==TEXT("bodies") ||
				Key[1]==TEXT("task_response") || Key[1]==TEXT("profiles") || Key[1]==TEXT("elements") || Key[1]==TEXT("actuators"))));
		const bool PoseTable = Key.Num() == 1 && Key[0] == TEXT("bones") && Want == TEXT("rules") && Text == TEXT("frames");
	if (!Physical && !PoseTable && (Key.IsEmpty() || Key[0] != TEXT("bones") || (Draft && Want != TEXT("relations") && Key.Num() < 2)))
			return IDocumentProvider::Query(Target, Request, Key, Draft, Out, Issue);

		FDefinitionSource Source;
		if (!ReadSource(Target, Source, Issue)) return false;
		if (Draft && (Physical || Want == TEXT("rules")))
		{
			FString Path;
			if (Draft->TryGetStringField(TEXT("skeleton"), Path) && Path != Source.Skeleton->GetPathName() &&
				!ResolveReference(Path, TEXT("skeleton"), Source.Skeleton, Issue)) return false;
			if (const auto Mesh = Draft->TryGetField(TEXT("target_mesh")))
			{
				bool Removed = false;
				if (!DeleteValue(Mesh, Removed, {TEXT("target_mesh")}, Issue)) return false;
				if (Removed || Mesh->Type == EJson::Null) Source.Mesh = nullptr;
				else if (!Mesh->TryGetString(Path)) return Invalid(Issue, {TEXT("target_mesh")}, TEXT("Choose a SkeletalMesh reference."));
				else if ((!Source.Mesh || Path != Source.Mesh->GetPathName()) && !ResolveReference(Path, TEXT("target_mesh"), Source.Mesh, Issue)) return false;
			}
		}
	if (Physical)
	{
		FString Root=Target.Package;
		if (const auto At=ObjectField(Request,TEXT("at"))) At->TryGetStringField(TEXT("root"),Root);
		return DescribePhysicalFields(*Source.Skeleton,Source.Mesh,*Source.Overrides,Draft,Key,Want,Text,Root,Entry,Out,Issue);
	}
		if (PoseTable)
		{
			Out = MakeShared<FJsonObject>();
			auto Rule = MakeShared<FJsonObject>();
			Out->SetObjectField(TEXT("rule"), Rule);
			return DescribeJointField(*Source.Skeleton, Source.Mesh, *Source.Overrides, Request, Key, *Rule, Issue, Draft);
		}
		const auto& Ref = Source.Skeleton->GetReferenceSkeleton();
		const auto& Infos = Ref.GetRawRefBoneInfo();
		int32 Index = INDEX_NONE;
		auto Canonical = Key;
		if (Key.Num() >= 2)
		{
			Index = Ref.FindRawBoneIndex(FName(*Key[1]));
			if (Index == INDEX_NONE) return Invalid(Issue, Key, TEXT("The source Skeleton has no such raw bone."));
			Canonical[1] = Infos[Index].Name.ToString();
		}
		FString Root = Target.Package;
		const auto At = ObjectField(Request, TEXT("at"));
		if (At) At->TryGetStringField(TEXT("root"), Root);
		else Request.TryGetStringField(TEXT("at"), Root);
		if (Want == TEXT("relations") || (Want == TEXT("existing") && Key.Num() == 1))
		{
			auto Address = [&](const FString& Name)
			{
				auto Result = MakeShared<FJsonObject>();
				Result->SetStringField(TEXT("root"), Root);
				Result->SetStringField(TEXT("file"), Entry);
				Result->SetArrayField(TEXT("key"), {MakeShared<FJsonValueString>(TEXT("bones")), MakeShared<FJsonValueString>(Name)});
				return Result;
			};
			TArray<FValue> Items;
			const UE::UAI::FAssetSearchText SearchText(Text);
			auto Add = [&](int32 Bone, const TCHAR* Via)
			{
				const FString Name = Infos[Bone].Name.ToString();
				if (!SearchText.Matches(Name)) return;
				auto Row = MakeShared<FJsonObject>();
				Row->SetObjectField(TEXT("at"), Address(Name));
				if (Want == TEXT("relations"))
				{
					Row->SetStringField(TEXT("via"), Via);
					const int32 Parent = Infos[Bone].ParentIndex;
					if (Parent == INDEX_NONE) Row->SetField(TEXT("parent"), MakeShared<FJsonValueNull>());
					else Row->SetStringField(TEXT("parent"), Infos[Parent].Name.ToString());
				}
				Items.Add(MakeShared<FJsonValueObject>(Row));
			};
			if (Index == INDEX_NONE)
			{
				for (int32 Bone = 0; Bone < Infos.Num(); ++Bone) Add(Bone, TEXT("hierarchy"));
			}
			else
			{
				if (Infos[Index].ParentIndex != INDEX_NONE) Add(Infos[Index].ParentIndex, TEXT("parent"));
				for (int32 Bone = Index + 1; Bone < Infos.Num(); ++Bone)
					if (Infos[Bone].ParentIndex == Index) Add(Bone, TEXT("child"));
			}
			Out = MakeShared<FJsonObject>();
			Out->SetArrayField(TEXT("items"), MoveTemp(Items));
			return true;
		}
		if (Index == INDEX_NONE) return IDocumentProvider::Query(Target, Request, Canonical, Draft, Out, Issue);
		const bool FrameQuery = Want == TEXT("rules") && (Key.Num() == 2 || Key[2] == TEXT("rotation") || Key[2] == TEXT("joint_basis") ||
			Key[2] == TEXT("zero_pose") || Key[2] == TEXT("translation") || Key[2] == TEXT("scale"));
		if (!FrameQuery && Draft) return IDocumentProvider::Query(Target, Request, Canonical, Draft, Out, Issue);
		const auto DraftFields = Draft ? SelectDraftJointFields(*Source.Skeleton, Infos[Index].Name, *Source.Overrides, *Draft) : nullptr;
		const auto& Fields = DraftFields ? *DraftFields : *Source.Overrides;
		auto Doc = MakeShared<FJsonObject>();
		auto Bones = MakeShared<FJsonObject>();
		const auto Row = ProjectBone(ObjectField(Fields, TEXT("bones")), Canonical[1], DefaultBone());
		Bones->SetObjectField(Canonical[1], Row);
		Doc->SetObjectField(TEXT("bones"), Bones);
		// An omitted zero pose represents the actual native reference and is itself a queryable field.
		const bool ImplicitZero = FrameQuery && Key.Num() == 3 && Key[2] == TEXT("zero_pose") &&
			!Row->HasField(TEXT("zero_pose"));
		if (ImplicitZero)
		{
			Out = MakeShared<FJsonObject>();
			auto Rule = MakeShared<FJsonObject>();
			Rule->SetBoolField(TEXT("editable"), true);
			Rule->SetStringField(TEXT("default"), TEXT("reference"));
			Out->SetObjectField(TEXT("rule"), Rule);
		}
		else if (!IDocumentProvider::Query(Target, Request, Canonical, &Doc.Get(), Out, Issue)) return false;
		return !FrameQuery || DescribeJointField(*Source.Skeleton, Source.Mesh, Fields,
			Request, Canonical, *Out->GetObjectField(TEXT("rule")), Issue);
	}

	bool PrepareEdits(const FTarget& Target, const TArray<FDocumentEdit>& Edits, TUniquePtr<IPreparedWrite>& Out, FIssue& Issue) const override;
};

bool FDefinitionDraft::PrepareEdits(const FTarget& Target, const TArray<FDocumentEdit>& Edits,
	TUniquePtr<IPreparedWrite>& Out, FIssue& Issue) const
{
	FDefinitionSource Source;
	if (!ReadSource(Target, Source, Issue)) return false;
	auto Fields = MakeShared<FJsonObject>(*Source.Overrides);
	const FObject ExistingBones = ObjectField(*Fields, TEXT("bones"));
	auto BoneOverrides = ExistingBones ? MakeShared<FJsonObject>(*ExistingBones) : MakeShared<FJsonObject>();
	const auto Defaults = DefaultBone();
	USkeleton* OriginalSkeleton = Source.Skeleton;
	USkeletalMesh* OriginalMesh = Source.Mesh;
	for (const auto& Edit : Edits)
	{
		if (Edit.File != Entry || Edit.Key.IsEmpty()) return Invalid(Issue, Edit.Key, TEXT("Select a definition field."));
		const FString& Field = Edit.Key[0];
		if (Field != TEXT("skeleton") && Field != TEXT("target_mesh")) continue;
		FString Path;
		bool Delete = false;
		if (!DeleteValue(Edit.Desired, Delete, Edit.Key, Issue)) return false;
		if (Field == TEXT("target_mesh") && (Delete || (Edit.Desired && Edit.Desired->Type == EJson::Null)))
			Source.Mesh = nullptr;
		else
		{
			if (Edit.Key.Num() != 1 || !Edit.Desired || !Edit.Desired->TryGetString(Path))
				return Invalid(Issue, Edit.Key, TEXT("A native asset reference is required."));
			if (Field == TEXT("skeleton"))
			{
				if (!ResolveReference(Path, Field, Source.Skeleton, Issue)) return false;
			}
			else if (!ResolveReference(Path, Field, Source.Mesh, Issue)) return false;
		}
	}
	if (Source.Mesh && Source.Mesh->GetSkeleton() != Source.Skeleton)
		return Invalid(Issue, {TEXT("target_mesh")}, TEXT("The selected mesh uses a different skeleton."));

	const auto& Ref = Source.Skeleton->GetReferenceSkeleton();
	TMap<FString, FObject> ChangedBones;
	for (const auto& Edit : Edits)
	{
		const FString& Field = Edit.Key[0];
		if (Field == TEXT("skeleton") || Field == TEXT("target_mesh")) continue;
		bool Delete = false;
		if (!DeleteValue(Edit.Desired, Delete, Edit.Key, Issue)) return false;
		const FValue Desired = Delete ? nullptr : Edit.Desired;
		if (Field == TEXT("bones"))
		{
			if (Edit.Key.Num() < 2) return Invalid(Issue, Edit.Key, TEXT("Choose a bone by its native name."));
			const int32 Index = Ref.FindRawBoneIndex(FName(*Edit.Key[1]));
			if (Index == INDEX_NONE) return Invalid(Issue, Edit.Key, TEXT("The referenced Skeleton has no such raw bone."));
			const FString Name = Ref.GetRawRefBoneInfo()[Index].Name.ToString();
			if (Edit.Key[1] != Name) return Invalid(Issue, Edit.Key, FString::Printf(TEXT("The native bone already has an entry named '%s'."), *Name));
			FObject& Row = ChangedBones.FindOrAdd(Name);
			if (!Row)
			{
				const FObject Old = ObjectField(*BoneOverrides, Name);
				Row = Old ? MakeShared<FJsonObject>(*Old) : MakeShared<FJsonObject>();
			}
			if (Edit.Key.Num() == 2)
			{
				if (!Desired) Row = MakeShared<FJsonObject>();
				else if (Desired->Type == EJson::Object) Row->Values.Append(Desired->AsObject()->Values);
				else return Invalid(Issue, Edit.Key, TEXT("A bone definition must be an object."));
			}
			else
			{
				TArray<FString> Relative(Edit.Key.GetData() + 2, Edit.Key.Num() - 2);
				WriteDraftValue(Row, Relative, Desired);
			}
		}
		else if (Field == TEXT("version"))
			return Invalid(Issue, Edit.Key, TEXT("The supported definition format version is 1."));
		else if (Field == TEXT("reference_pose") || Field == TEXT("calibration") || Field == TEXT("couplings") || Field == TEXT("defaults") || Field == TEXT("physics"))
			WriteDraftValue(Fields, Edit.Key, Desired);
		else return Invalid(Issue, Edit.Key, TEXT("Unknown skeleton definition field."));
	}
	for (auto& Change : ChangedBones)
	{
		if (!ValidateBone(Change.Key, Change.Value, Issue)) return false;
		for (const auto& Default : Defaults->Values)
		{
			const auto Actual = Change.Value->TryGetField(Default.Key);
			if (Actual && FJsonValue::CompareEqual(*Actual, *Default.Value)) Change.Value->RemoveField(Default.Key);
		}
		if (Change.Value->Values.IsEmpty()) BoneOverrides->RemoveField(Change.Key);
		else BoneOverrides->SetObjectField(Change.Key, Change.Value);
	}
	if (OriginalSkeleton != Source.Skeleton)
	{
		for (const auto& Row : BoneOverrides->Values)
			if (Ref.FindRawBoneIndex(FName(*Row.Key)) == INDEX_NONE)
				return Invalid(Issue, {TEXT("bones"), UaiJson::Name(Row.Key)}, TEXT("The replacement skeleton lacks an authored bone."));
	}
	if (BoneOverrides->Values.IsEmpty()) Fields->RemoveField(TEXT("bones"));
	else Fields->SetObjectField(TEXT("bones"), BoneOverrides);
	for (const TCHAR* Name : {TEXT("calibration"), TEXT("couplings"), TEXT("defaults"), TEXT("reference_pose"), TEXT("physics")})
	{
		if (!Fields->HasField(Name)) continue;
		const auto Block = ObjectField(*Fields, Name);
		if (!Block) return Invalid(Issue, {Name}, TEXT("Expected an object."));
		if (Block->Values.IsEmpty()) Fields->RemoveField(Name);
	}
	if (const auto Pose = ObjectField(*Fields, TEXT("reference_pose")))
	{
		FString Origin;
		if (Pose->Values.Num() != 1 || !Pose->TryGetStringField(TEXT("source"), Origin)
			|| (Origin != TEXT("skeleton") && Origin != TEXT("mesh")) || (Origin == TEXT("mesh") && !Source.Mesh))
			return Invalid(Issue, {TEXT("reference_pose"), TEXT("source")}, TEXT("Choose skeleton, or mesh with a target_mesh."));
		if (Origin == TEXT("skeleton")) Fields->RemoveField(TEXT("reference_pose"));
	}
	if (const auto Global = ObjectField(*Fields, TEXT("defaults")))
	{
		double Stiffness = 0;
		if (Global->Values.Num() != 1 || !Global->HasTypedField<EJson::Number>(TEXT("stiffness"))
			|| !Global->TryGetNumberField(TEXT("stiffness"), Stiffness) || !(Stiffness >= 0 && Stiffness <= 1))
			return Invalid(Issue, {TEXT("defaults"), TEXT("stiffness")}, TEXT("Choose a default stiffness between 0 and 1."));
	}

	const bool Rebind = Source.Skeleton != OriginalSkeleton || Source.Mesh != OriginalMesh ||
		Edits.ContainsByPredicate([](const FDocumentEdit& E){ return !E.Key.IsEmpty() && E.Key[0] == TEXT("reference_pose"); });
	const bool RulesAffected = Rebind || Edits.ContainsByPredicate([](const FDocumentEdit& E)
	{
		if (E.Key.IsEmpty()) return false;
		if (E.Key[0] == TEXT("couplings")) return true;
		return E.Key[0] == TEXT("bones") && (E.Key.Num() < 3 || (E.Key[2] != TEXT("stiffness") && E.Key[2] != TEXT("rest")));
	});
	bool CompileRules = RulesAffected && Fields->HasField(TEXT("couplings"));
	if (RulesAffected && !CompileRules)
	{
		for (const auto& Pair : BoneOverrides->Values)
		{
			const auto Row = Pair.Value->AsObject();
			if (Row && (Row->HasField(TEXT("limits")) || Row->HasField(TEXT("derived")) || Row->HasField(TEXT("margin"))))
			{ CompileRules = true; break; }
		}
	}
	const bool PhysicsAffected = (Fields->HasField(TEXT("physics")) && (Rebind || !ChangedBones.IsEmpty())) ||
		Edits.ContainsByPredicate([](const FDocumentEdit& E){ return !E.Key.IsEmpty() && E.Key[0] == TEXT("physics"); });
	if (Rebind || !ChangedBones.IsEmpty() || CompileRules || PhysicsAffected)
	{
		TArray<FName> Selected;
		if (!Rebind && !CompileRules && !PhysicsAffected)
			for (const auto& Change : ChangedBones) Selected.Emplace(*Change.Key);
		FCompiledSkeletonDefinition Compiled;
		if (!FCompiledSkeletonDefinition::Compile(*Source.Skeleton, Source.Mesh, Source.Mesh, *Fields, Selected, Compiled, Issue)) return false;
		if (CompileRules)
		{
			FConstraintProgram Program;
			if (!FConstraintProgram::Compile(MoveTemp(Compiled), *Fields, {}, {}, Program, Issue)) return false;
		}
	}

	auto Write = MakeUnique<DomainAdapters::AssetSimple::FReflectionDraftWrite>();
	auto& Request = Write->Request;
	Request.TypeId = Type;
	Request.AssetPath = Target.Package;
	Request.Operation = Target.Create ? UeAgentApplyInputContract::EOperation::Create : UeAgentApplyInputContract::EOperation::Update;
	Request.bCompactValues = true;
	Request.bSave = true;
	Request.bEmitEditorNotifications = true;
	auto RefValue = [](UObject* Object) -> FValue
	{
		if (!Object) return MakeShared<FJsonValueNull>();
		return MakeShared<FJsonValueString>(FDraftBindings::AuthoredPath(Object->GetPathName()));
	};
	if (Target.Create || OriginalSkeleton != Source.Skeleton)
		AddProperty(Request, GET_MEMBER_NAME_CHECKED(UUeAgentSkeletonDefinition, Skeleton), RefValue(Source.Skeleton));
	if ((Target.Create && Source.Mesh) || OriginalMesh != Source.Mesh)
		AddProperty(Request, GET_MEMBER_NAME_CHECKED(UUeAgentSkeletonDefinition, TargetMesh), RefValue(Source.Mesh));
	if (!FJsonValue::CompareEqual(FJsonValueObject(Fields), FJsonValueObject(MakeShared<FJsonObject>(*Source.Overrides))))
	{
		FString Encoded;
		if (!Fields->Values.IsEmpty() && !FJsonSerializer::Serialize(Fields,
			TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Encoded)))
			return Invalid(Issue, {}, TEXT("The authored fields could not be serialized."));
		AddProperty(Request, GET_MEMBER_NAME_CHECKED(UUeAgentSkeletonDefinition, AuthoringOverrides), MakeShared<FJsonValueString>(Encoded));
	}
	Contract::FDiagnostic Error;
	if (!UeAgentReflectionAuthoring::RegisterAuthoring(Error))
	{
		Issue = {Error.Code, Error.PublicMessage};
		return false;
	}
	UeAgentReflectionAuthoring::FAssetApplyResult Checked;
	if (!UeAgentReflectionAuthoring::CheckAssetDraft(Request, Checked))
	{
		Issue = {Checked.Diagnostic.Code, Checked.Diagnostic.PublicMessage};
		return false;
	}
	BoneAuthoring::Source::PreparedDefinition(Target.Package,Source.Skeleton,Source.Mesh,Fields);
		BoneAuthoring::Output::StageSelected(Request,Write->Bindings);
	Out = MoveTemp(Write);
	return true;
}
}

void RegisterSkeletonDefinitionDraft()
{
	AssetEdit::RegisterProvider(MakeShared<FDefinitionDraft>());
}

void UnregisterSkeletonDefinitionDraft()
{
	AssetEdit::UnregisterProvider(Type);
}
}
