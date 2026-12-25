#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneMotionModels.h"
#include "UeAgentJsonFields.h"

namespace UE::UAI::BoneAuthoring::Models
{
namespace
{
using DomainAdapters::Sequence::Animation::EMotionInput;
FObject Child(const FJsonObject *O, const FString &K)
{
	const FObject *V = nullptr;
	return O && O->TryGetObjectField(K, V) ? *V : nullptr;
}
bool Allows(const FJsonObject &D, const TCHAR *Key, const FString &Actual)
{
	const TArray<FValue> *Options = nullptr;
	return !D.HasField(Key) || (D.TryGetArrayField(Key, Options) && Options->ContainsByPredicate([&](const FValue &V) {
		return V && V->Type == EJson::String && V->AsString() == Actual;
	}));
}
bool Applicable(const FProvider &Provider, const FBindingScope &Scope, const FUse &Use, FString &Why)
{
	FString Version;
	if (!Provider.Description->TryGetStringField(TEXT("version"), Version) || Version.IsEmpty())
	{
		Why = TEXT("The bone model descriptor needs a version.");
		return false;
	}
	if (!Scope.Binding.IsValid() || !(Use.Range.Begin < Use.Range.End))
	{
		Why = TEXT("The model needs a resolved native binding and a nonempty interval.");
		return false;
	}
	if (!Provider.External)
		return true;
	const auto Inputs = Child(Provider.Description.Get(), TEXT("inputs"));
	const auto D = Child(Inputs.Get(), TEXT("bone"));
	if (!D || !Allows(*D, TEXT("skeletons"), Scope.Skeleton) || !Allows(*D, TEXT("meshes"), Scope.Mesh) ||
	    !Allows(*D, TEXT("definitions"), Scope.Definition) ||
	    (!Use.Channel.IsNone() && !Allows(*D, TEXT("channels"), Use.Channel.ToString())))
	{
		Why =
		    TEXT("The actual skeleton, mesh, definition or selected channel is outside the provider's declared scope.");
		return false;
	}
	const double Duration = Use.Range.End.AsDouble() - Use.Range.Begin.AsDouble();
	double Limit = 0;
	for (const TCHAR *K : {TEXT("min_seconds"), TEXT("max_seconds")})
	{
		if (!D->HasField(K))
			continue;
		if (!D->TryGetNumberField(K, Limit) || !FMath::IsFinite(Limit) || Limit < 0 ||
		    (FCString::Strcmp(K, TEXT("min_seconds")) == 0 ? Duration < Limit : Duration > Limit))
		{
			Why = FString::Printf(TEXT("The selected duration %.9g seconds does not satisfy %s."), Duration, K);
			return false;
		}
	}
	const FObject *Required = nullptr;
	if (!D->HasField(TEXT("required_bones")))
		return true;
	if (!D->TryGetObjectField(TEXT("required_bones"), Required) || !Scope.Tree)
	{
		Why = TEXT("The provider requires a native bone tree.");
		return false;
	}
	for (const auto &Pair : (*Required)->Values)
	{
		const FString& PairName = UaiJson::Name(Pair.Key);
		const auto *Index = Scope.Tree->IndexByName.Find(FName(*Pair.Key));
		const auto *Bone = Index ? &Scope.Tree->Bones[*Index] : nullptr;
		if (!Bone || Bone->MeshIndex == INDEX_NONE || Bone->Frame.Name.ToString() != PairName ||
		    Pair.Value->Type != EJson::Object)
		{
			Why = TEXT("Required native bone is unavailable: ") + PairName;
			return false;
		}
		const auto RequiredBone = Pair.Value->AsObject();
		FString Parent;
		const FString Actual =
		    Bone->Parent == INDEX_NONE ? FString() : Scope.Tree->Bones[Bone->Parent].Frame.Name.ToString();
		if (RequiredBone->HasField(TEXT("parent")) &&
		    (!RequiredBone->TryGetStringField(TEXT("parent"), Parent) || Parent != Actual))
		{
			Why = TEXT("Required parent differs for ") + PairName + TEXT("; actual parent is ") + Actual;
			return false;
		}
		const TArray<FValue> *Components = nullptr;
		if (!RequiredBone->HasField(TEXT("components")))
			continue;
		if (!RequiredBone->TryGetArrayField(TEXT("components"), Components))
		{
			Why = TEXT("Invalid component requirements.");
			return false;
		}
		for (const auto &V : *Components)
		{
			bool Found = false;
			for (int32 I = 0; I < int32(EJointComponent::Count); ++I)
				if (V->Type == EJson::String && V->AsString() == ComponentName(EJointComponent(I)).ToString())
				{
					Found = Scope.Independent(Bone->Frame.Name, EJointComponent(I));
					break;
				}
			if (!Found)
			{
				Why = TEXT("Required independent component is unavailable on ") + PairName;
				return false;
			}
		}
	}
	return true;
}
FObject ParameterSchema(const FProvider &Provider, const FString &Role)
{
	if (Provider.External || Role != TEXT("follow"))
		return Child(Provider.Description.Get(), TEXT("params"));
	static const FObject Schema = [] {
		auto Gravity = MakeShared<FJsonObject>();
		Gravity->SetStringField(TEXT("type"), TEXT("number"));
		Gravity->SetNumberField(TEXT("min"), 0.);
		Gravity->SetNumberField(TEXT("max"), 1.);
		Gravity->SetNumberField(TEXT("default"), 0.);
		auto S = MakeShared<FJsonObject>();
		S->SetObjectField(TEXT("gravity_scale"), Gravity);
		return S;
	}();
	return Schema;
}
bool Parameters(const FObject &Schema, const FObject &Params, FString &Field, FString &Why)
{
	if (Params)
		for (const auto &Pair : Params->Values)
			if (!Schema || !Schema->HasField(Pair.Key))
			{
				Field = UaiJson::Name(Pair.Key);
				Why = TEXT("Unknown model parameter.");
				return false;
			}
	if (!Schema)
		return true;
	for (const auto &Pair : Schema->Values)
	{
		Field = UaiJson::Name(Pair.Key);
		const auto D = Child(Schema.Get(), Field);
		FString Type;
		if (!D || !D->TryGetStringField(TEXT("type"), Type))
		{
			Why = TEXT("The provider did not declare a parameter type.");
			return false;
		}
		const auto V = Params ? Params->TryGetField(Field) : nullptr;
		bool Needed = false;
		D->TryGetBoolField(TEXT("required"), Needed);
		if (!V)
		{
			if (Needed)
			{
				Why = TEXT("A required model parameter is missing.");
				return false;
			}
			continue;
		}
		bool Ok = false;
		if (Type == TEXT("number") || Type == TEXT("integer"))
		{
			double N = 0, Limit = 0;
			Ok = V->Type == EJson::Number && V->TryGetNumber(N) && FMath::IsFinite(N) &&
			     (Type != TEXT("integer") || FMath::FloorToDouble(N) == N) &&
			     (!D->TryGetNumberField(TEXT("min"), Limit) || N >= Limit) &&
			     (!D->TryGetNumberField(TEXT("max"), Limit) || N <= Limit);
		}
		else if (Type == TEXT("boolean"))
			Ok = V->Type == EJson::Boolean;
		else if (Type == TEXT("string"))
			Ok = V->Type == EJson::String && Allows(*D, TEXT("choices"), V->AsString());
		if (!Ok)
		{
			Why = TEXT("The parameter does not satisfy its declared type, choices or bounds.");
			return false;
		}
	}
	return true;
}
} // namespace
bool FBindingScope::Independent(FName Bone, EJointComponent C) const
{
	const auto *I = Tree ? Tree->IndexByName.Find(Bone) : nullptr;
	if (!I || Tree->Bones[*I].MeshIndex == INDEX_NONE || !Tree->Bones[*I].Frame.IsOpen(C))
		return false;
	const auto Bones = Child(Overrides, TEXT("bones")), Row = Child(Bones.Get(), Bone.ToString()),
	           Derived = Child(Row.Get(), TEXT("derived"));
	return !Derived || !Derived->HasField(ComponentName(C).ToString());
}
bool Resolve(FRegistry &Registry, const FBindingScope &Scope, const FUse &Use, const FObject &Selection,
             FSelection &Out, AssetEdit::FIssue &Issue,const FProvider* FrozenTheory)
{
	auto Fail = [&](const TCHAR *Code, const FString &Message, TArray<FString> Path) {
		Issue = {Code, Message, MoveTemp(Path)};
		Issue.File = TEXT("animation.hjson");
		return false;
	};
	FString Id = TEXT("theory");
	FObject Params;
	const auto &At = Use.SelectionSource.IsEmpty() ? Use.Source : Use.SelectionSource;
	auto IdPath = At;
	IdPath.Add(TEXT("id"));
	if (Selection)
	{
		if (!Selection->TryGetStringField(TEXT("id"), Id) || Id.IsEmpty())
			return Fail(TEXT("animation_model_unavailable"), TEXT("Supply a model id."), IdPath);
		for (const auto &Pair : Selection->Values)
			if (Pair.Key != TEXT("id") && Pair.Key != TEXT("params"))
			{
				auto Path = At;
				Path.Add(UaiJson::Name(Pair.Key));
				return Fail(TEXT("invalid_bone_animation"), TEXT("Unknown selection field."), Path);
			}
		Params = Child(Selection.Get(), TEXT("params"));
		if (Selection->HasField(TEXT("params")) && !Params)
		{
			auto Path = At;
			Path.Add(TEXT("params"));
			return Fail(TEXT("invalid_bone_animation"), TEXT("Supply a parameters object."), Path);
		}
	}
	const auto *P = FrozenTheory && Id==TEXT("theory") ? (FrozenTheory->Supports(Use.Role,EMotionInput::Bone) ? FrozenTheory : nullptr) : Registry.Find(Id, Use.Role, EMotionInput::Bone);
	if (!P)
		return Fail(TEXT("animation_model_unavailable"),
		            TEXT("No bone model registered for ") + Use.Role + TEXT(" with id ") + Id, IdPath);
	FString Why, Field;
	if (!Applicable(*P, Scope, Use, Why))
		return Fail(TEXT("animation_model_scope_mismatch"), Id + TEXT(": ") + Why, IdPath);
	if (!Parameters(ParameterSchema(*P, Use.Role), Params, Field, Why))
	{
		auto Path = At;
		Path.Append({TEXT("params"), Field});
		return Fail(TEXT("animation_model_parameter_invalid"), Why, Path);
	}
	Out = {P, Id, P->Description->GetStringField(TEXT("version")), Params};
	return true;
}
TArray<FValue> Options(FRegistry &Registry, const FBindingScope &Scope, const FUse &Use)
{
	TArray<FValue> Out;
	for (const auto &P : Registry.All())
	{
		FString Why;
		if (!P.Supports(Use.Role, EMotionInput::Bone) || !Applicable(P, Scope, Use, Why))
			continue;
		auto D = MakeShared<FJsonObject>();
		D->SetStringField(TEXT("id"), P.Description->GetStringField(TEXT("id")));
		D->SetStringField(TEXT("version"), P.Description->GetStringField(TEXT("version")));
		if (auto Params = ParameterSchema(P, Use.Role))
			D->SetObjectField(TEXT("params"), Params);
		if (auto Inputs = Child(P.Description.Get(), TEXT("inputs")))
			if (auto Bone = Child(Inputs.Get(), TEXT("bone")))
				D->SetObjectField(TEXT("scope"), Bone);
		Out.Add(MakeShared<FJsonValueObject>(D));
	}
	return Out;
}
} // namespace UE::UAI::BoneAuthoring::Models
