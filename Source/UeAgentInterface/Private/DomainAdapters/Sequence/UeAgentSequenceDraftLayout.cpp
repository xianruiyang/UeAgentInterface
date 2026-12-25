#include "DomainAdapters/Sequence/UeAgentSequenceDraftLayout.h"
#include "Utilities/AuthoringCore/UeAgentNativeDraftDiagnostic.h"
#include "UeAgentDocumentProvider.h"
#include "Core/HjsonWorkspace/UeAgentHjsonWorkspace.h"
#include "Core/HjsonWorkspace/UeAgentKeyedItemAuthoringProjection.h"
#include "Core/StateSemantic/UeAgentCanonicalValueJson.h"
#include "DomainAdapters/TimelineAnimation/UeAgentTimelineAnimationNative.h"
#include "Serialization/JsonSerializer.h"

namespace UE::UAI::DomainAdapters::Sequence
{
using namespace HjsonWorkspace;
using namespace StateSemantic;
using FObject=TSharedPtr<FJsonObject>;
using FValue=TSharedPtr<FJsonValue>;
namespace
{
bool Failed(AssetEdit::FIssue& Issue,const Contract::FDiagnostic& Cause)
{
	return AssetEdit::NativeDraftError(Issue, Cause);
}
}
bool TransformDraft(const FObject& Native,const FObject& Edited,FObject& Result,AssetEdit::FIssue& Issue)
{
	auto Resources=MakeSemanticWorkspaceResourceTracker();
	const FKeyedItemProjectionContract* Collections[]={&GetLevelSequenceBindingProjectionContract(),&GetLevelSequenceRootScalarTrackProjectionContract(),&GetLevelSequenceFolderProjectionContract()};
	FUeAgentCanonicalValuePtr Captured[3],Desired[3];
	FKeyedItemReferenceContext References;
	Contract::FDiagnostic Cause;
	for (int32 I=0;I<3;++I)
	{
		const auto& Field=Collections[I]->RootField;
		if (!Native->HasField(Field)) continue;
		if (!CanonicalJson::TryFromJsonValue(Native->TryGetField(Field),Resources,Captured[I],Cause)) return Failed(Issue,Cause);
		if (Edited && !CanonicalJson::TryFromJsonValue(Edited->TryGetField(Field),Resources,Desired[I],Cause)) return Failed(Issue,Cause);
		References.Add(Field,{Collections[I],Captured[I].Get(),Desired[I].Get(),false});
	}
	Result=MakeShared<FJsonObject>();
	Result->Values=(Edited ? Edited : Native)->Values;
	for (int32 I=0;I<3;++I)
	{
		if (!Captured[I]) continue;
		const auto& Contract=*Collections[I];
		bool Changed=false;
		FWorkspaceError Error;
		FUeAgentCanonicalValuePtr Projected;
		const bool Ok=Edited
			? TryResolveKeyedItemDesiredState(*Desired[I],*Captured[I],Contract.RootField,Contract,nullptr,Resources,Projected,Changed,Error,nullptr,EKeyedItemInputKind::VisibleDesiredState,&References)
			: TryProjectKeyedItemVisibleValue(Contract.RootField,*Captured[I],Contract,Resources,Projected,Error,EKeyedItemProjectionInputKind::CapturedItems,&References);
		if (!Ok) return Failed(Issue,Error.GetDiagnostic());
		FValue Field;
		if (!CanonicalJson::TryToJsonValue(*Projected,Field,Cause)) return Failed(Issue,Cause);
		Result->SetField(Contract.RootField,Field);
	}
	return true;
}
bool FindTracks(const AssetEdit::FTarget& Target,const FJsonObject& Query,const TArray<FString>& Key,const FJsonObject* Document,
	FObject& Result,AssetEdit::FIssue& Issue)
{
	FString Search,Property,Object,Payload;
	Query.TryGetStringField(TEXT("text"),Search);
	const FObject* Select=nullptr;
	if (Query.TryGetObjectField(TEXT("select"),Select)) (*Select)->TryGetStringField(TEXT("property_path"),Property);
	if (Key.Num()==4 && Document)
	{
		const FObject* Scene=nullptr;
		const FObject* Bindings=nullptr;
		const FObject* Binding=nullptr;
		if (Document->TryGetObjectField(Key[0],Scene) && (*Scene)->TryGetObjectField(Key[1],Bindings) && (*Bindings)->TryGetObjectField(Key[2],Binding)) (*Binding)->TryGetStringField(TEXT("object_ref"),Object);
	}
	Contract::FDiagnostic Cause;
	if (!::UE::UAI::DomainAdapters::TimelineAnimation::TryQueryLevelSequenceTrackCandidates(Target.Package,Search,Object,Property,Payload,Cause)) return Failed(Issue,Cause);
	FObject Native;
	const auto Reader=TJsonReaderFactory<>::Create(Payload);
	if (!FJsonSerializer::Deserialize(Reader,Native) || !Native) {Issue={TEXT("invalid_track_catalog"),TEXT("The native track catalog could not be read.")};return false;}
	TArray<FValue> Rows;
	TArray<FString> Names;
	Native->TryGetStringArrayField(TEXT("names"),Names);
	bool Template=false;Query.TryGetBoolField(TEXT("template"),Template);
	const FObject* At=nullptr;Query.TryGetObjectField(TEXT("at"),At);
	for (const auto& Name:Names)
	{
		auto Row=MakeShared<FJsonObject>();
		Row->SetStringField(TEXT("name"),Name);
		if (Template)
		{
			auto Entries=MakeShared<FJsonObject>();
			if (!Property.IsEmpty()) Row->SetStringField(TEXT("property_path"),Property);
			Entries->SetObjectField(Name,Row);
			Row=MakeShared<FJsonObject>();Row->SetObjectField(TEXT("entry"),Entries);
			if (At) Row->SetObjectField(TEXT("into"),*At);
		}
		Rows.Add(MakeShared<FJsonValueObject>(Row));
	}
	Result=MakeShared<FJsonObject>();Result->SetArrayField(TEXT("items"),Rows);return true;
}
bool FindSectionOrKey(const FObject& Native,const FJsonObject& Query,const TArray<FString>& Key,FObject& Result,AssetEdit::FIssue& Issue)
{
	FObject Visible;
	if (!TransformDraft(Native,nullptr,Visible,Issue)) return false;
	auto Path=Key;Path.RemoveAt(0);
	auto Existing=AssetEdit::ReadDraftValue(Visible,Path);
	if (!Existing || Existing->Type!=EJson::Object)
	{Issue={TEXT("location_not_found"),TEXT("Select the sections of a native track or the keys of an actual channel."),Key};return false;}
	const FString Kind=Key.Last()==TEXT("sections") ? TEXT("Section") : TEXT("Key");
	int32 Number=1;FString Alias;
	do {Alias=Kind+FString::FromInt(Number++);} while (Existing->AsObject()->HasField(Alias));
	Existing->AsObject()->SetObjectField(Alias,MakeShared<FJsonObject>());
	FObject Actual,Projected;
	if (!TransformDraft(Native,Visible,Actual,Issue) || !TransformDraft(Actual,nullptr,Projected,Issue)) return false;
	Path.Add(Alias);
	auto Value=AssetEdit::ReadDraftValue(Projected,Path);
	// Native section and key identity is positional until MovieScene publishes the new member.
	// Some native proxy names are normalized when captured again.
	if (!Value) {Issue={TEXT("native_template_unavailable"),TEXT("The selected track or channel did not supply a native template."),Key};return false;}
	auto Row=MakeShared<FJsonObject>();bool Template=false;Query.TryGetBoolField(TEXT("template"),Template);
	if (Template)
	{
		auto Entry=MakeShared<FJsonObject>();Entry->SetField(Alias,Value);Row->SetObjectField(TEXT("entry"),Entry);
		if (auto At=Query.TryGetField(TEXT("at"))) Row->SetField(TEXT("into"),At);
	}
	else Row->SetStringField(TEXT("name"),Kind);
	Result=MakeShared<FJsonObject>();Result->SetArrayField(TEXT("items"),{MakeShared<FJsonValueObject>(Row)});return true;
}
}
