#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneAnimationValidation.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneRelations.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneMarkerGroups.h"
#include "Domains/Animation/BoneAuthoring/Source/UeAgentBoneSelectedSource.h"

#include "Animation/Skeleton.h"
#include "Animation/AnimSequence.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentSkeletonDefinition.h"
#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentBoneConstraints.h"
#include "Engine/SkeletalMesh.h"
#include "LevelSequence.h"
#include "MovieScene.h"
#include "Misc/PackageName.h"

namespace UE::UAI::BoneAuthoring::Source
{
FSourceValidator::FSourceValidator(ULevelSequence& S,AssetEdit::FIssue& I,FBindings& InBindings)
	: Sequence(S), Issue(I), Bindings(InBindings)
{
	if (auto* Scene = S.GetMovieScene()) Clock={Scene->GetDisplayRate(),Scene->GetTickResolution()};
}
bool FSourceValidator::Fail(const FNode& N, FString Why, const TCHAR* Code)
{
	Issue = {Code, MoveTemp(Why), N.Key};
	Issue.File = TEXT("animation.hjson");
	return false;
}
bool FSourceValidator::Fields(const FNode& N, std::initializer_list<const TCHAR*> Allowed)
{
	if (!N.Object())
		return Fail(N, TEXT("Supply a named object."));
	for (const auto& Pair : N.Object()->Values)
	{
		const FString& PairName = UaiJson::Name(Pair.Key);
		bool Known = false;
		for (const TCHAR* K : Allowed)
			if (PairName == K)
			{
				Known = true;
				break;
			}
		if (!Known)
			return Fail(N.At(PairName), TEXT("Unknown bone animation field."));
	}
	return true;
}
bool FSourceValidator::Map(const FNode& N, bool Required)
{
	if (!N.Value && !Required)
		return true;
	if (!N.Object() || (Required && N.Object()->Values.IsEmpty()))
		return Fail(N, TEXT("Supply named entries."));
	for (const auto& Pair : N.Object()->Values)
		if (UaiJson::Name(Pair.Key).TrimStartAndEnd().IsEmpty())
			return Fail(N.At(UaiJson::Name(Pair.Key)), TEXT("Entries require nonempty names."));
	return true;
}
bool FSourceValidator::Time(const FNode& N, Input::FRational& Out, bool AllowEvent)
{
	auto* Scene = Sequence.GetMovieScene();
	if (!Scene) return Fail(N,TEXT("The Sequence has no MovieScene clock."));
	FString Error;
	return Clock.Read(N.Value,AllowEvent ? Events.Get() : nullptr,Out,Error) || Fail(N,MoveTemp(Error));
}
bool FSourceValidator::Range(const FNode& N, const FWindow* Parent, FWindow& W, bool Inherit)
{
	if (!N.Value && Inherit && Parent)
	{
		W = *Parent;
		return true;
	}
	if (!N.Value || N.Value->Type != EJson::Array || N.Value->AsArray().Num() != 2)
		return Fail(N, TEXT("Supply a two-point range."));
	if (!Time(N.At(0), W.Begin) || !Time(N.At(1), W.End))
		return false;
	return (W.Begin < W.End && (!Parent || (Parent->Begin <= W.Begin && W.End <= Parent->End))) ||
	       Fail(N, TEXT("The half-open range must increase inside its parent range."));
}
bool FSourceValidator::Values(const FNode& N, int32 Dim, double* V)
{
	if (!N.Value || N.Value->Type != EJson::Array || N.Value->AsArray().Num() != Dim)
		return Fail(N, FString::Printf(TEXT("Supply %d numeric components."), Dim));
	for (int32 I = 0; I < Dim; ++I)
	{
		auto E = N.At(I);
		if (!E.Number())
			return Fail(E, TEXT("Expected a finite number."));
		V[I] = E.Value->AsNumber();
	}
	return true;
}
bool FSourceValidator::Frame(const FNode& N, FTransform& T)
{
	T = FTransform::Identity;
	if (!N.Value)
		return true;
	if (!Fields(N, {TEXT("translation_cm"), TEXT("rotation_xyzw")}))
		return false;
	double V[4];
	if (N.At(TEXT("translation_cm")).Value)
	{
		if (!Values(N.At(TEXT("translation_cm")), 3, V))
			return false;
		T.SetTranslation(FVector(V[0], V[1], V[2]));
	}
	auto Rotation = N.At(TEXT("rotation_xyzw"));
	if (Rotation.Value)
	{
		if (!Values(Rotation, 4, V))
			return false;
		FQuat Q(V[0], V[1], V[2], V[3]);
		if (FMath::Abs(Q.Size() - 1.) > 1.e-4)
			return Fail(Rotation, TEXT("Supply a unit quaternion within 1e-4."));
		T.SetRotation(Q.GetNormalized());
	}
	return true;
}
bool FSourceValidator::LoopDelta(const FNode& N, FTransform& Delta)
{
	if (!Fields(N, {TEXT("translation_cm"), TEXT("rotation_xyzw"), TEXT("scale")}))
		return false;
	double P[3], R[4], S[3];
	if (!Values(N.At(TEXT("translation_cm")), 3, P) || !Values(N.At(TEXT("rotation_xyzw")), 4, R) ||
	    !Values(N.At(TEXT("scale")), 3, S))
		return false;
	FQuat Q(R[0], R[1], R[2], R[3]);
	if (FMath::Abs(Q.Size() - 1.) > 1.e-4)
		return Fail(N.At(TEXT("rotation_xyzw")), TEXT("Supply a unit quaternion within 1e-4."));
	for (int I = 0; I < 3; ++I)
		if (S[I] <= 0.)
			return Fail(N.At(TEXT("scale")).At(I), TEXT("Loop scale must be positive."));
	Delta = FTransform(Q.GetNormalized(), FVector(P[0], P[1], P[2]), FVector(S[0], S[1], S[2]));
	return true;
}
bool FSourceValidator::LoopSettings(const FNode& Output,TOptional<FTransform>& Delta,bool& Continuous)
{
	Delta.Reset();
	const auto Enable=Output.At(TEXT("loop_continuity"));
	if (Enable.Value && Enable.Value->Type!=EJson::Boolean)
		return Fail(Enable,TEXT("loop_continuity must be a boolean."));
	Continuous=Enable.Value && Enable.Value->AsBool();
	const auto Loop=Output.At(TEXT("loop_delta"));
	if (Loop.Value) return LoopDelta(Loop,Delta.Emplace());
	if (Continuous) Delta=FTransform::Identity;
	return true;
}
bool FSourceValidator::Axes(const FNode& N, uint8& Mask)
{
	if (!N.Value)
	{
		Mask = 7;
		return true;
	}
	Mask = 0;
	if (N.Value->Type != EJson::Array || N.Value->AsArray().IsEmpty())
		return Fail(N, TEXT("Supply a nonempty list of x, y or z."));
	for (int32 I = 0; I < N.Value->AsArray().Num(); ++I)
	{
		auto A = N.At(I);
		const int Bit = A.Named({TEXT("x")}) ? 1 : A.Named({TEXT("y")}) ? 2 : A.Named({TEXT("z")}) ? 4 : 0;
		if (!Bit || (Mask & Bit))
			return Fail(A, TEXT("A selected axis must be x, y or z and occur once."));
		Mask |= Bit;
	}
	return true;
}
bool FSourceValidator::Bone(const FNode& N, const FBinding& B, FName& Name)
{
	if (!B.Mesh || !N.Text())
		return Fail(N, TEXT("Select a bone of the actual bound skeletal mesh."));
	const auto& Ref = B.Mesh->GetRefSkeleton();
	const int32 I = Ref.FindRawBoneIndex(FName(*N.Value->AsString()));
	if (I == INDEX_NONE || Ref.GetRawRefBoneInfo()[I].Name.ToString() != N.Value->AsString())
		return Fail(N, TEXT("The actual bound mesh has no bone with this native spelling."),
		            TEXT("animation_bone_unresolved"));
	Name = Ref.GetRawRefBoneInfo()[I].Name;
	return true;
}
bool FSourceValidator::Reference(const FNode& N, bool Contact)
{
	if (!N.Value && !Contact)
		return true;
	if (!Fields(N, {TEXT("binding"), TEXT("bone"), TEXT("space"), TEXT("frame")}))
		return false;
	const auto Binding = N.At(TEXT("binding")), Space = N.At(TEXT("space")), BoneNode = N.At(TEXT("bone"));
	if (Space.Value)
	{
		if (Binding.Value || BoneNode.Value || !Space.Named({TEXT("component"), TEXT("sequence_world")}))
			return Fail(Space, TEXT("Choose one actual reference space or binding."));
		if (Contact && !N.At(TEXT("frame")).Value)
			return Fail(N.At(TEXT("frame")), TEXT("A fixed contact needs its reference frame."));
	}
	else
	{
		auto* B = Binding.Text() ? Bindings.Find(Binding.Value->AsString()) : nullptr;
		if (!B || !B->Object)
			return Fail(Binding, TEXT("The referenced Sequence binding cannot be resolved."),
			            TEXT("animation_binding_unresolved"));
		FName Native;
		if (BoneNode.Value && !Bone(BoneNode, *B, Native))
			return false;
	}
	FTransform T;
	return !Contact || Frame(N.At(TEXT("frame")), T);
}
bool FSourceValidator::BindingDefinition(const FNode& Def,const FBinding& Binding,FDefinitionInput*& Out)
{
	if (!Def.Text()) return Fail(Def,TEXT("Select a native UAI skeleton definition asset."));
	const FString Path=Def.Value->AsString();
	Out=Definitions.Find(Path);
	if (!Out)
	{
		auto* Asset=SelectedDefinition(Path,Issue);
		if (!Asset) return Fail(Def,TEXT("The named skeleton definition asset could not be loaded."));
		FDefinitionInput Loaded{Asset,Asset->Skeleton.LoadSynchronous(),Asset->TargetMesh.LoadSynchronous(),Asset->ReadOverrides()};
		if (!Loaded.Skeleton || !Loaded.Fields || (!Asset->TargetMesh.IsNull() && !Loaded.DeclaredMesh))
			return Fail(Def,TEXT("The definition has an unavailable native dependency."));
		Out=&Definitions.Add(Path,MoveTemp(Loaded));
	}
	if (!Binding.Mesh || Binding.Mesh->GetSkeleton()!=Out->Skeleton || (Out->DeclaredMesh && Out->DeclaredMesh!=Binding.Mesh))
		return Fail(Def,TEXT("The definition does not apply to this binding's actual skeleton and mesh."));
	return true;
}
bool ReadAutoAvoidance(const FValue& Field, bool& Enabled)
{
	Enabled = DefaultAutoAvoidance;
	return !Field || (Field->Type == EJson::Boolean && Field->TryGetBool(Enabled));
}

bool ReadAutoContactGap(const FValue& Field, TOptional<double>& GapCm)
{
	GapCm.Reset();
	if (!Field)
		return true;
	double Value = 0.;
	if (Field->Type != EJson::Number || !Field->TryGetNumber(Value) || !FMath::IsFinite(Value) || Value < 0.)
		return false;
	GapCm = Value;
	return true;
}

const FCompiledSkeletonDefinition* FSourceValidator::ProfileFor(const FNode& Role,bool RequirePhysical)
{
	auto* Binding=Bindings.Find(Role.Key.Last());
	FDefinitionInput* In=nullptr;
	if (!Binding || !Binding->Mesh || !Role.Object())
	{
		Fail(Role,TEXT("This frame needs a bound skeleton definition."));return nullptr;
	}
	if (!BindingDefinition(Role.At(TEXT("skeleton_definition")),*Binding,In)) return nullptr;
	auto& P=Profiles.FindOrAdd({In->Asset,Binding->Mesh});
	if (!P)
	{
		P=MakeShared<FCompiledSkeletonDefinition>();
		if (!FCompiledSkeletonDefinition::Compile(*In->Skeleton,In->DeclaredMesh,Binding->Mesh,*In->Fields,{},*P,Issue))
		{P.Reset();return nullptr;}
	}
	if (RequirePhysical && !P->Physical)
	{
		Fail(Role.At(TEXT("skeleton_definition")),TEXT("Declare the site's body or motor in physics."));return nullptr;
	}
	return P.Get();
}
bool FSourceValidator::Assistance(const FNode& N, const FWindow& Scope, Input::FAssistance& Policy)
{
	Policy = {};
	if (!N.Value) return true;
	if (!Fields(N, {TEXT("mode"), TEXT("spans")})) return false;
	auto Mode = [this](const FNode& M, bool& Enable)
	{
		if (!M.Named({TEXT("auto"), TEXT("off")})) return Fail(M, TEXT("Choose auto or off."));
		Enable = M.Value->AsString() == TEXT("auto");
		return true;
	};
	const auto M = N.At(TEXT("mode")), Entries = N.At(TEXT("spans"));
	if ((M.Value && !Mode(M, Policy.Default)) || !Map(Entries)) return false;
	if (!Entries.Value) return true;
	for (const auto& Pair : Entries.Object()->Values)
	{
		const FString& PairName = UaiJson::Name(Pair.Key);
		auto& S = Policy.Spans.AddDefaulted_GetRef();
		S.Name = PairName;
		const auto E = Entries.At(PairName);
		if (!Fields(E, {TEXT("mode"), TEXT("range")}) ||
		    !Range(E.At(TEXT("range")), &Scope, S.Window) || !Mode(E.At(TEXT("mode")), S.Enable)) return false;
	}
	Policy.Spans.Sort([](const auto& A, const auto& B)
	{
		return A.Window.Begin == B.Window.Begin ? A.Name < B.Name : A.Window.Begin < B.Window.Begin;
	});
	int32 Kept = 0;
	for (int32 I = 0; I < Policy.Spans.Num(); ++I)
	{
		auto& S = Policy.Spans[I];
		if (Kept)
		{
			auto& P = Policy.Spans[Kept - 1];
			if (S.Enable != P.Enable && S.Window.Begin < P.Window.End)
				return Fail(Entries.At(S.Name).At(TEXT("range")), FString::Printf(
				    TEXT("Opposite modes overlap with assistance.spans.%s.range. Use half-open intervals."), *P.Name));
			if (S.Enable == P.Enable && S.Window.Begin <= P.Window.End)
			{
				if (P.Window.End < S.Window.End)
				{
					P.Window.End = S.Window.End;
					P.Name = S.Name;
				}
				continue;
			}
		}
		if (I != Kept) Policy.Spans[Kept] = MoveTemp(S);
		++Kept;
	}
	Policy.Spans.SetNum(Kept);
	return true;
}

bool FSourceValidator::ValidateBinding(const FNode& N,FExpanded* Out)
{
	if (!Fields(N, {TEXT("skeleton_definition"), TEXT("range"), TEXT("base"), TEXT("targets"), TEXT("bones"),
	                TEXT("relations"), TEXT("contacts"), TEXT("marker_groups"), TEXT("limit_signals"), TEXT("temporary_limits"), TEXT("model"), TEXT("output"),
	                TEXT("effort"), TEXT("assistance"), TEXT("auto_avoidance"), TEXT("auto_contact_gap_cm")}))
		return false;
	const auto Avoidance = N.At(TEXT("auto_avoidance"));
	bool Enabled;
	if (!ReadAutoAvoidance(Avoidance.Value, Enabled))
		return Fail(Avoidance, TEXT("auto_avoidance must be a boolean."));
	const auto ContactGap = N.At(TEXT("auto_contact_gap_cm"));
	TOptional<double> GapCm;
	if (!ReadAutoContactGap(ContactGap.Value, GapCm))
		return Fail(ContactGap, TEXT("Supply a finite nonnegative contact gap in centimeters."));
	const FString& Alias = N.Key.Last();
	auto* Binding = Bindings.Find(Alias);
	if (!Binding || !Binding->Mesh)
		return Fail(N, TEXT("Select a Sequence binding that resolves to one skeletal mesh component."),
		            TEXT("animation_binding_unresolved"));
	FWindow Scope;
	if (!Range(N.At(TEXT("range")), nullptr, Scope))
		return false;
	Input::FAssistance Policy;
	if (!Assistance(N.At(TEXT("assistance")), Scope, Policy)) return false;
	const auto Def = N.At(TEXT("skeleton_definition"));
	FDefinitionInput* Input=nullptr;
	if (!BindingDefinition(Def,*Binding,Input)) return false;
	ModelBinding=N;
	const auto Base = N.At(TEXT("base"));
	if (Base.Value)
	{
		if (!Fields(Base, {TEXT("source")}))
			return false;
		if (!Base.At(TEXT("source")).Named({TEXT("reference"), TEXT("sequence")}))
			return Fail(Base.At(TEXT("source")), TEXT("Choose reference or sequence."));
	}
	const auto Parts = N.At(TEXT("bones")), Temp = N.At(TEXT("temporary_limits")), Signals = N.At(TEXT("limit_signals"));
	if (!Map(Parts) || !Map(Temp) || !Map(Signals))
		return false;
	TArray<FName> SignalNames;
	if (Signals.Object())
		for (const auto& Pair : Signals.Object()->Values)
		{
			auto Row = Signals.At(UaiJson::Name(Pair.Key)), Keys = Row.At(TEXT("keys"));
			if (!Fields(Row, {TEXT("keys")}))
				return false;
			if (!Keys.Value || Keys.Value->Type != EJson::Array || Keys.Value->AsArray().IsEmpty())
				return Fail(Keys, TEXT("Provide one or more timed signal values."));
			Input::FRational Last;
			for (int32 I = 0; I < Keys.Value->AsArray().Num(); ++I)
			{
				auto Key = Keys.At(I);
				Input::FRational X;
				if (!Fields(Key, {TEXT("at"), TEXT("value")}) || !Time(Key.At(TEXT("at")), X))
					return false;
				if ((I && X <= Last) || X < Scope.Begin || X > Scope.End)
					return Fail(Key.At(TEXT("at")), TEXT("Signal times must increase within the binding range."));
				auto V = Key.At(TEXT("value"));
				if (!V.Number() || V.Value->AsNumber() < 0. || V.Value->AsNumber() > 1.)
					return Fail(V, TEXT("Use a signal value between zero and one."));
				Last = X;
			}
			SignalNames.Add(FName(*Pair.Key));
		}
	TArray<FTemporaryRuleSet> Groups;
	if (Temp.Object())
		for (const auto& Pair : Temp.Object()->Values)
		{
			const FString& PairName = UaiJson::Name(Pair.Key);
			auto T = Temp.At(PairName);
			FWindow W;
			if (!Fields(T, {TEXT("range"), TEXT("bones"), TEXT("couplings"), TEXT("supports")}) ||
			    !Range(T.At(TEXT("range")), &Scope, W))
				return false;
			Groups.Add({PairName, T.Object().Get()});
		}
	if ((Parts.Object() && !Parts.Object()->Values.IsEmpty()) || !Groups.IsEmpty())
	{
		auto& Profile = Profiles.FindOrAdd({Input->Asset, Binding->Mesh});
		if (!Profile)
		{
			Profile = MakeShared<FCompiledSkeletonDefinition>();
			if (!FCompiledSkeletonDefinition::Compile(*Input->Skeleton, Input->DeclaredMesh, Binding->Mesh, *Input->Fields,
			                                          {}, *Profile, Issue))
				return false;
		}
		if (!Components(Parts, *Binding, *Profile, *Input->Fields, Scope))
			return false;
		if (!Groups.IsEmpty())
		{
			FConstraintProgram Rules;
			if (!FConstraintProgram::Compile(*Profile, *Input->Fields, Groups, SignalNames, Rules, Issue))
			{
				if (!Issue.Key.IsEmpty() && Issue.Key[0] == TEXT("temporary_limits"))
				{
					auto K = N.Key;
					K.Append(Issue.Key);
					Issue.Key = MoveTemp(K);
					Issue.File = TEXT("animation.hjson");
				}
				return false;
			}
		}
	}
	const auto Effort=N.At(TEXT("effort"));
	if (!Map(Effort)) return false;
	if (Effort.Object())
	for (const auto& P:Effort.Object()->Values)
	{
		const auto Spans=Effort.At(UaiJson::Name(P.Key));
		if (!Map(Spans,true)) return false;
		for (const auto& Item:Spans.Object()->Values)
		{
			const auto S=Spans.At(UaiJson::Name(Item.Key)), U=S.At(TEXT("usage"));
			FWindow W;
			if (!Fields(S,{TEXT("range"),TEXT("usage")}) || !Range(S.At(TEXT("range")),&Scope,W)) return false;
			if (U.Number() && U.Value->AsNumber()>=0. && U.Value->AsNumber()<=1.) continue;
			if (U.Text() && SignalNames.Contains(FName(*U.Value->AsString()))) continue;
			return Fail(U,TEXT("Supply a fraction in [0,1] or a binding limit_signals name."));
		}
	}
	TArray<Relations::FRequest> RelationsToCheck;
	if (!Relations::Read(*this,N,Scope,RelationsToCheck)) return false;
	FNode Compiled=N;
	FExpanded Scratch;
	auto& Expanded=Out?*Out:Scratch;
	Expanded.Reset();
	if (!ExpandTargets(Compiled,Expanded)) return false;
	ModelBinding=Compiled;
	if (!Targets(Compiled.At(TEXT("targets")), *Binding, Scope))
	{
		RemapIssue(Expanded);
		return false;
	}
	if (!Contacts(N.At(TEXT("contacts")), *Binding, Scope)) return false;
	if (N.At(TEXT("marker_groups")).Value)
	{
		Input::FMarkerPlan Plan;
		if (!ReadMarkerGroups(*this, N, Scope, Plan)) return false;
	}
	const auto Model = N.At(TEXT("model"));
	if (!ModelFields(Model, {TEXT("path"), TEXT("timing"), TEXT("follow")}, Scope))
		return false;
	const auto Output = N.At(TEXT("output"));
	if (Output.Value)
	{
		if (!Fields(Output, {TEXT("anim_sequence"), TEXT("start_frame"), TEXT("sample_rate"), TEXT("loop_delta"), TEXT("loop_continuity")}))
			return false;
		TOptional<FTransform> Delta;
		bool Continuous=false;
		if (!LoopSettings(Output,Delta,Continuous)) return false;
		const auto Asset = Output.At(TEXT("anim_sequence")), FrameNode = Output.At(TEXT("start_frame")),
		           Rate = Output.At(TEXT("sample_rate"));
		if (Asset.Value)
		{
			if (!Asset.Text())
				return Fail(Asset, TEXT("Supply an output animation asset path."));
			const FString Package = FPackageName::ObjectPathToPackageName(Asset.Value->AsString());
			if (!FPackageName::IsValidLongPackageName(Package))
				return Fail(Asset, TEXT("Supply a valid animation package path."));
			if (FPackageName::DoesPackageExist(Package))
			{
				auto* Existing = LoadObject<UAnimSequence>(nullptr, *Asset.Value->AsString());
				if (!Existing || Existing->GetSkeleton() != Input->Skeleton)
					return Fail(Asset, TEXT("Existing output must be an AnimSequence for this skeleton."));
			}
		}
		if (FrameNode.Value &&
		    (!FrameNode.Number() || FrameNode.Value->AsNumber() != FMath::FloorToDouble(FrameNode.Value->AsNumber())))
			return Fail(FrameNode, TEXT("Use an integer output start frame."));
		if (Rate.Value)
		{
			if (!Fields(Rate, {TEXT("numerator"), TEXT("denominator")}))
				return false;
			for (const TCHAR* Key : {TEXT("numerator"), TEXT("denominator")})
			{
				auto V = Rate.At(Key);
				if (!V.Number() || V.Value->AsNumber() < 1. || V.Value->AsNumber() > MAX_int32 ||
				    FMath::FloorToDouble(V.Value->AsNumber()) != V.Value->AsNumber())
					return Fail(V, TEXT("Use a positive integer rate."));
			}
		}
	}
	return true;
}
bool Validate(ULevelSequence& Sequence, const FJsonObject& Doc, AssetEdit::FIssue& Issue)
{
	FBindings Bindings(Sequence);
	FSourceValidator V(Sequence, Issue,Bindings);
	const FNode Root{MakeShared<FJsonValueObject>(MakeShared<FJsonObject>(Doc)), {}};
	const auto Events = Root.At(TEXT("events")), Roles = Root.At(TEXT("bone_animation"));
	if (!V.Map(Events) || !V.Map(Roles))
		return false;
	V.Events = Events.Object();
	V.Authoring=Roles;
	if (Roles.Object()) V.Definitions.Reserve(Roles.Object()->Values.Num());
	if (V.Events)
		for (const auto& Pair : V.Events->Values)
		{
			Input::FRational T;
			if (!V.Time(Events.At(UaiJson::Name(Pair.Key)), T, false))
				return false;
		}
	if (Roles.Object())
		for (const auto& Pair : Roles.Object()->Values)
			if (!V.ValidateBinding(Roles.At(UaiJson::Name(Pair.Key))))
				return false;
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Source
