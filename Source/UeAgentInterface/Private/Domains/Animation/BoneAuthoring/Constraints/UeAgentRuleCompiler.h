#pragma once

#include "Domains/Animation/BoneAuthoring/Constraints/UeAgentBoneConstraints.h"
#include "Dom/JsonObject.h"
#include "UeAgentAssetEdit.h"

namespace UE::UAI::BoneAuthoring::RuleCompiler
{
using FPath = TArray<FString>;
using FValue = TSharedPtr<FJsonValue>;
using FObject = TSharedPtr<FJsonObject>;
inline FPath At(FPath P, const FString& K) { P.Add(K); return P; }
inline FObject Obj(const FValue& V) { return V && V->Type == EJson::Object ? V->AsObject() : nullptr; }
inline FObject Child(const FJsonObject& O, const FString& K) { return Obj(O.TryGetField(K)); }
inline bool Finite(const FValue& V, double& N) { return V && V->Type == EJson::Number && V->TryGetNumber(N) && FMath::IsFinite(N); }
bool Fail(AssetEdit::FIssue& Issue, FPath Path, FString Why);
bool Compute(ERuleOp Op, TConstArrayView<double> Inputs, double& Value);
double Curve(TConstArrayView<FVector2D> Points, double Input);
double ReadScalar(const FJointCoordinates& Pose, EJointComponent Component);
void WriteScalar(FJointCoordinates& Pose, EJointComponent Component, double Value);
ERuleUnit UnitOf(EJointComponent Id);

struct FCompiler
{
	FConstraintProgram& P;
	AssetEdit::FIssue& Issue;
	int32 Group = INDEX_NONE;
	bool bDerived = false, bHasMesh = false;
	TMap<FString,int32> SupportByName;
	bool Bad(FPath K, FString Why) { return Fail(Issue, MoveTemp(K), MoveTemp(Why)); }
	int32 Bone(const FValue& V, const FPath& K);
	bool Scalar(int32 BoneId, const FString& Name, const FPath& K, FRuleScalar& Out);
	int32 ScalarExpr(FRuleScalar S, const FPath& K);
	int32 Expression(const FValue& V, const FPath& K, TOptional<ERuleUnit> Expected = {});
	int32 Parse(const FValue& V, const FPath& K, TOptional<ERuleUnit> LiteralUnit);
	bool BoneRows(const FJsonObject& Bones, const FPath& K, bool Temporary);
	bool Limits(int32 BoneId, const FJsonObject& Object, const FPath& K, const FObject& Margins, const FPath& MarginPath);
	bool Couplings(const FJsonObject& Object, const FPath& K);
	bool Region(FNumericConstraint& R, const FJsonObject& O, int32 BoneId, const FPath& K, bool Three);
	bool Geometry(const FString& Name, const FString& Type, const FJsonObject& O, const FPath& K);
	bool Anchors(const FJsonObject& Object, const FPath& K);
	bool Finish();
};
}
