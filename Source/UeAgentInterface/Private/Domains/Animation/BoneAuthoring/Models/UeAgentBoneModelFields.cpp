#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneModelData.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneModelSource.h"
#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"

namespace UE::UAI::BoneAuthoring::Source
{
namespace
{
using DomainAdapters::Sequence::Animation::EMotionInput;
bool NeedsTree(const Models::FProvider &P)
{
	if (!P.External)
		return false;
	const auto I = Models::Data::Child(P.Description, TEXT("inputs"));
	const auto S = Models::Data::Child(I, TEXT("bone"));
	return S && S->HasField(TEXT("required_bones"));
}
Models::FUse UseAt(const FNode &Role, const FPath &At, const FString &ModelRole, const FWindow &Window)
{
	Models::FUse U;
	U.Role = ModelRole;
	U.Range = Window;
	U.Source = At;
	U.Source.Pop(); // remove 'model', leaving the original binding, action or follow span
	if (U.Source.Num() > 4)
	{
		U.Channel = FName(*At[4]);
		if (At[2] == TEXT("bones"))
			U.Bone = FName(*At[3]);
		else
		{
			const auto Bone = Role.At(TEXT("targets")).At(At[3]).At(TEXT("bone"));
			if (Bone.Text())
				U.Bone = FName(*Bone.Value->AsString());
		}
	}
	return U;
}
FNode Choice(const FNode &Role, const FNode &Local, const FString &R)
{
	const auto Global = Role.At(TEXT("model"));
	const auto C = DomainAdapters::Sequence::Animation::SelectMotionModel(Local.Object(), Global.Object(), R);
	return C.Origin == DomainAdapters::Sequence::Animation::EMotionModelOrigin::Field ? Local.At(R) : Global.At(R);
}
} // namespace
bool FSourceValidator::ModelScope(const FNode &Role, bool NeedTree, Models::FBindingScope &Out)
{
	auto *B = Bindings.Find(Role.Key[1]);
	if (!B || !B->Mesh)
		return Fail(Role, TEXT("A model needs a unique skeletal binding."), TEXT("animation_binding_unresolved"));
	const auto Def = Role.At(TEXT("skeleton_definition"));
	FDefinitionInput *D = nullptr;
	if (!BindingDefinition(Def, *B, D))
		return false;
	const FProfileKey K{D->Asset, B->Mesh};
	auto Tree = Profiles.FindRef(K);
	if (NeedTree && !Tree)
	{
		Tree = MakeShared<FCompiledSkeletonDefinition>();
		if (!FCompiledSkeletonDefinition::Compile(*D->Skeleton, D->DeclaredMesh, B->Mesh, *D->Fields, {}, *Tree, Issue))
			return false;
		Profiles.Add(K, Tree);
	}
	Out = {B->Alias,   Def.Value->AsString(), D->Skeleton->GetPathName(), B->Mesh->GetPathName(), B->Id,
	       Tree.Get(), D->Fields.Get()};
	return true;
}
bool FSourceValidator::ModelFields(const FNode &M, std::initializer_list<const TCHAR *> Roles, const FWindow &W)
{
	if (!M.Null() && !Fields(M, Roles))
		return false;
	const auto Global = ModelBinding.At(TEXT("model"));
	if (M.Null() && Global.Null())
		return true;
	for (const auto *Role : Roles)
	{
		auto Selected = Choice(ModelBinding, M, Role);
		if (Selected.Null())
			continue;
		if (!Selected.Object())
			return Fail(Selected, TEXT("Supply a model selection object."));
		const auto Id = Selected.At(TEXT("id"));
		const auto *P = Id.Text() ? ModelRegistry.Find(Id.Value->AsString(), Role, EMotionInput::Bone) : nullptr;
		Models::FBindingScope S;
		if (!ModelScope(ModelBinding, P && NeedsTree(*P), S))
			return false;
		auto Use = UseAt(ModelBinding, M.Key, Role, W);
		Use.SelectionSource = Selected.Key;
		Models::FSelection Selection;
		if (!Models::Resolve(ModelRegistry, S, Use, Selected.Object(), Selection, Issue))
			return false;
	}
	return true;
}
static bool ModelLocation(FSourceValidator &V, const FNode &Role, const FPath &Key, FNode &Parent, Models::FUse &Use)
{
	const bool Binding = Key.Num() == 4 && Key[2] == TEXT("model");
	const bool Action = Key.Num() == 11 && Key[2] == TEXT("targets") && Key[5] == TEXT("active") &&
	                    Key[7] == TEXT("actions") && Key[9] == TEXT("model");
	const bool Follow =
	    Key.Num() == 9 && Key[2] == TEXT("bones") && Key[5] == TEXT("follow") && Key[7] == TEXT("model");
	const FString R = Key.Last();
	if (!(Binding || Action || Follow) || (R != TEXT("path") && R != TEXT("timing") && R != TEXT("follow")) ||
	    (Action && R == TEXT("follow")) || (Follow && R != TEXT("follow")))
		return V.Fail(
		    {nullptr, Key},
		    TEXT("Select path/timing on a target action, follow on a follow span, or a binding-level model."));
	FWindow W;
	if (!V.Range(Role.At(TEXT("range")), nullptr, W))
		return false;
	Parent = Role;
	if (Action)
	{
		auto Active = Role.At(Key[2]).At(Key[3]).At(Key[4]).At(Key[5]), Span = Active.At(Key[6]);
		auto Actions = Span.At(Key[7]);
		Parent = Actions.At(Key[8]);
		if (!Span.Object() || !Actions.Object() || !Parent.Object())
			return V.Fail(Parent, TEXT("The target action does not exist."));
		FWindow SpanW, ActionW;
		if (!V.Range(Span.At(TEXT("range")), &W, SpanW, Active.Object()->Values.Num() == 1) ||
		    !V.Range(Parent.At(TEXT("range")), &SpanW, ActionW, Actions.Object()->Values.Num() == 1))
			return false;
		W = ActionW;
	}
	if (Follow)
	{
		Parent = Role.At(Key[2]).At(Key[3]).At(Key[4]).At(Key[5]).At(Key[6]);
		if (!Parent.Object())
			return V.Fail(Parent, TEXT("The follow span does not exist."));
		FWindow Local;
		if (!V.Range(Parent.At(TEXT("range")), &W, Local))
			return false;
		W = Local;
	}
	Use = UseAt(Role, Parent.At(TEXT("model")).Key, R, W);
	return true;
}
bool FSourceValidator::ModelRules(const FNode &Role, const FPath &Key, const FObject &Rule)
{
	FNode Parent;
	Models::FUse U;
	if (!ModelLocation(*this, Role, Key, Parent, U))
		return false;
	const bool Action = Key.Num() == 11, Follow = Key.Num() == 9;
	const FString &R = U.Role;
	const auto &W = U.Range;
	bool Tree = Follow;
	for (const auto &P : ModelRegistry.All())
		if (P.Supports(R, EMotionInput::Bone) && NeedsTree(P))
		{
			Tree = true;
			break;
		}
	Models::FBindingScope S;
	if (!ModelScope(Role, Tree, S))
		return false;
	const auto Local = Parent.At(TEXT("model")), Select = Choice(Role, Local, R);
	U.SelectionSource = Select.Null() ? Key : Select.Key;
	if (Action)
	{
		auto *B = Bindings.Find(Role.Key[1]);
		FName Verified;
		if (!Bone(Role.At(Key[2]).At(Key[3]).At(TEXT("bone")), *B, Verified))
			return false;
	}
	if (Follow)
	{
		bool Independent = false;
		for (int32 I = 0; I < int32(EJointComponent::Count); ++I)
			if (ComponentName(EJointComponent(I)) == U.Channel)
			{
				Independent = S.Independent(U.Bone, EJointComponent(I));
				break;
			}
		if (!Independent)
			return Fail(Parent, TEXT("A follow model needs a native independent component."));
	}
	if (!Select.Null() && !Select.Object())
		return Fail(Select, TEXT("Supply a model selection object."));
	Models::FSelection Chosen;
	if (!Models::Resolve(ModelRegistry, S, U, Select.Object(), Chosen, Issue))
		return false;
	Rule->SetArrayField(TEXT("models"), Models::Options(ModelRegistry, S, U));
	Rule->SetStringField(TEXT("role"), R);
	Rule->SetStringField(TEXT("binding"), S.Alias);
	Rule->SetStringField(TEXT("mesh"), S.Mesh);
	Rule->SetStringField(TEXT("definition"), S.Definition);
	Rule->SetObjectField(TEXT("begin_seconds"), Models::Data::Time(W.Begin));
	Rule->SetObjectField(TEXT("end_seconds"), Models::Data::Time(W.End));
	auto Selected = Models::Data::New();
	Selected->SetStringField(TEXT("id"), Chosen.Id);
	Selected->SetStringField(TEXT("version"), Chosen.Version);
	Selected->SetStringField(TEXT("source"), Select.Null()       ? TEXT("default")
	                                         : Select.Key == Key ? TEXT("field")
	                                                             : TEXT("binding"));
	if (Chosen.Params)
		Selected->SetObjectField(TEXT("params"), Chosen.Params);
	Rule->SetObjectField(TEXT("selected"), Selected);
	Rule->SetBoolField(TEXT("editable"), true);
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Source
namespace UE::UAI::BoneAuthoring::Models
{
bool PrepareOperation(Source::FSourceValidator &V, const Source::FNode &Row, const Source::FPath &Key, FOperation &Out,
                      FObject &Local, FObject &Binding)
{
	Source::FNode Span;
	FOperation Op;
	if (!Source::ModelLocation(V, Row, Key, Span, Op.Use))
		return false;
	if (Op.Use.Bone.IsNone())
		return V.Fail(Span, TEXT("Choose an individual authored action or follow span."));
	Op.Use.SelectionSource = Key;
	Local = Span.At(TEXT("model")).Object();
	Binding = Row.At(TEXT("model")).Object();
	Op.Intent = Data::New();
	if (Op.Use.Role == TEXT("follow"))
	{
		for (const auto *Field : {TEXT("stiffness"), TEXT("response"), TEXT("rest")})
			if (const auto X = Span.At(Field); X.Value)
				Op.Intent->SetField(Field, X.Value);
	}
	else
	{
		const auto Target = Row.At(TEXT("targets")).At(Key[3]), Channel = Target.At(Key[4]);
		if (!V.Axes(Channel.At(TEXT("axes")), Op.Axes))
			return false;
		for (const auto *F : {TEXT("reference"), TEXT("frame")})
			if (auto X = Target.At(F); X.Value)
				Op.Intent->SetField(F, X.Value);
		for (const auto *F : {TEXT("timing"), TEXT("handoff")})
			if (auto X = Span.At(F); X.Value)
				Op.Intent->SetField(F, X.Value);
		auto Keys = Span.At(TEXT("keys"));
		if (!Keys.Value || Keys.Value->Type != EJson::Array || Keys.Value->AsArray().IsEmpty())
			return V.Fail(Keys, TEXT("Provide target keys."));
		TSharedPtr<FRigidKnots> Rigid;
		if (const auto Curve = Target.At(TEXT("transform")); Curve.Object() && Op.Use.Channel != TEXT("scale"))
		{
			FTransform Frame;
			if (!V.Frame(Target.At(TEXT("frame")), Frame)) return false;
			Rigid = MakeShared<FRigidKnots>();
			auto Authored = Op.Use.Source;
			Authored[4] = TEXT("transform");
			Rigid->Source = FString::Join(Authored, TEXT("."));
			Rigid->AutoOrientationWeight = !Curve.At(TEXT("orientation_weight")).Number();
			const auto Radius = Curve.At(TEXT("radius_cm"));
			Rigid->RadiusCm = Radius.Number() ? Radius.Value->AsNumber() : FMath::Max(1., Frame.GetTranslation().Size());
			Rigid->Poses.Reserve(Keys.Value->AsArray().Num() + 1);
			Op.Rigid = Rigid;
		}
		for (int32 I = 0; I < Keys.Value->AsArray().Num(); ++I)
		{
			const auto K = Keys.At(I);
			FKey Item;
			Item.Id = LexToString(I);
			auto ValueUse = Op.Use;
			ValueUse.Role = TEXT("path");
			if (Rigid)
			{
				FTransform Pose;
				if (!V.Frame(K.At(TEXT("value")), Pose)) return false;
				Rigid->Poses.Add(Pose);
				const auto Q = Pose.GetRotation();
				Item.Value = Data::Rotation(ValueUse) ? FVector4d(Q.X, Q.Y, Q.Z, Q.W) : FVector4d(Pose.GetTranslation(), 0.);
			}
			else if (!Data::ReadValue(K.At(TEXT("value")).Value, Data::Dimensions(ValueUse), Item.Value))
				return V.Fail(K, TEXT("Invalid target pose."));
			if (K.At(TEXT("at")).Value)
			{
				FRational At;
				if (!V.Time(K.At(TEXT("at")), At))
					return false;
				Item.LockedTime = At;
			}
			else if (!I)
				Item.LockedTime = Op.Use.Range.Begin;
			else if (I + 1 == Keys.Value->AsArray().Num())
				Item.LockedTime = Op.Use.Range.End;
			Op.Keys.Add(MoveTemp(Item));
		}
		// A shortened final action can end before its active span. Resolve omitted
		// endpoint times first, then extend only the curve's sampling interval.
		const auto Active = Channel.At(TEXT("active"));
		const auto Interval = Active.At(Key[6]);
		Source::FWindow Whole, Window;
		if (!V.Range(Row.At(TEXT("range")), nullptr, Whole) ||
		    !V.Range(Interval.At(TEXT("range")), &Whole, Window, Active.Object()->Values.Num() == 1))
			return false;
		if (Op.Use.Range.End < Window.End)
		{
			const auto Actions = Interval.At(TEXT("actions"));
			bool Last = true;
			for (const auto &Pair : Actions.Object()->Values)
			{
				const FString& PairName = UaiJson::Name(Pair.Key);
				if (PairName == Key[8]) continue;
				Source::FWindow Sibling;
				if (!V.Range(Actions.At(PairName).At(TEXT("range")), &Window, Sibling)) return false;
				if (Sibling.Begin >= Op.Use.Range.End) { Last = false; break; }
			}
			if (Last) Op.Use.Range.End = Window.End;
		}
		if (Op.Keys.Last().LockedTime && *Op.Keys.Last().LockedTime < Op.Use.Range.End)
		{
			Op.HoldBegin = Op.Keys.Last().LockedTime;
			FKey Hold = Op.Keys.Last();
			Hold.Id = TEXT("hold");
			Hold.LockedTime = Op.Use.Range.End;
			Op.Keys.Add(MoveTemp(Hold));
			if (Rigid) Rigid->Poses.Add(FTransform(Rigid->Poses.Last()));
		}
		const auto Output = Row.At(TEXT("output"));
		const auto Enable = Output.At(TEXT("loop_continuity"));
		if (Enable.Value && Enable.Value->Type == EJson::Boolean && Enable.Value->AsBool() &&
		    !Op.Intent->HasField(TEXT("timing")) && !Op.Intent->HasField(TEXT("handoff")) &&
		    !Span.At(TEXT("model")).Value && !Row.At(TEXT("model")).Value)
		{
			Source::FWindow Full;
			TOptional<FTransform> Delta;
			bool Continuous = false;
			if (!V.Range(Row.At(TEXT("range")), nullptr, Full) || !V.LoopSettings(Output, Delta, Continuous)) return false;
			if (Full.Begin == Op.Use.Range.Begin && Full.End == Op.Use.Range.End && Delta &&
			    Delta->GetRotation().Equals(FQuat::Identity) && Delta->GetScale3D().Equals(FVector::OneVector))
			{
				const auto A = Op.Keys[0].Value, B = Op.Keys.Last().Value;
				if (Rigid)
				{
					const auto& First = Rigid->Poses[0];
					const auto& Last = Rigid->Poses.Last();
					const FVector Travel = Last.GetTranslation() - First.GetTranslation();
					const bool Closed = First.GetRotation().Equals(Last.GetRotation(), 1.e-6);
					Op.bPeriodicTravel = Closed && !Travel.IsNearlyZero(1.e-5) && !Target.At(TEXT("reference")).Value;
					Op.bPeriodic = Closed && (Travel.IsNearlyZero(1.e-5) ||
					    (Op.bPeriodicTravel && Travel.Equals(Delta->GetTranslation(), 1.e-5)));
				}
				else if (Data::Rotation(Op.Use))
					Op.bPeriodic = FQuat(A.X,A.Y,A.Z,A.W).Equals(FQuat(B.X,B.Y,B.Z,B.W),1.e-6);
				else
				{
					const FVector Offset(B.X-A.X, B.Y-A.Y, B.Z-A.Z);
					Op.bPeriodicTravel = !Offset.IsNearlyZero(1.e-5) && Op.Use.Channel == TEXT("position") &&
					                     !Target.At(TEXT("reference")).Value;
					Op.bPeriodic = Offset.IsNearlyZero(1.e-5) ||
					    (Op.bPeriodicTravel && Offset.Equals(Delta->GetTranslation(), 1.e-5));
				}
			}
		}
	}
	Out = MoveTemp(Op);
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Models
