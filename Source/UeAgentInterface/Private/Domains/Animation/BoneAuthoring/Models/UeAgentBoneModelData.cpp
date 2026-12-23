#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneModelData.h"
#include "String/LexFromString.h"
#include <numeric>

namespace UE::UAI::BoneAuthoring::Models::Data
{
FObject Time(FRational T)
{
	auto O = New();
	O->SetStringField(TEXT("numerator"), LexToString(T.Numerator));
	O->SetStringField(TEXT("denominator"), LexToString(T.Denominator));
	return O;
}
bool ReadTime(const FObject &O, FRational &T)
{
	FString N, D;
	if (!O || !O->TryGetStringField(TEXT("numerator"), N) || !O->TryGetStringField(TEXT("denominator"), D) ||
	    !LexTryParseString(T.Numerator, *N) || !LexTryParseString(T.Denominator, *D) || T.Denominator <= 0 ||
	    LexToString(T.Numerator) != N || LexToString(T.Denominator) != D)
		return false;
	return T.Numerator != MIN_int64 && std::gcd(T.Numerator, T.Denominator) == 1;
}
FValue Value(const FVector4d &V, int32 N)
{
	if (N == 1)
		return Num(V.X);
	TArray<FValue> A;
	A.Reserve(N);
	for (int32 I = 0; I < N; ++I)
		A.Add(Num(V[I]));
	return MakeShared<FJsonValueArray>(MoveTemp(A));
}
bool ReadValue(const FValue &V, int32 N, FVector4d &Out)
{
	if (!V || N < 1 || N > 4)
		return false;
	if (N == 1)
		return V->Type == EJson::Number && V->TryGetNumber(Out.X) && FMath::IsFinite(Out.X);
	const TArray<FValue> *A = nullptr;
	if (!V->TryGetArray(A) || A->Num() != N)
		return false;
	for (int32 I = 0; I < N; ++I)
		if (!(*A)[I] || (*A)[I]->Type != EJson::Number || !(*A)[I]->TryGetNumber(Out[I]) || !FMath::IsFinite(Out[I]))
			return false;
	return true;
}
bool Rotation(const FUse &U)
{
	return U.Channel == TEXT("orientation");
}
bool Scale(const FUse &U)
{
	return U.Channel == TEXT("scale") || U.Channel == TEXT("scale_x") || U.Channel == TEXT("scale_y") ||
	       U.Channel == TEXT("scale_z");
}
int32 Dimensions(const FUse &U)
{
	if (U.Role == TEXT("timing"))
		return 1;
	if (Rotation(U))
		return 4;
	return U.Role == TEXT("follow") ? 1 : 3;
}
FString Unit(const FUse &U)
{
	if (Rotation(U))
		return TEXT("degrees");
	if (Scale(U))
		return TEXT("log_ratio");
	if (U.Channel == TEXT("position"))
		return TEXT("cm");
	for (int32 I = 0; I < int32(EJointComponent::Count); ++I)
		if (ComponentName(EJointComponent(I)) == U.Channel)
			return ComponentUnit(EJointComponent(I));
	return {};
}
bool ValidValue(const FUse &U, const FVector4d &V, int32 N)
{
	for (int32 I = 0; I < N; ++I)
		if (!FMath::IsFinite(V[I]))
			return false;
	if (U.Role == TEXT("timing"))
		return V.X >= 0;
	if (Rotation(U))
		return FMath::Abs(FQuat(V.X, V.Y, V.Z, V.W).SizeSquared() - 1.) <= 1e-5;
	if (Scale(U))
		for (int32 I = 0; I < N; ++I)
			if (V[I] <= 0)
				return false;
	return true;
}
FVector Difference(const FUse &U, const FVector4d &A, const FVector4d &B, int32 N, uint8 Mask)
{
	if (U.Role != TEXT("timing") && Rotation(U))
	{
		FQuat Q = FQuat(B.X, B.Y, B.Z, B.W) * FQuat(A.X, A.Y, A.Z, A.W).Inverse();
		Q.Normalize();
		if (Q.W < 0)
			Q = Q * -1.;
		return Q.ToRotationVector() * (180. / UE_PI);
	}
	FVector D = FVector::ZeroVector;
	for (int32 I = 0; I < FMath::Min(N, 3); ++I)
		if (Mask & (1 << I))
			D[I] = U.Role != TEXT("timing") && Scale(U) ? FMath::Loge(B[I]) - FMath::Loge(A[I]) : B[I] - A[I];
	return D;
}
FVector4d Interpolate(const FUse &U, const FVector4d &A, const FVector4d &B, int32 N, double T)
{
	if (U.Role != TEXT("timing") && Rotation(U))
	{
		const auto Q = FQuat::Slerp(FQuat(A.X, A.Y, A.Z, A.W), FQuat(B.X, B.Y, B.Z, B.W), T).GetNormalized();
		return FVector4d(Q.X, Q.Y, Q.Z, Q.W);
	}
	FVector4d V(0, 0, 0, 0);
	for (int32 I = 0; I < N; ++I)
		V[I] = U.Role != TEXT("timing") && Scale(U) ? FMath::Exp(FMath::Lerp(FMath::Loge(A[I]), FMath::Loge(B[I]), T))
		                                            : FMath::Lerp(A[I], B[I], T);
	return V;
}
FObject Identity(const FBindingScope &Scope, const FUse &U)
{
	auto P = New();
	P->SetStringField(TEXT("binding"), Scope.Binding.ToString(EGuidFormats::DigitsWithHyphens));
	P->SetStringField(TEXT("bone"), U.Bone.ToString());
	P->SetStringField(TEXT("channel"), U.Channel.ToString());
	P->SetStringField(TEXT("role"), U.Role);
	P->SetStringField(TEXT("unit"), Unit(U));
	TArray<FValue> At;
	for (const auto &K : U.Source)
		At.Add(Str(K));
	P->SetArrayField(TEXT("at"), At);
	P->SetObjectField(TEXT("begin"), Time(U.Range.Begin));
	P->SetObjectField(TEXT("end"), Time(U.Range.End));
	return P;
}
static FObject SRT(const FTransform &T)
{
	auto O = New();
	const auto P = T.GetTranslation(), S = T.GetScale3D();
	const auto Q = T.GetRotation();
	O->SetField(TEXT("p_cm"), Value(FVector4d(P.X, P.Y, P.Z, 0), 3));
	O->SetField(TEXT("q_xyzw"), Value(FVector4d(Q.X, Q.Y, Q.Z, Q.W), 4));
	O->SetField(TEXT("scale"), Value(FVector4d(S.X, S.Y, S.Z, 0), 3));
	return O;
}
FObject Coordinates(const FBindingScope &S)
{
	auto O = New();
	O->SetStringField(TEXT("definition"), S.Definition);
	O->SetStringField(TEXT("skeleton"), S.Skeleton);
	O->SetStringField(TEXT("mesh"), S.Mesh);
	TArray<FValue> Rows;
	Rows.Reserve(S.Tree->Bones.Num());
	for (const auto &Bone : S.Tree->Bones)
	{
		auto R = New();
		R->SetStringField(TEXT("name"), Bone.Frame.Name.ToString());
		R->SetNumberField(TEXT("parent"), Bone.Parent);
		const auto Q = Bone.Frame.Basis;
		R->SetField(TEXT("basis_xyzw"), Value(FVector4d(Q.X, Q.Y, Q.Z, Q.W), 4));
		R->SetObjectField(TEXT("reference_local"), SRT(Bone.Frame.ReferenceLocal));
		R->SetObjectField(TEXT("zero_local"), SRT(Bone.Frame.ZeroLocal));
		TArray<FValue> Open;
		for (int32 I = 0; I < int32(EJointComponent::Count); ++I)
			if (S.Independent(Bone.Frame.Name, EJointComponent(I)))
				Open.Add(Str(ComponentName(EJointComponent(I)).ToString()));
		R->SetArrayField(TEXT("independent"), MoveTemp(Open));
		Rows.Add(Obj(R));
	}
	O->SetArrayField(TEXT("bones"), MoveTemp(Rows));
	return O;
}
FObject Frames(const Input::FInputSnapshot &Snapshot)
{
	auto O = New();
	TArray<FValue> Rows, Retained;
	TArray<FRational> Times;
	Snapshot.Times.GetKeys(Times);
	Times.Sort();
	auto Layout = New();
	for (const auto &Pair : Snapshot.Bindings)
	{
		TArray<FValue> Bones;
		for (const auto &B : Pair.Value.Skeleton.Bones)
			Bones.Add(Str(B.Frame.Name.ToString()));
		Layout->SetArrayField(Pair.Key, MoveTemp(Bones));
	}
	O->SetObjectField(TEXT("bone_order"), Layout);
	for (const auto &T : Times)
	{
		auto R = New(), Poses = New();
		R->SetObjectField(TEXT("seconds"), Time(T));
		for (const auto &Pair : Snapshot.Times[T].Poses)
		{
			const auto &P = Pair.Value;
			auto B = New();
			B->SetObjectField(TEXT("component_world"), SRT(P.ComponentWorld));
			B->SetObjectField(TEXT("binding_world"), SRT(P.BindingWorld));
			TArray<FValue> Locals;
			for (const auto &L : P.NativeLocal)
				Locals.Add(Obj(SRT(L)));
			B->SetArrayField(TEXT("native_local"), MoveTemp(Locals));
			TArray<FValue> Clips;
			for (const auto &C : P.Clips)
			{
				auto Clip = New();
				Clip->SetStringField(TEXT("asset"), Snapshot.Bindings[Pair.Key].Sections[C.Section].Source);
				Clip->SetNumberField(TEXT("seconds"), C.Seconds);
				Clip->SetNumberField(TEXT("weight"), C.Weight);
				Clips.Add(Obj(Clip));
			}
			B->SetArrayField(TEXT("clips"), MoveTemp(Clips));
			Poses->SetObjectField(Pair.Key, B);
		}
		R->SetObjectField(TEXT("poses"), Poses);
		Rows.Add(Obj(R));
	}
	for (const auto &K : Snapshot.Retained)
	{
		auto R = New();
		R->SetStringField(TEXT("bone"), K.Bone.ToString());
		R->SetStringField(TEXT("component"), K.Component.ToString());
		R->SetObjectField(TEXT("begin"), Time(K.Window.Begin));
		R->SetObjectField(TEXT("end"), Time(K.Window.End));
		Retained.Add(Obj(R));
	}
	O->SetArrayField(TEXT("times"), MoveTemp(Rows));
	O->SetArrayField(TEXT("keep_native"), MoveTemp(Retained));
	return O;
}
} // namespace UE::UAI::BoneAuthoring::Models::Data
