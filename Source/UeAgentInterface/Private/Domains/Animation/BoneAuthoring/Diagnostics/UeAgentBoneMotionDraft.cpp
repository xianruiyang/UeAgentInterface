#include "Domains/Animation/BoneAuthoring/Diagnostics/UeAgentBoneMotionSummary.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneFollowProfile.h"
#include "Domains/Animation/BoneAuthoring/Motion/UeAgentActiveMotion.h"
#include "Domains/Animation/BoneAuthoring/Solve/UeAgentHardDomain.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationInput.h"
#include "DomainAdapters/Sequence/UeAgentSequenceMotionRegistry.h"
#include "UeAgentAssetEdit.h"

namespace UE::UAI::BoneAuthoring::Diagnostics
{
namespace
{
TArray<FString> Children(const Source::FNode& N)
{
	TArray<FString> Result;
	if (const auto O = N.Object()) UaiJson::GetKeys(O->Values, Result);
	Result.Sort();
	return Result;
}

struct FDraftAction
{
	Models::FOperation Original;
	Models::FCandidate Path, Timing;
	Source::FInputSelection Selection;
	Source::FPath Authored;
	FString Kind;
	TSharedPtr<FJsonValue> Reference;
	double Weight=1.;

	// No native boundary exists before solving. Only the built-in pure curve compilers can be
	// evaluated here. Never run a third-party model against guessed input poses.
	bool Plan(const Models::FObject& Local, const Models::FObject& Parent, FFrameRate Display, AssetEdit::FIssue& Issue)
	{
		for (const auto* Name : {TEXT("path"), TEXT("timing")})
		{
			const auto Choice = DomainAdapters::Sequence::Animation::SelectMotionModel(Local, Parent, Name);
			FString Id;
			if (Choice.Value && (Choice.Value->Type != EJson::Object ||
			    !Choice.Value->AsObject()->TryGetStringField(TEXT("id"), Id) || Id != TEXT("theory")))
			{
				Issue.Code = TEXT("external_model_requires_snapshot");
				return false;
			}
		}

		auto Geometry = MakeShared<Motion::FPath>();
		if (!Motion::CompilePath(Original, *Geometry, Issue)) return false;
		Path.Use = Original.Use;
		Path.Axes = Original.Axes;
		Path.Points = Geometry->Knots;
		Path.Geometry = Geometry;
		auto Timed = Original;
		Timed.Path = &Path;
		Timed.Use.Role = TEXT("timing");
		auto Law = MakeShared<Motion::FTimeLaw>();
		if (!Motion::CompileTiming(Timed, Display, *Law, Issue)) return false;
		Timing.Use = Timed.Use;
		Timing.Axes = Path.Axes;
		Timing.Timing = Law;
		return true;
	}
};

bool Prefix(const Source::FPath& Key, const Source::FPath& Path)
{
	if (Key.Num() > Path.Num()) return false;
	for (int32 I = 0; I < Key.Num(); ++I)
		if (Key[I] != Path[I]) return false;
	return true;
}
// This view answers 'what did I ask for?'. It evaluates only built-in
// author curves and the definition's FK. No contact, motor or world pose
// can be inferred from an authored curve, even if its endpoint is exact.
bool DescribeIntent(Source::FSourceValidator& V,const Models::FBindingScope& Subject,
	TConstArrayView<FDraftAction> Actions,const FTimeWindow& Inspect,FJsonObject& Out)
{
	TArray<FTransform> Local, FK;
	for (const auto& B:Subject.Tree->Bones) Local.Add(B.Frame.ReferenceLocal);
	FString Error;
	if (!Subject.Tree->BuildComponentPose(Local,FK,Error)) return V.Fail(V.ModelBinding,Error);
	const auto Number=[](double X)->TSharedPtr<FJsonValue>{return MakeShared<FJsonValueNumber>(X);};
	const auto Vector=[&](const FVector& X)->TArray<TSharedPtr<FJsonValue>> {return {Number(X.X),Number(X.Y),Number(X.Z)};};
	const auto Frame=[&](FRational T){return T.AsDouble()*V.Clock.Display.AsDecimal();};
	const auto String=[](FJsonObject& R,const TCHAR* K,const FString& S) {if (!S.IsEmpty()) R.SetStringField(K,S);};
	TArray<TSharedPtr<FJsonValue>> Rows;
	Out.SetStringField(TEXT("view"),TEXT("intent"));
	Out.SetStringField(TEXT("coverage"),TEXT("Definition pose in component cm. Nominal author values in the declared frame before dynamic handoff, contact, actuator limits or solving. Samples are incident limits, not motion extrema."));
	Out.SetBoolField(TEXT("solved"),false);
	Out.SetArrayField(TEXT("range"),{Number(Frame(Inspect.Begin)),Number(Frame(Inspect.End))});
	const Source::FNode Def{MakeShared<FJsonValueObject>(MakeShared<FJsonObject>(*Subject.Overrides)),{}};
	for (const auto& A:Actions)
	{
		const auto& S=A.Selection;
		const auto& Spec=S.Goal.Physical;
		const auto& R=A.Original.Use.Range;
		const int32* Id=Subject.Tree->IndexByName.Find(S.Bone);
		if (!Id) continue;
		const auto& B=Subject.Tree->Bones[*Id];
		const auto Here=(S.Anchor*FK[*Id]).GetLocation();
		auto Row=MakeShared<FJsonObject>();
		TArray<TSharedPtr<FJsonValue>> Parts;
		for (const FString& Key:A.Authored) Parts.Add(MakeShared<FJsonValueString>(Key));
		Row->SetArrayField(TEXT("key"),MoveTemp(Parts));
		Row->SetStringField(TEXT("bone"),S.Bone.ToString());
		Row->SetStringField(TEXT("kind"),A.Kind);
		Row->SetNumberField(TEXT("weight"),A.Weight);
		Row->SetArrayField(TEXT("action_range"),{Number(Frame(R.Begin)),Number(Frame(R.End))});
		if (!Spec || Spec->Region.IsEmpty())
		{
			Row->SetArrayField(TEXT("reference_component_cm"),Vector(Here));
			Row->SetArrayField(TEXT("joint_lever_cm"),Vector(Here-FK[*Id].GetLocation()));
			if (B.Parent>=0) Row->SetArrayField(TEXT("parent_lever_cm"),Vector(Here-FK[B.Parent].GetLocation()));
		}
		else Row->SetStringField(TEXT("surface"),TEXT("Runtime material sample; no fixed point."));
		const bool Scalar=Spec && Spec->Scalar();
		const bool Axis=Spec && Spec->Kind==Input::EPhysicalKind::LocalAxis;
		const bool Orientation=S.Channel==TEXT("orientation");
		const bool Rotation=Spec && Spec->Kind==Input::EPhysicalKind::RelativeSpin;
		const bool Scale=S.Channel==TEXT("scale");
		auto Unit=Orientation?TEXT("quat_xyzw"):Scale?TEXT("scale"):Rotation?TEXT("deg/s"):TEXT("cm");
		if (Spec)
		{
			String(*Row,TEXT("member"),Spec->Member);
			String(*Row,TEXT("site"),Spec->Site);
			String(*Row,TEXT("region"),Spec->Region);
			String(*Row,TEXT("other_site"),Spec->OtherSite);
			String(*Row,TEXT("other_region"),Spec->OtherRegion);
			String(*Row,TEXT("actuator"),Spec->Actuator);
			if (Axis)
			{
				Unit=Spec->Linear?TEXT("cm"):TEXT("deg");
				Row->SetStringField(TEXT("coordinate"),Spec->Coordinate);
				Row->SetNumberField(TEXT("sign"),Spec->Sign);
				const auto Limit=Def.At(TEXT("bones")).At(S.Bone.ToString()).At(TEXT("limits")).At(TEXT("axes")).At(Spec->Coordinate.Mid(S.Bone.ToString().Len()+1));
				if (Limit.Value) Row->SetField(TEXT("definition_axis"),Limit.Value);
			}
			else if (Spec->Kind==Input::EPhysicalKind::Force) Unit=TEXT("N");
			else if (Spec->Kind==Input::EPhysicalKind::Torque) Unit=TEXT("N m");
			else if (Spec->Kind==Input::EPhysicalKind::MotorFraction) Unit=TEXT("fraction");
			else if (Spec->Kind==Input::EPhysicalKind::RelativeVelocity) Unit=TEXT("cm/s");
			else if (Spec->Kind==Input::EPhysicalKind::Aim) Row->SetArrayField(TEXT("site_axis"),Vector(Spec->Axis));
			if (Spec->Effort()) Row->SetStringField(TEXT("load_basis"),Spec->Basis==Input::ELoadBasis::Site?TEXT("site"):Spec->Basis==Input::ELoadBasis::Surface?TEXT("surface"):TEXT("reference"));
			if (Spec->Effort() && !Spec->Member.IsEmpty())
			{
				if (Spec->ShareByArea) Row->SetStringField(TEXT("share"),TEXT("runtime_area"));
				else Row->SetNumberField(TEXT("share"),Spec->Share);
			}
		}
		if (!Scalar && !Orientation)
		{
			FString Axes;
			for (int I=0;I<3;++I) if (A.Path.Axes & (1<<I)) Axes.AppendChar(TEXT("xyz")[I]);
			Row->SetStringField(TEXT("axes"),Axes);
		}
		if (A.Reference) Row->SetField(TEXT("reference"),A.Reference);
		else Row->SetStringField(TEXT("reference"),Axis?TEXT("joint"):(Spec && Spec->Kind==Input::EPhysicalKind::MotorFraction)?TEXT("actuator"):TEXT("component"));
		Row->SetStringField(TEXT("unit"),Unit);
		TArray<TSharedPtr<FJsonValue>> Samples;
		auto Point=[&](FRational T,bool Left)
		{
			Models::FSample X;
			if (Motion::SampleTarget(A.Path,A.Timing,T,Left,X)!=Motion::ETargetState::Active) return;
			auto At=MakeShared<FJsonObject>();
			At->SetNumberField(TEXT("frame"),Frame(T));
			At->SetStringField(TEXT("side"),Left?TEXT("left"):TEXT("right"));
			if (Scalar)
			{
				At->SetNumberField(TEXT("value"),X.Value.X);
				At->SetNumberField(TEXT("rate_s"),X.Velocity.X);
				if (Axis) At->SetNumberField(TEXT("signed_coordinate"),Spec->Sign*X.Value.X);
			}
			else
			{
				auto Value=Vector(FVector(X.Value.X,X.Value.Y,X.Value.Z));
				if (Orientation) Value.Add(Number(X.Value.W));
				At->SetArrayField(TEXT("value"),MoveTemp(Value));
				At->SetArrayField(Orientation?TEXT("angular_deg_s"):Scale?TEXT("log_rate_s"):TEXT("rate_s"),Vector(X.Velocity));
			}
			Samples.Add(MakeShared<FJsonValueObject>(At));
		};
		if (A.Timing.Timing)
		{
			if (A.Original.Rigid)
				Row->SetArrayField(TEXT("passage_frames"), A.Timing.Timing->PassageFrames(A.Original, V.Clock.Display));
			const auto First=R.Begin<Inspect.Begin?Inspect.Begin:R.Begin;
			const auto Last=R.End>Inspect.End?Inspect.End:R.End;
			Point(First,false);
			Point(Last,true);
		}
		if (!Samples.IsEmpty()) Row->SetArrayField(TEXT("samples"),MoveTemp(Samples));
		else Row->SetStringField(TEXT("unavailable"),TEXT("No native curve sample. Inspect the selected model."));
		Rows.Add(MakeShared<FJsonValueObject>(Row));
	}
	Out.SetArrayField(TEXT("actions"),MoveTemp(Rows));
	return true;
}
} // namespace

bool Draft(Source::FSourceValidator& V, const Source::FNode& SourceRole, const Source::FPath& Scope,
           const FJsonObject& Request, FJsonObject& Out)
{
	FFocus Focus;
	const bool ByBone = Scope.Num() > 2 && Scope[2] == TEXT("bones");
	const bool ByTarget = Scope.Num() > 2 && Scope[2] == TEXT("targets");
	const bool ByContact = Scope.Num() > 2 && Scope[2] == TEXT("contacts");
	auto Invalid = [&]() {
		return V.Fail({nullptr, Scope}, TEXT("Choose a binding, bones/<bone>[/component], a target through its action, or contacts/<name>."),
		              TEXT("animation_bone_location_unresolved"));
	};
	if (Scope.Num() > 2 && !(ByTarget || (ByBone && Scope.Num() >= 4 && Scope.Num() <= 5) ||
	                         (ByContact && Scope.Num() == 4))) return Invalid();
	if (auto Frame = Request.TryGetField(TEXT("_sample_frame")))
	{
		FRational At;
		if (!V.Time({Frame, Scope}, At)) return false;
		Focus.At = At;
	}

	Models::FBindingScope Subject;
	FTimeWindow Window;
	const bool Intent=Request.HasField(TEXT("_intent_view"));
	Source::FSourceValidator::FExpanded Expanded;
	if (!V.ValidateBinding(SourceRole,&Expanded)) return false;
	const auto Role=V.ModelBinding;
	if (!V.ModelScope(Role,true,Subject) ||
	    !V.Range(Role.At(TEXT("range")),nullptr,Window)) return false;
	FTimeWindow Inspect=Window;
	if (Focus.At) Inspect={*Focus.At,*Focus.At};
	if (auto Slice=Request.TryGetField(TEXT("_intent_range")))
		if (!V.Range({Slice,Scope},&Window,Inspect)) return false;
	if (ByBone)
	{
		Focus.Bone = FName(*Scope[3]);
		if (Scope.Num() == 5)
		{
			Focus.Component = FName(*Scope[4]);
			bool Known = false;
			for (int32 J = 0; J < int32(EJointComponent::Count); ++J)
				Known |= ComponentName(EJointComponent(J)) == Focus.Component;
			if (!Known) return Invalid();
		}
	}
	if (ByTarget && Scope.Num() >= 4)
	{
		const auto Chosen=SourceRole.At(TEXT("targets")).At(Scope[3]);
		if (!Chosen.Object()) return Invalid();
		const auto Bone=Role.At(TEXT("targets")).At(Scope[3]).At(TEXT("bone"));
		if (Bone.Text()) Focus.Bone=FName(*Bone.Value->AsString());
	}
	if (ByContact)
	{
		const auto Bone = Role.At(TEXT("contacts")).At(Scope[3]).At(TEXT("from")).At(TEXT("bone"));
		if (!Bone.Text()) return Invalid();
		Focus.Bone = FName(*Bone.Value->AsString());
	}
	if (!Focus.Bone.IsNone() && !Subject.Tree->IndexByName.Contains(Focus.Bone)) return Invalid();
	Focus.Local = !Focus.Bone.IsNone();

	const auto Signals = Role.At(TEXT("limit_signals")), Limits = Role.At(TEXT("temporary_limits"));
	TArray<FName> SignalNames;
	TArray<FTemporaryRuleSet> Temporary;
	for (const auto& Name : Children(Signals)) SignalNames.Add(FName(*Name));
	for (const auto& Name : Children(Limits)) Temporary.Add({Name, Limits.At(Name).Object().Get()});
	FConstraintProgram Program;
	Models::FFollowProfile Follow;
	if (!Intent && (!FConstraintProgram::Compile(*Subject.Tree, *Subject.Overrides, Temporary, SignalNames, Program, V.Issue) ||
	    !Follow.Compile(V, Role, *Subject.Overrides, Program))) return false;

	FSnapshot Snapshot;
	Snapshot.Display = V.Clock.Display;
	Snapshot.Summary->SetStringField(TEXT("coverage"), TEXT("Advisory. Author keys and nominal built-in target timing before entry, solve or playback."));
	if (Focus.At)
	{
		Snapshot.Summary->SetNumberField(TEXT("selected_frame"), Focus.At->AsDouble() * V.Clock.Display.AsDecimal());
		Snapshot.Summary->SetStringField(TEXT("selection"), TEXT("Both incident sides. Key chords touch the frame. Action totals and curve peaks cover those actions."));
	}
	TArray<FDraftAction> Storage;
	Input::FInputSnapshot Inputs;
	TArray<Input::FBindingRequest> Requests;
	int32 Unplanned = 0;
	bool Matched = !ByTarget || Scope.Num() == 3;
	const auto Targets = Role.At(TEXT("targets"));
	for (const auto& Name : Children(Targets))
	{
		const auto Target = Targets.At(Name);
		const auto* Entry=Expanded.Find(Name);
		const auto* Spec=Entry?Entry->Get():nullptr;
		const bool Relation=Spec && Spec->Kind!=Input::EPhysicalKind::Transform;
		const auto Declared=SourceRole.At(TEXT("targets")).At(Spec?Spec->Name:Name);
		const auto Bone=Target.At(TEXT("bone"));
		if (!Bone.Text()) return Invalid();
		if (Focus.Local && FName(*Bone.Value->AsString())!=Focus.Bone) continue;
		for (const auto* Channel : {TEXT("position"), TEXT("orientation"), TEXT("scale")})
		{
			const auto Active = Target.At(Channel).At(TEXT("active"));
			if (!Active.Object()) continue;
			Source::FInputSelection Selection;
			if (!Source::PrepareInput(V, Role, Target.At(Channel).Key, Selection, Inputs, Requests)) return false;
			if (Entry) Selection.Goal.Physical=*Entry;
			for (const auto& Span : Children(Active))
			{
				const auto Actions = Active.At(Span).At(TEXT("actions"));
				for (const auto& Id : Children(Actions))
				{
					const auto Action = Actions.At(Id);
					const bool Rigid = Declared.At(TEXT("transform")).Value && FCString::Strcmp(Channel, TEXT("scale")) != 0;
					const auto OriginalChannel=Declared.At(Relation?TEXT("relation"):(Rigid?TEXT("transform"):Channel));
					auto SpanNode=OriginalChannel.At(TEXT("active")).At(Span);
					if (Spec && !Spec->Member.IsEmpty())
					{
						const auto Patch=Declared.At(TEXT("overrides")).At(Spec->Member).At(TEXT("active")).At(Span);
						if (Patch.Object()) SpanNode=Patch;
					}
					const auto OriginalKey=SpanNode.At(TEXT("actions")).At(Id).Key;
					if (ByTarget && !Prefix(Scope,OriginalKey)) continue;
					Matched = true;
					FDraftAction Item;
					Item.Selection = Selection;
					Item.Authored=OriginalKey;
					Item.Kind=Relation?OriginalChannel.At(TEXT("kind")).Value->AsString():Channel;
					Item.Reference=Declared.At(TEXT("reference")).Value;
					const auto Weight=Target.At(Channel).At(TEXT("weight"));
					if (Weight.Number()) Item.Weight=Weight.Value->AsNumber();
					Models::FObject Local, Parent;
					if (!Models::PrepareOperation(V, Role, Action.At(TEXT("model")).At(TEXT("path")).Key,
					                              Item.Original, Local, Parent)) return false;
					if (!Focus.Includes(Item.Original.Use.Range)) continue;
					if (Inspect.End<Item.Original.Use.Range.Begin || Item.Original.Use.Range.End<Inspect.Begin) continue;
					AssetEdit::FIssue Advisory;
					if (!Item.Plan(Local, Parent, V.Clock.Display, Advisory) && ++Unplanned == 1)
					{
						auto Reason = MakeShared<FJsonObject>();
						Reason->SetStringField(TEXT("source"), FString::Join(OriginalKey, TEXT(".")));
						Reason->SetStringField(TEXT("code"), Advisory.Code);
						if (!Advisory.Message.IsEmpty()) Reason->SetStringField(TEXT("detail"), Advisory.Message);
						Snapshot.Summary->SetObjectField(TEXT("first_unplanned_curve"), Reason);
					}
					Storage.Add(MoveTemp(Item));
				}
			}
		}
	}
	if (!Matched) return Invalid();
	if (Unplanned) Snapshot.Summary->SetNumberField(TEXT("unplanned_curves"), Unplanned);
	if (Intent)
	{
		if (Unplanned) Out.SetNumberField(TEXT("unplanned_curves"),Unplanned);
		return DescribeIntent(V,Subject,Storage,Inspect,Out);
	}
	TArray<FActionView> Views;
	int32 Relations=0;
	for (const auto& A : Storage)
	{
		if (A.Selection.Goal.Physical && A.Selection.Goal.Physical->Kind!=Input::EPhysicalKind::Transform)
		{
			++Relations;
			continue;
		}
		Views.Add({&A.Original, &A.Path, A.Timing.Timing ? &A.Timing : nullptr, A.Selection.Goal, &A.Selection});
	}
	if (Relations)
	{
		Snapshot.Summary->SetNumberField(TEXT("physical_relation_actions"),Relations);
		Snapshot.Summary->SetStringField(TEXT("relations"),TEXT("Use where.view intent for their native units. Excluded from transform chord analysis."));
	}

	TArray<Input::FRetainedComponent> Retained;
	const auto Bones = Role.At(TEXT("bones"));
	for (const auto& Bone : Children(Bones))
		for (const auto& Field : Children(Bones.At(Bone)))
		{
			const auto Keep = Bones.At(Bone).At(Field).At(TEXT("keep_native"));
			if (!Keep.Value || Keep.Value->Type != EJson::Array) continue;
			for (int32 I = 0; I < Keep.Value->AsArray().Num(); ++I)
			{
				Input::FRetainedComponent K{FName(*Bone), FName(*Field)};
				if (!V.Range(Keep.At(I), &Window, K.Window)) return false;
				Retained.Add(K);
			}
		}

	TArray<Solve::Hard::FContact> Contacts;
	const auto ContactMap = Role.At(TEXT("contacts"));
	for (const auto& Name : Children(ContactMap))
	{
		if (ByContact && Scope[3] != Name) continue;
		const auto Node = ContactMap.At(Name);
		Source::FInputSelection Selection;
		if (!Source::PrepareInput(V, Role, Node.Key, Selection, Inputs, Requests) ||
		    !Solve::Hard::FContact::ReadSet(V, Node, Selection, Window, Contacts)) return false;
	}
	AnalyzeActions(Views, Focus, Snapshot);
	DraftGeometry(Program, Views, Contacts, Focus, Snapshot);
	DescribeRoles(Program, Follow, Window, Views, Retained, Contacts, Focus, nullptr, Snapshot);
	Snapshot.Write(Out);
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Diagnostics
