#include "DomainAdapters/Sequence/UeAgentSequenceAnimation.h"
#include "UeAgentAssetSearchText.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationSource.h"
#include "DomainAdapters/Sequence/UeAgentSequenceAnimationData.h"
#include "DomainAdapters/Sequence/UeAgentSequenceMotion.h"
#include "Channels/MovieSceneFloatChannel.h"
#include "ControlRig.h"
#include "ControlRigObjectBinding.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Editor.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "JsonUtils/JsonPointer.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "Rigs/RigHierarchy.h"
#include "Rigs/FKControlRig.h"
#include "Sequencer/MovieSceneControlRigParameterSection.h"
#include "Sequencer/MovieSceneControlRigParameterTrack.h"
#include "Serialization/JsonSerializer.h"
#include "UniversalObjectLocatorResolveParams.h"
#include "Utilities/AuthoringCore/UeAgentTimelineValueTypes.h"
#include "Utilities/AuthoringCore/UeAgentMovieSceneAuthoring.h"
#include "Utilities/AuthoringCore/UeAgentMovieSceneBindingName.h"
#include "Utilities/AuthoringCore/UeAgentAuthoringDiagnostics.h"
#include "Algo/BinarySearch.h"

namespace UE::UAI::DomainAdapters::Sequence::Animation
{
namespace
{
UUeAgentSequenceAnimationData* Data(ULevelSequence& Sequence)
{
	return Cast<UUeAgentSequenceAnimationData>(Sequence.GetAssetUserDataOfClass(UUeAgentSequenceAnimationData::StaticClass()));
}
FValue Number(double Value) { return MakeShared<FJsonValueNumber>(Value); }
FValue String(const FString& Value) { return MakeShared<FJsonValueString>(Value); }
FObject Location(const FString& Root, const TArray<FString>& Key)
{
	auto At = MakeShared<FJsonObject>();
	At->SetStringField(TEXT("root"), Root);
	At->SetStringField(TEXT("file"), File);
	TArray<FValue> Path;
	for (const FString& Part : Key) Path.Add(String(Part));
	At->SetArrayField(TEXT("key"), Path);
	return At;
}
FString Unit(const FString& Name)
{
	if (Name == TEXT("position")) return TEXT("cm");
	if (Name == TEXT("rotation")) return TEXT("degrees (roll, pitch, yaw)");
	return TEXT("unitless");
}
const FRigTarget* FindTarget(const TArray<FRigTarget>& Rigs, const FString& Name)
{
	return Rigs.FindByPredicate([&](const FRigTarget& Rig){ return Rig.Alias == Name; });
}
FRigControlElement* FindControl(const FRigTarget& Rig, const FString& Name)
{
	return Rig.Rig->GetHierarchy()->Find<FRigControlElement>(FRigElementKey(FName(*Name), ERigElementType::Control));
}
TArray<FControlComponent> Available(const FRigTarget& Target, const FRigControlElement& Control)
{
	TArray<FControlComponent> All;
	for (auto* Section : Target.Sections)
	{
		TArray<FControlComponent> Current;
		Components(*Section, Control, Current);
		for (auto& Component : Current)
			if (!All.ContainsByPredicate([&](const auto& Item){ return Item.Name == Component.Name; }))
				All.Add(MoveTemp(Component));
	}
	return All;
}
UObject* ResolvePossessed(ULevelSequence& Sequence,FGuid Guid,UWorld& World,TSet<FGuid>& Visited)
{
	return BoneAuthoring::Source::ResolveBoundObject(Sequence,Guid,World,Visited,false);
}
void RestoreFKHierarchy(ULevelSequence& Sequence,UMovieSceneControlRigParameterTrack& Track,FGuid Guid)
{
	auto* Rig=Track.GetControlRig();
	if(!Rig || Rig->GetClass()!=UFKControlRig::StaticClass() || !Rig->GetHierarchy() ||
		!Rig->GetHierarchy()->GetControls().IsEmpty()) return;
	UWorld* World=GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	if(!World) return;
	TSet<FGuid> Visited;
	UObject* Object=ResolvePossessed(Sequence,Guid,*World,Visited);
	auto* Mesh=Cast<USkeletalMeshComponent>(Object);
	if(auto* Actor=Cast<AActor>(Object))
	{
		TInlineComponentArray<USkeletalMeshComponent*> Meshes(Actor);
		if(Meshes.Num()==1) Mesh=Meshes[0];
	}
	if(!Mesh || Mesh->GetWorld()!=World || !Mesh->IsRegistered() || !Mesh->GetSkeletalMeshAsset()) return;
	// FK controls are built by UFKControlRig::Initialize from its bound mesh.
	// Its transient binding is empty during native track PostLoad. Restore the
	// hierarchy and rebuild the channel proxy over the existing parameter arrays.
	Rig->SetObjectBinding(MakeShared<FControlRigObjectBinding>());
	Rig->GetObjectBinding()->BindToObject(Mesh);
	Rig->GetDataSourceRegistry()->RegisterDataSource(UControlRig::OwnerComponent,Mesh);
	Rig->Initialize();
	for(auto* Section:Track.GetAllSections()) if(auto* Native=Cast<UMovieSceneControlRigParameterSection>(Section))
		Native->ReconstructChannelProxy();
}
}

void Discover(ULevelSequence& Sequence, TArray<FRigTarget>& Targets)
{
	Targets.Reset();
	if (!Sequence.GetMovieScene()) return;
	const auto* Source = Data(Sequence);
	for (const FMovieSceneBinding& Binding : Sequence.GetMovieScene()->GetBindings())
	{
		for (auto* NativeTrack : Binding.GetTracks())
		{
			auto* Track = Cast<UMovieSceneControlRigParameterTrack>(NativeTrack);
			if (!Track) continue;
			RestoreFKHierarchy(Sequence,*Track,Binding.GetObjectGuid());
			auto* Rig = Track->GetControlRig();
			if (!Rig || !Rig->GetHierarchy()) continue;
			FRigTarget Target;
			Target.Rig = Rig;
			Target.BindingName = UeAgentTimeline::NativeBindingName(*Sequence.GetMovieScene(), Binding);
			Target.BindingId = Binding.GetObjectGuid();
			Target.NativeId = Binding.GetObjectGuid().ToString() + TEXT("/") + Track->GetName() + TEXT("/") + Rig->GetClass()->GetPathName();
			Target.Alias=Target.BindingName+TEXT(" / ")+Track->GetDisplayName().ToString();
			for (auto* Section : Track->GetAllSections())
				if (auto* RigSection = Cast<UMovieSceneControlRigParameterSection>(Section))
					if (RigSection->IsActive()) Target.Sections.Add(RigSection);
			if (!Target.Sections.IsEmpty()) Targets.Add(MoveTemp(Target));
		}
	}
	Targets.Sort([](const auto& A,const auto& B){return A.NativeId<B.NativeId;});
	TSet<FString> Taken;
	if (Source) for (const auto& Pair:Source->TargetIds) Taken.Add(Pair.Key);
	for (auto& Target:Targets)
	{
		if (Source) if (const auto* Existing=Source->TargetIds.FindKey(Target.NativeId)) {Target.Alias=*Existing;continue;}
		const FString Base=Target.Alias;
		for (int32 Suffix=2;Taken.Contains(Target.Alias);++Suffix) Target.Alias=FString::Printf(TEXT("%s #%d"),*Base,Suffix);
		Taken.Add(Target.Alias);
	}
}

void Components(UMovieSceneControlRigParameterSection& Section, const FRigControlElement& Control, TArray<FControlComponent>& Out)
{
	const FName Name = Control.GetKey().Name;
	const auto Matches = [Name](const auto& Row){ return Row.ParameterName == Name; };
	auto Add = [&](const FString& Component, TArray<FMovieSceneFloatChannel*> Axes)
	{
		Out.Add({Component, Unit(Component), MoveTemp(Axes)});
	};
	if (auto* Transform = Section.GetTransformParameterNamesAndCurves().FindByPredicate(Matches))
	{
		Add(TEXT("position"), {&Transform->Translation[0], &Transform->Translation[1], &Transform->Translation[2]});
		Add(TEXT("rotation"), {&Transform->Rotation[0], &Transform->Rotation[1], &Transform->Rotation[2]});
		if (Control.Settings.ControlType != ERigControlType::TransformNoScale)
			Add(TEXT("scale"), {&Transform->Scale[0], &Transform->Scale[1], &Transform->Scale[2]});
	}
	else if (auto* Vector = Section.GetVectorParameterNamesAndCurves().FindByPredicate(Matches))
	{
		const auto Type = Control.Settings.ControlType;
		Add(Type == ERigControlType::Rotator ? TEXT("rotation") : Type == ERigControlType::Scale ? TEXT("scale") : TEXT("position"),
			{&Vector->XCurve, &Vector->YCurve, &Vector->ZCurve});
	}
	else if (auto* Vector2D = Section.GetVector2DParameterNamesAndCurves().FindByPredicate(Matches))
		Add(TEXT("value"), {&Vector2D->XCurve, &Vector2D->YCurve});
	else if (auto* Scalar = Section.GetScalarParameterNamesAndCurves().FindByPredicate(Matches))
		Add(TEXT("value"), {&Scalar->ParameterCurve});
}

bool Read(ULevelSequence& Sequence, FObject& Out, AssetEdit::FIssue& Issue)
{
	Out = MakeShared<FJsonObject>();
	if (const auto* Source = Data(Sequence))
	{
		if (FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Source->SourceJson), Out) && Out.IsValid()) return true;
		Issue = {TEXT("animation_source_unreadable"), TEXT("The Sequence's stored animation source could not be decoded.")};
		Issue.File = File;
		return false;
	}
	for (const TCHAR* Name : {TEXT("events"), TEXT("targets"), TEXT("contacts")})
		Out->SetObjectField(Name, MakeShared<FJsonObject>());
	return true;
}

bool ReadShared(ULevelSequence& Sequence,TSharedPtr<const FJsonObject>& Out,AssetEdit::FIssue& Issue)
{
	auto* Source=Data(Sequence);
	if(!Source) { FObject Empty; if(!Read(Sequence,Empty,Issue)) return false; Out=Empty; return true; }
	if(!Source->CachedSource || Source->CachedSourceJson!=Source->SourceJson)
	{
		FObject Parsed;
		if(!Read(Sequence,Parsed,Issue)) return false;
		Source->CachedSource=MoveTemp(Parsed);
		Source->CachedSourceJson=Source->SourceJson;
	}
	Out=Source->CachedSource;
	return true;
}
bool Time(const ULevelSequence& Sequence, const FValue& Value, const FObject& Events, FFrameNumber& Out)
{
	if (!Value || !Sequence.GetMovieScene()) return false;
	if (Value->Type == EJson::Object)
	{
		FString Text;
		const auto Object = Value->AsObject();
		if (Object->Values.Num() != 1) return false;
		if (Object->TryGetStringField(TEXT("tick"), Text)) return LexTryParseString(Out.Value, *Text);
		return Events && Object->TryGetStringField(TEXT("event"), Text) && Time(Sequence, Events->TryGetField(Text), nullptr, Out);
	}
	if (Value->Type != EJson::Number) return false;
	const auto* Scene = Sequence.GetMovieScene();
	const double Tick = Value->AsNumber() * Scene->GetTickResolution().AsDecimal() / Scene->GetDisplayRate().AsDecimal();
	if (!FMath::IsFinite(Tick) || Tick < MIN_int32 || Tick > MAX_int32 || FMath::Abs(Tick - FMath::RoundToDouble(Tick)) > 1.e-7) return false;
	Out = FFrameNumber(static_cast<int32>(FMath::RoundToDouble(Tick)));
	return true;
}
FValue DisplayFrame(const ULevelSequence& Sequence, FFrameNumber Tick)
{
	const auto* Scene = Sequence.GetMovieScene();
	return Number(Tick.Value * Scene->GetDisplayRate().AsDecimal() / Scene->GetTickResolution().AsDecimal());
}

bool Seed(ULevelSequence& Sequence, const TArray<FString>& Key, const FObject& Document)
{
	if(!Key.IsEmpty() && Key[0]==TEXT("bone_animation")) return BoneAuthoring::Source::Seed(Sequence,Key,Document);
	if (Key.Num() < 4 || Key.Num() > 5 || Key[0] != TEXT("targets") || Key[2] != TEXT("controls")) return false;
	TArray<FRigTarget> Targets;
	Discover(Sequence, Targets);
	const auto* Rig = FindTarget(Targets, Key[1]);
	const auto* Control = Rig ? FindControl(*Rig, Key[3]) : nullptr;
	if (!Control) return false;
	const auto Channels = Available(*Rig, *Control);
	if (Channels.IsEmpty() || (Key.Num() == 5 && !Channels.ContainsByPredicate([&](const auto& C){ return C.Name == Key[4]; }))) return false;
	const TArray<FString> RangePath{Key[0], Key[1], TEXT("range")};
	if (!AssetEdit::ReadDraftValue(Document, RangePath))
	{
		const auto Range = Sequence.GetMovieScene()->GetPlaybackRange();
		if (!Range.HasLowerBound() || !Range.HasUpperBound()) return false;
		AssetEdit::WriteDraftValue(Document, RangePath, MakeShared<FJsonValueArray>(TArray<FValue>{
			DisplayFrame(Sequence, Range.GetLowerBoundValue()), DisplayFrame(Sequence, Range.GetUpperBoundValue())}));
	}
	for (const auto& C : Channels)
	{
		if (Key.Num() == 5 && Key[4] != C.Name) continue;
		const TArray<FString> Path{Key[0], Key[1], Key[2], Key[3], C.Name};
		if (!AssetEdit::ReadDraftValue(Document, Path))
			AssetEdit::WriteDraftValue(Document, Path, MakeShared<FJsonValueObject>(MakeShared<FJsonObject>()));
	}
	return true;
}

void LocateIssue(const Contract::FDiagnostic& Error, AssetEdit::FIssue& Issue)
{
	if (Error.Source.SourceFile != File && Error.Stage != TEXT("animation_solve")) return;
	Issue.File=File;
	Issue.ConstraintEvidence=Error.Verification;
	const FString& Pointer=Error.PropertyPath.StartsWith(TEXT("/")) ? Error.PropertyPath : Error.Source.JsonPath;
	if (!Pointer.StartsWith(TEXT("/"))) return;
	Issue.Key.Reset();
	Pointer.Mid(1).ParseIntoArray(Issue.Key,TEXT("/"),false);
	for (auto& Part:Issue.Key) Part=Json::FJsonPointer::UnescapePart(Part);
}

namespace
{
bool AddRuleSample(ULevelSequence& Sequence, const FJsonObject& Request, const FObject& Document,
	const TArray<FString>& Key, bool bDraft, const FObject& Row, AssetEdit::FIssue& Issue)
{
	const auto When = Request.TryGetField(TEXT("_sample_frame"));
	if (!When) return true;
	FFrameTime Tick;
	FFrameNumber Locked;
	if (Time(Sequence, When, Object(Document, TEXT("events")), Locked)) Tick = Locked;
	else if (When->Type == EJson::Number && FMath::IsFinite(When->AsNumber()))
	{
		const auto* Scene = Sequence.GetMovieScene();
		const double Value = When->AsNumber() * Scene->GetTickResolution().AsDecimal() / Scene->GetDisplayRate().AsDecimal();
		if (Value < MIN_int32 || Value > MAX_int32) {Issue={TEXT("invalid_animation_frame"),TEXT("The sample lies outside the native clock."),Key};return false;}
		Tick = FFrameTime::FromDecimal(Value);
	}
	else {Issue={TEXT("invalid_animation_frame"),TEXT("Choose a display frame or an exact native tick."),Key};return false;}

	Contract::FDiagnostic Error;
	auto* Evaluated = bDraft ? Preview(Sequence,Document,Error) : &Sequence;
	if (!Evaluated) {Issue={Error.Code,Error.PublicMessage,Key};LocateIssue(Error,Issue);return false;}
	FObject Observation;
	if (Key[0] == TEXT("contacts"))
	{
		const FObject* Points = nullptr;
		Request.TryGetObjectField(TEXT("_sample_points"), Points);
		if (!SampleContact(*Evaluated, Document, Key, Tick, Points ? *Points : nullptr, Observation, Issue)) return false;
	}
	else if (!Sample(*Evaluated, Document, Key, Tick, Observation, Issue)) return false;
	Row->SetObjectField(TEXT("sample"), Observation);
	return true;
}
}

bool Query(ULevelSequence& Sequence, const FJsonObject& Request, const TArray<FString>& Key, const FJsonObject* Draft,
	FObject& Result, AssetEdit::FIssue& Issue)
{
	FString Kind;
	if (Key.IsEmpty() && Request.TryGetStringField(TEXT("_kind_filter"),Kind) && Kind==TEXT("participant"))
		return BoneAuthoring::Source::Query(Sequence,Request,{TEXT("physics_scene"),TEXT("participants")},Draft,Result,Issue);
	if((!Key.IsEmpty() && (Key[0]==TEXT("bone_animation") || Key[0]==TEXT("events") || Key[0]==TEXT("physics_scene"))) ||
		(Request.TryGetStringField(TEXT("_kind_filter"),Kind) && Kind==TEXT("bone")))
		return BoneAuthoring::Source::Query(Sequence,Request,Key,Draft,Result,Issue);
	FString Root = Sequence.GetPackage()->GetName(), Text, Want = TEXT("existing");
	const FObject* At = nullptr;
	if (Request.TryGetObjectField(TEXT("at"), At)) (*At)->TryGetStringField(TEXT("root"), Root);
	else Request.TryGetStringField(TEXT("at"), Root);
	Request.TryGetStringField(TEXT("text"), Text);
	const UE::UAI::FAssetSearchText SearchText(Text);
	Request.TryGetStringField(TEXT("want"), Want);
	Result = MakeShared<FJsonObject>();
	if (Want == TEXT("rules") && Key.Num()==2 && Key[0]==TEXT("contacts"))
	{
		FObject Current;
		if (Draft) Current = MakeShared<FJsonObject>(*Draft);
		else if (!Read(Sequence, Current, Issue)) return false;
		const auto Contact = Object(Object(Current,TEXT("contacts")), *Key[1]);
		if (!Contact) {Issue={TEXT("animation_contact_unresolved"),TEXT("Select an existing named contact."),Key};return false;}
		auto Rule = MakeShared<FJsonObject>();
		Rule->SetObjectField(TEXT("at"), Location(Root,Key));
		Rule->SetObjectField(TEXT("value"), Contact);
		if (!AddRuleSample(Sequence, Request, Current, Key, Draft!=nullptr, Rule, Issue)) return false;
		Result->SetObjectField(TEXT("rule"), Rule);
		return true;
	}
	TArray<FRigTarget> Targets;
	Discover(Sequence, Targets);
	TArray<FValue> Items;
	for (const FRigTarget& Target : Targets)
	{
		if (Key.Num() >= 2 && (Key[0] != TEXT("targets") || Key[1] != Target.Alias)) continue;
		auto* Hierarchy = Target.Rig->GetHierarchy();
		for (const auto* Control : Hierarchy->GetControls())
		{
			const FString Name = Control->GetName();
			if (Key.Num() >= 4 && Key[3] != Name) continue;
			if (!SearchText.MatchesAny({Name,Hierarchy->GetDisplayNameForUI(Control).ToString()})) continue;
			const auto Channels = Available(Target, *Control);
			if (Channels.IsEmpty()) continue;
			const TArray<FString> ControlKey{TEXT("targets"), Target.Alias, TEXT("controls"), Name};
			auto Row = MakeShared<FJsonObject>();
			Row->SetObjectField(TEXT("at"), Location(Root, ControlKey));
			Row->SetStringField(TEXT("_kind"), TEXT("rig_control"));
			Row->SetStringField(TEXT("binding"), Target.BindingName);
			Row->SetStringField(TEXT("rig"), Target.Rig->GetClass()->GetPathName());
			TArray<FValue> Names;
			for (const auto& C : Channels) Names.Add(String(C.Name));
			Row->SetArrayField(TEXT("components"), Names);
			if (Want == TEXT("rules") && Key.Num() >= 4)
			{
				Row->RemoveField(TEXT("_kind"));
				Row->SetStringField(TEXT("space"), TEXT("control_local"));
				Row->SetStringField(TEXT("time_unit"), TEXT("display_frame"));
				Row->SetStringField(TEXT("graph_joint_limits"), TEXT("unknown"));
				auto GraphEvidence=MakeShared<FJsonObject>();
				GraphEvidence->SetStringField(TEXT("classification"),TEXT("constraint_unknown"));
				GraphEvidence->SetStringField(TEXT("missing"),TEXT("The bound Rig does not expose a complete graph joint-limit region through control settings. Query the component input_axes for the readable native input limits."));
				Row->SetObjectField(TEXT("graph_constraint_evidence"),GraphEvidence);
				if (const FName Bone=NativeFKBone(*Target.Rig,Control->GetFName()); !Bone.IsNone())
				{
					Row->SetStringField(TEXT("driven_bone"),Bone.ToString());
					Row->SetStringField(TEXT("mapping_source"),TEXT("native_fk_forward_solve"));
				}
				FObject Current;
				if (Draft) Current = MakeShared<FJsonObject>(*Draft);
				else if (!Read(Sequence,Current,Issue)) return false;
				if (auto Recorded = AssetEdit::ReadDraftValue(Current,Key)) Row->SetField(TEXT("value"),Recorded);
				if (!Draft)
					if (const auto* Saved=Data(Sequence))
					{
						FString Pointer;
						for (const auto& Part:Key) Pointer+=TEXT("/")+Json::FJsonPointer::EscapePart(Part);
						TArray<FValue> Observations;
						for (const auto& Entry:Saved->FollowObservations)
						{
							if (Entry.Key!=Pointer && !Entry.Key.StartsWith(Pointer+TEXT("/"))) continue;
							FObject Measured;
							if(FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Entry.Value),Measured))
							{
								Measured->RemoveField(TEXT("geometry_sources"));
								Measured->SetStringField(TEXT("measurement_source"),TEXT("last_follow_apply"));
								Measured->SetBoolField(TEXT("evaluated_by_this_query"),false);
								Observations.Add(MakeShared<FJsonValueObject>(Measured));
							}
						}
						if(!Observations.IsEmpty()) Row->SetArrayField(TEXT("collision_review"),Observations);
					}
				const FString Parent = Hierarchy->GetFirstParent(Control->GetKey()).Name.ToString();
				Row->SetStringField(TEXT("parent"), Parent);
				if (Key.Num() >= 5)
				{
					const auto* C = Channels.FindByPredicate([&](const auto& Channel){ return Channel.Name == Key[4]; });
					if (!C) {Issue = {TEXT("component_unavailable"), TEXT("This bound control has no such writable channel."), Key}; return false;}
					Row->SetStringField(TEXT("unit"), C->Unit);
					Row->SetObjectField(TEXT("constraints"), ControlLimits(*Control,C->Name,C->Axes.Num()));
					Row->SetArrayField(TEXT("models"),ModelOptions());
					Row->SetNumberField(TEXT("axes"), C->Axes.Num());
					Row->SetObjectField(TEXT("at"), Location(Root, Key));
				}
				if (!AddRuleSample(Sequence,Request,Current,Key,Draft!=nullptr,Row,Issue)) return false;
				Result->SetObjectField(TEXT("rule"), Row);
				return true;
			}
			if (Want == TEXT("relations"))
			{
				const auto Parent=Hierarchy->GetFirstParent(Control->GetKey());
				if (Parent.Type != ERigElementType::Control) continue;
				auto ParentKey = ControlKey;
				ParentKey.Last() = Parent.Name.ToString();
				Row->SetObjectField(TEXT("at"), Location(Root, ParentKey));
				Row->SetStringField(TEXT("via"), TEXT("parent"));
			}
			Items.Add(MakeShared<FJsonValueObject>(Row));
		}
	}
	Result->SetArrayField(TEXT("items"), Items);
	return true;
}

bool Apply(ULevelSequence& Sequence, const FObject& Document, Contract::FDiagnostic& Error, ULevelSequence* BeforeMovieSceneEdit,
	FSeparationHints* Hints,const Authoring::Timeline::FBoundedTranslationEdit* Translation)
{
	auto* Source = Data(Sequence);
	const bool HadSource=Source!=nullptr;
	TSharedPtr<const FJsonObject> Stored;
	AssetEdit::FIssue ReadIssue;
	if(HadSource && !ReadShared(Sequence,Stored,ReadIssue))
	{
		Error=Contract::FDiagnostic::Failure(ReadIssue.Code,ReadIssue.Message,TEXT("native_readback")); return false;
	}
	FString Encoded;
	if (!FJsonSerializer::Serialize(Document.ToSharedRef(), TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Encoded))) return false;
	Sequence.Modify();
	if (!Source)
	{
		Source = NewObject<UUeAgentSequenceAnimationData>(&Sequence, NAME_None, RF_Transactional);
		Sequence.AddAssetUserData(Source);
	}
	Source->Modify();
	const bool HasDirect=Document->HasField(TEXT("bone_animation")) || (Stored && Stored->HasField(TEXT("bone_animation")));
	auto LegacyValueChanged=[&](const TCHAR* Key)
	{
		auto A=Stored?Stored->TryGetField(Key):nullptr, B=Document->TryGetField(Key);
		if(!A && B && B->Type==EJson::Object && B->AsObject()->Values.IsEmpty()) return false;
		return A!=B && (!A || !B || !FJsonValue::CompareEqual(*A,*B));
	};
	bool RigChanged=LegacyValueChanged(TEXT("targets")) || LegacyValueChanged(TEXT("contacts"));
	if(!RigChanged && LegacyValueChanged(TEXT("events")))
	{
		auto RefChanged=[&](auto&& Self,const FValue& V)->bool
		{
			if(!V) return false;
			if(V->Type==EJson::Array) { for(const auto& C:V->AsArray()) if(Self(Self,C)) return true; }
			else if(V->Type==EJson::Object)
			{
				FString Event;
				if(V->AsObject()->TryGetStringField(TEXT("event"),Event))
				{
					const FObject *OldEvents=nullptr,*NewEvents=nullptr;
					auto A=Stored && Stored->TryGetObjectField(TEXT("events"),OldEvents)?(*OldEvents)->TryGetField(Event):nullptr;
					auto B=Document->TryGetObjectField(TEXT("events"),NewEvents)?(*NewEvents)->TryGetField(Event):nullptr;
					if(A!=B && (!A || !B || !FJsonValue::CompareEqual(*A,*B))) return true;
				}
				for(const auto& Pair:V->AsObject()->Values) if(Self(Self,Pair.Value)) return true;
			}
			return false;
		};
		RigChanged=RefChanged(RefChanged,Document->TryGetField(TEXT("targets"))) || RefChanged(RefChanged,Document->TryGetField(TEXT("contacts")));
	}
	const bool bSourceChanged=!Source->Generated.IsEmpty() && (HasDirect ? RigChanged :
		(Stored && !FJsonValue::CompareEqual(FJsonValueObject(ConstCastSharedPtr<FJsonObject>(Stored)),FJsonValueObject(Document))));
	if((!HasDirect || RigChanged || BeforeMovieSceneEdit) &&
		!Generate(Sequence,Document,*Source,Error,BeforeMovieSceneEdit,bSourceChanged,Hints,Translation)) return false;
	Source->SourceJson = MoveTemp(Encoded);
	if(HasDirect) BoneAuthoring::Source::StoreIds(Sequence,*Document,Source->BoneBindingIds);
	const FObject* Authored = nullptr;
	if (!HasDirect || RigChanged || BeforeMovieSceneEdit)
	{
		TArray<FRigTarget> Rigs;
		if (Document->TryGetObjectField(TEXT("targets"), Authored) && !(*Authored)->Values.IsEmpty()) Discover(Sequence,Rigs);
		Source->TargetIds.Reset();
		if(Authored)
		for (const auto& Rig : Rigs)
			if ((*Authored)->HasField(Rig.Alias)) Source->TargetIds.Add(Rig.Alias, Rig.NativeId);
	}
	return true;
}
bool Verify(ULevelSequence& Sequence, const FObject& Document, Contract::FDiagnostic& Error)
{
	FObject Actual;
	AssetEdit::FIssue Issue;
	if (Read(Sequence, Actual, Issue) && FJsonValue::CompareEqual(FJsonValueObject(Document), FJsonValueObject(Actual)) && Data(Sequence)) return VerifyTracks(Sequence,*Data(Sequence),Error);
	Error = Contract::FDiagnostic::Failure(TEXT("animation_source_readback_mismatch"), TEXT("The Sequence's authored animation differs from the requested document."), TEXT("native_readback"));
	return false;
}
namespace
{
using namespace Authoring::Timeline;

bool EqualValue(const FValue& A,const FValue& B)
{
	return A==B || (A && B && FJsonValue::CompareEqual(*A,*B));
}

// Match every captured field except the one child collection compared by its native refs below.
bool EqualRecord(const FObject& A,const FObject& B,const TCHAR* Children=nullptr)
{
	if (!A || !B) return false;
	for (const auto& Member:A->Values)
		if ((!Children || UaiJson::Name(Member.Key)!=Children) && !EqualValue(Member.Value,B->TryGetField(Member.Key)))
		{
			UE_LOG(LogTemp,Verbose,TEXT("Mixed Sequence retained the general solve for differing record member %s"),*Member.Key);
			return false;
		}
	for (const auto& Member:B->Values)
		if ((!Children || UaiJson::Name(Member.Key)!=Children) && !A->HasField(Member.Key)) return false;
	return true;
}

bool OnlyTranslationKeys(const FTimelineAnimationStructure& Before,const FTimelineAnimationStructure& After,
	const FString& Binding,const FString& Track,const FString& Section,const FString& Channel)
{
	auto Rate=[](const auto& A,const auto& B){return A.Numerator==B.Numerator && A.Denominator==B.Denominator;};
	auto Bound=[&](const FTimelineAnimationBound& A,const FTimelineAnimationBound& B)
	{
		if (A.Kind!=B.Kind || A.Point.IsSet()!=B.Point.IsSet()) return false;
		return !A.Point.IsSet() || (A.Point->ClockId==B.Point->ClockId && A.Point->Tick==B.Point->Tick &&
			A.Point->State==B.Point->State && Rate(A.Point->Rate,B.Point->Rate));
	};
	const auto& A=Before.PlaybackRange;
	const auto& B=After.PlaybackRange;
	if (!Rate(Before.DisplayRate,After.DisplayRate) || !Rate(Before.TickResolution,After.TickResolution) ||
		A.ClockId!=B.ClockId || A.State!=B.State || !Bound(A.Lower,B.Lower) || !Bound(A.Upper,B.Upper) ||
		Before.Bindings.Num()!=After.Bindings.Num() || Before.RootTracks.Num()!=After.RootTracks.Num() ||
		Before.Folders.IsSet()!=After.Folders.IsSet()) return false;
	if (Before.Folders.IsSet())
	{
		if (Before.Folders->Num()!=After.Folders->Num()) return false;
		for (int32 I=0;I<Before.Folders->Num();++I)
			if (!EqualRecord((*Before.Folders)[I].SourceRecord,(*After.Folders)[I].SourceRecord)) return false;
	}
	for (int32 I=0;I<Before.RootTracks.Num();++I)
		if (!EqualRecord(Before.RootTracks[I].SourceRecord,After.RootTracks[I].SourceRecord)) return false;
	bool Found=false;
	for (int32 I=0;I<Before.Bindings.Num();++I)
	{
		const auto& Old=Before.Bindings[I];
		const auto& New=After.Bindings[I];
		if (Old.BindingRef!=New.BindingRef || !EqualRecord(Old.SourceRecord,New.SourceRecord,
			Old.BindingRef==Binding ? TEXT("tracks") : nullptr)) return false;
		if (Old.BindingRef!=Binding) continue;
		if (Old.BindingKind!=TEXT("possessable") || Old.Tracks.Num()!=New.Tracks.Num()) return false;
		for (int32 T=0;T<Old.Tracks.Num();++T)
		{
			const auto& X=Old.Tracks[T]; const auto& Y=New.Tracks[T];
			if (X.TrackRef!=Y.TrackRef || !EqualRecord(X.SourceRecord,Y.SourceRecord,X.TrackRef==Track ? TEXT("sections") : nullptr)) return false;
			if (X.TrackRef!=Track) continue;
			if (X.Sections.Num()!=1 || Y.Sections.Num()!=1) return false;
			const auto& S=X.Sections[0]; const auto& D=Y.Sections[0];
			if (S.SectionRef!=Section || !EqualRecord(S.SourceRecord,D.SourceRecord,TEXT("channels")) || S.Channels.Num()!=D.Channels.Num()) return false;
			for (int32 C=0;C<S.Channels.Num();++C)
			{
				const auto& P=S.Channels[C]; const auto& Q=D.Channels[C];
				const bool Selected=P.ChannelRef==Channel;
				if (!EqualRecord(P.SourceRecord,Q.SourceRecord,Selected ? TEXT("keys") : nullptr)) return false;
				if (Selected)
				{
					// A cyclic extrapolator repeats interior key changes beyond the captured window.
					const FObject* Fields=nullptr;
					if (!P.Properties || !P.Properties->AsObject()->TryGetObjectField(TEXT("fields"),Fields)) return false;
					for (const TCHAR* Side:{TEXT("PreInfinityExtrap"),TEXT("PostInfinityExtrap")})
					{
						const FObject* Mode=nullptr;
						FString Name;
						if (!(*Fields)->TryGetObjectField(Side,Mode) || !(*Mode)->TryGetStringField(TEXT("selected"),Name) ||
							Name!=TEXT("RCCE_Constant")) return false;
					}
				}
				Found|=Selected;
			}
		}
	}
	return Found;
}
}
bool UpdateObstacleTracks(ULevelSequence& Sequence,const Authoring::Timeline::FTimelineAnimationStructure& Before,
	const Authoring::Timeline::FTimelineAnimationStructure& After,Authoring::Timeline::FMovieSceneCreationState* State,Contract::FDiagnostic& Error)
{
	using namespace Authoring::Timeline;
	auto* Saved=Data(Sequence);
	if(State) State->TranslationEdit.Reset();
	const bool CheckMixed=State && State->bCheckTranslationEdit;
	if(!Saved || (Saved->FollowObservations.IsEmpty() && !CheckMixed)) return true;
	struct FChange
	{
		FString Object,Binding;
		int32 First=MAX_int32,Last=MIN_int32;
		bool bBounded=true;
		int32 ChangedChannels=0;
		FString BindingRef,TrackRef,SectionRef,ChannelRef,ChannelName;
	};
	TArray<FChange> Changes;
	auto CheckBinding=[&](const FTimelineAnimationBinding& Old,const FTimelineAnimationBinding* New)
	{
		FChange Change;Change.Object=Old.ObjectRef;
		for(const auto& T:Old.Tracks)
		{
			if(T.TrackKind!=TEXT("MovieScene3DTransformTrack")) continue;
			const auto* Other=New ? New->Tracks.FindByPredicate([&](const auto& K){return K.TrackRef==T.TrackRef;}) : nullptr;
			if(!Other || New->ObjectRef!=Old.ObjectRef || Other->Sections.Num()!=T.Sections.Num()) {Change.bBounded=false;break;}
			for(const auto& Section:T.Sections)
			{
				const auto* Dest=Other->Sections.FindByPredicate([&](const auto& S){return Section.SectionRef==S.SectionRef;});
				if(!Dest || !Dest->SourceRecord || !Section.SourceRecord || Dest->Channels.Num()!=Section.Channels.Num() ||
					!EqualValue(Section.SourceRecord->TryGetField(TEXT("range")),Dest->SourceRecord->TryGetField(TEXT("range"))))
				{Change.bBounded=false;break;}
				for(const auto& Channel:Section.Channels)
				{
					const auto* C=Dest->Channels.FindByPredicate([&](const auto& V){return V.Name==Channel.Name;});
					if(!C || C->DefaultIsSet!=Channel.DefaultIsSet || C->DefaultValueLexeme!=Channel.DefaultValueLexeme)
					{Change.bBounded=false;break;}
					TMap<int32,const FTimelineAnimationKey*> Keys;
					TArray<int32> Times,Changed;
					for(const auto& K:Channel.Keys){int32 At;if(!LexTryParseString(At,*K.Time.Tick)){Change.bBounded=false;break;} Keys.Add(At,&K);Times.Add(At);}
					for(const auto& K:C->Keys)
					{
						int32 At;if(!LexTryParseString(At,*K.Time.Tick)){Change.bBounded=false;break;}
						const auto* Match=Keys.Find(At);
						if(!Match) {Changed.Add(At);Times.Add(At);continue;}
						const auto& Prior=**Match;
					if(K.ValueLexeme!=Prior.ValueLexeme || !EqualValue(K.Value,Prior.Value) || !EqualValue(K.Properties,Prior.Properties)) Changed.Add(At);
						Keys.Remove(At);
					}
					for(const auto& Removed:Keys) Changed.Add(Removed.Key);
					if(Changed.IsEmpty()) continue;
				++Change.ChangedChannels;
				Change.BindingRef=Old.BindingRef;Change.TrackRef=T.TrackRef;Change.SectionRef=Section.SectionRef;
				Change.ChannelRef=Channel.ChannelRef;Change.ChannelName=Channel.Name;
					Times.Sort();
					for(int32 At:Changed)
					{
						const int32 I=Algo::LowerBound(Times,At);
						// Endpoint extrapolation has no finite support without its
						// pre/post mode. Interior auto tangents can reach one more key.
						if(I==0 || I+1>=Times.Num()) {Change.bBounded=false;break;}
						Change.First=FMath::Min(Change.First,Times[FMath::Max(0,I-2)]);
						Change.Last=FMath::Max(Change.Last,Times[FMath::Min(Times.Num()-1,I+2)]);
					}
				}
			}
		}
		if(New) for(const auto& T:New->Tracks)
			if(T.TrackKind==TEXT("MovieScene3DTransformTrack") && !Old.Tracks.ContainsByPredicate([&](const auto& Prev){return Prev.TrackRef==T.TrackRef;}))
				Change.bBounded=false;
		if(!Change.bBounded || Change.First<=Change.Last)
		{
			if(auto* World=GEditor ? GEditor->GetEditorWorldContext().World() : nullptr)
				for(const auto& Binding:Sequence.GetMovieScene()->GetBindings())
				{
					TSet<FGuid> Visited;
					const auto* Object=ResolvePossessed(Sequence,Binding.GetObjectGuid(),*World,Visited);
					if(Object && Object->GetPathName()==Change.Object)
					{
						Change.Binding=UeAgentTimeline::NativeBindingName(*Sequence.GetMovieScene(), Binding);
						break;
					}
				}
			Changes.Add(MoveTemp(Change));
		}
	};
	for(const auto& B:Before.Bindings)
	{
		const auto* Other=After.Bindings.FindByPredicate([&](const auto& V){return V.BindingRef==B.BindingRef;});
		CheckBinding(B,Other);
	}
	for(const auto& B:After.Bindings)
		if(!Before.Bindings.ContainsByPredicate([&](const auto& V){return V.BindingRef==B.BindingRef;}) &&
			B.Tracks.ContainsByPredicate([](const auto& T){return T.TrackKind==TEXT("MovieScene3DTransformTrack");}))
		{
			FChange C;C.Object=B.ObjectRef;C.bBounded=false;Changes.Add(MoveTemp(C));
		}
	if(Changes.IsEmpty()) return true;
if(CheckMixed && Changes.Num()==1)
{
	const auto& C=Changes[0];
	const bool Position=C.ChannelName==TEXT("Location.X") || C.ChannelName==TEXT("Location.Y") || C.ChannelName==TEXT("Location.Z");
	if(C.bBounded && C.ChangedChannels==1 && Position && !C.Binding.IsEmpty() &&
		OnlyTranslationKeys(Before,After,C.BindingRef,C.TrackRef,C.SectionRef,C.ChannelRef))
	{
		auto* World=GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
		FGuid Id;
		if (World && FGuid::ParseExact(C.BindingRef,EGuidFormats::Digits,Id))
		{
			TSet<FGuid> Visited;
			auto* Mesh=Cast<UStaticMeshComponent>(ResolvePossessed(Sequence,Id,*World,Visited));
			const auto& Bindings=Sequence.GetMovieScene()->GetBindings();
			const auto* Binding=Sequence.GetMovieScene()->FindBinding(Id);
			if (Binding && Mesh && Mesh->GetPathName()==C.Object && Mesh->GetAttachChildren().IsEmpty() &&
				Mesh->GetOwner() && Mesh->GetOwner()->GetRootComponent()!=Mesh &&
				UeAgentTimeline::NativeBindingName(*Sequence.GetMovieScene(), *Binding)==C.Binding && !Bindings.ContainsByPredicate([&](const FMovieSceneBinding& Other){
					if (Other.GetObjectGuid()==Id) return false;
					TSet<FGuid> OtherVisited;
					return UeAgentTimeline::NativeBindingName(*Sequence.GetMovieScene(), Other)==C.Binding || ResolvePossessed(Sequence,Other.GetObjectGuid(),*World,OtherVisited)==Mesh;
				}))
				State->TranslationEdit.Emplace(FBoundedTranslationEdit{Id,C.Binding,C.ChannelName,C.First,C.Last});
		}
	}
}
	bool Recompute=false,Deferred=false;
	for(auto& Item:Saved->FollowObservations)
	{
		FObject Review;
		if(!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Item.Value),Review) || !Review->HasField(TEXT("after_pairs"))) continue;
		const TArray<FValue>* Paths=nullptr;
		const bool Recorded=Review->TryGetArrayField(TEXT("geometry_sources"),Paths);
		for(const auto& C:Changes)
		{
			if(Recorded && !Paths->ContainsByPredicate([&](const FValue& Path){return !C.Object.IsEmpty() &&
				(Path->AsString()==C.Object || Path->AsString().StartsWith(C.Object+TEXT(".")));})) continue;
			const int32 First=Review->GetIntegerField(TEXT("first_tick")),Last=Review->GetIntegerField(TEXT("last_tick"));
			const int32 Start=C.bBounded ? FMath::Max(First,C.First) : First,End=C.bBounded ? FMath::Min(Last,C.Last) : Last;
			if(Start>End) continue;
			int32 StaleFirst=Start,StaleLast=End;
			Review->TryGetNumberField(TEXT("stale_first_tick"),StaleFirst);Review->TryGetNumberField(TEXT("stale_last_tick"),StaleLast);
			Review->SetNumberField(TEXT("stale_first_tick"),FMath::Min(Start,StaleFirst));
			Review->SetNumberField(TEXT("stale_last_tick"),FMath::Max(End,StaleLast));
			Review->SetStringField(TEXT("classification"),TEXT("stale_observation"));
			TArray<FValue> Names;
			if(const TArray<FValue>* Prior=nullptr;Review->TryGetArrayField(TEXT("changed_bindings"),Prior)) Names=*Prior;
			if(!C.Binding.IsEmpty() && !Names.ContainsByPredicate([&](const FValue& B){return B->AsString()==C.Binding;})) Names.Add(String(C.Binding));
			Review->SetArrayField(TEXT("changed_bindings"),MoveTemp(Names));
			Saved->Modify();Item.Value.Reset();
			FJsonSerializer::Serialize(Review.ToSharedRef(),TJsonWriterFactory<TCHAR,TCondensedJsonPrintPolicy<TCHAR>>::Create(&Item.Value));
			if(Recorded && C.bBounded && !C.Binding.IsEmpty()) Recompute=true;
			else
			{
				Deferred=true;
				auto Notice=Contract::FDiagnostic::Failure(TEXT("animation_collision_observation_stale"),
					FString::Printf(TEXT("An obstacle track changed at ticks %d..%d. Re-evaluate this follow span to measure its current geometry."),Start,End),TEXT("animation_solve"));
				Notice.Source.SourceFile=File;Notice.Source.JsonPath=Item.Key;Notice.PropertyPath=Item.Key;
				UeAgentAuthoringDiagnostics::ReportAuthoringObservation(Notice);
			}
		}
	}
if(!Recompute || Deferred || (State && State->bSequenceMotionFollows)) return true;
	FObject Document;
	if(!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Saved->SourceJson),Document)) return true;
	return Generate(Sequence,Document,*Saved,Error,nullptr,false) && VerifyTracks(Sequence,*Saved,Error);
}
}
