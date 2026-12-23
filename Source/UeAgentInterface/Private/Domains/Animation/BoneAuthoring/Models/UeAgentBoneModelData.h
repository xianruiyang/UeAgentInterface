#pragma once

#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneMotionModels.h"

namespace UE::UAI::BoneAuthoring::Models::Data
{
inline FObject New()
{
	return MakeShared<FJsonObject>();
}
inline FValue Num(double V)
{
	return MakeShared<FJsonValueNumber>(V);
}
inline FValue Str(const FString &V)
{
	return MakeShared<FJsonValueString>(V);
}
inline FValue Obj(const FObject &V)
{
	return MakeShared<FJsonValueObject>(V);
}
inline FObject Child(const FObject &O, const TCHAR *N)
{
	const FObject *V = nullptr;
	return O && O->TryGetObjectField(N, V) ? *V : nullptr;
}
FObject Time(FRational V);
bool ReadTime(const FObject &O, FRational &V);
FValue Value(const FVector4d &V, int32 Dimensions);
bool ReadValue(const FValue &V, int32 Dimensions, FVector4d &Out);
int32 Dimensions(const FUse &Use);
FString Unit(const FUse &Use);
bool Rotation(const FUse &Use);
bool Scale(const FUse &Use);
bool ValidValue(const FUse &Use, const FVector4d &Value, int32 N);
FVector Difference(const FUse &Use, const FVector4d &A, const FVector4d &B, int32 N, uint8 Axes);
FVector4d Interpolate(const FUse &Use, const FVector4d &A, const FVector4d &B, int32 N, double U);
FObject Identity(const FBindingScope &Scope, const FUse &Use);
FObject Coordinates(const FBindingScope &Scope);
FObject Frames(const Input::FInputSnapshot &Snapshot);
bool Theory(const FOperation &Op, FFrameRate Display, const FObject &Identity, const FObject &Clock, FCandidate &Native,
            FObject &Reply, AssetEdit::FIssue &Issue);
bool Accept(const FBindingScope &Scope, const FOperation &Op, const FSelection &Selection, const FObject &Identity,
            const FObject &Clock, const FObject &Reply, FCandidate &Out, AssetEdit::FIssue &Issue, FCandidate &&Native);
} // namespace UE::UAI::BoneAuthoring::Models::Data
