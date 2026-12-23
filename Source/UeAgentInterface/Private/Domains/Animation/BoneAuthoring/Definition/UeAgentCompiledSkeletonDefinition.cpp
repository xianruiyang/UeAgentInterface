#include "Domains/Animation/BoneAuthoring/Definition/UeAgentCompiledSkeletonDefinition.h"

#include "Animation/Skeleton.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentSkeletonDefinition.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalDefinition.h"
#include "Dom/JsonObject.h"
#include "Engine/SkeletalMesh.h"
#include "Math/RotationMatrix.h"
#include "ReferenceSkeleton.h"
#include "UeAgentAssetEdit.h"

namespace UE::UAI::BoneAuthoring
{
namespace
{
using FObject = TSharedPtr<FJsonObject>;

bool Failure(AssetEdit::FIssue& Issue, TArray<FString> Key, FString Message)
{
	Issue = {TEXT("invalid_joint_frame"), MoveTemp(Message), MoveTemp(Key)};
	Issue.File = TEXT("skeleton-definition.hjson");
	return false;
}

FObject Child(const FJsonObject& Object, const FString& Name)
{
	const FObject* Result = nullptr;
	return Object.TryGetObjectField(Name, Result) ? *Result : nullptr;
}

bool Numbers(const FJsonObject& Object, const FString& Name, TArrayView<double> Out)
{
	const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
	if (!Object.TryGetArrayField(Name, Values) || Values->Num() != Out.Num()) return false;
	for (int32 N = 0; N < Out.Num(); ++N)
	{
		if ((*Values)[N]->Type != EJson::Number || !(*Values)[N]->TryGetNumber(Out[N]) || !FMath::IsFinite(Out[N])) return false;
	}
	return true;
}

bool VectorField(const FJsonObject& Object, const FString& Name, FVector& Out)
{
	double Values[3];
	if (!Numbers(Object, Name, Values)) return false;
	Out = FVector(Values[0], Values[1], Values[2]);
	return true;
}

bool ParseFrame(const FJsonObject& Row, FJointFrame& Frame, AssetEdit::FIssue& Issue)
{
	auto Fail = [&](const TCHAR* Field, const TCHAR* Why)
	{
		return Failure(Issue, {TEXT("bones"), Frame.Name.ToString(), Field}, Why);
	};
	if (Row.HasField(TEXT("rotation")))
	{
		static const TMap<FString,EJointRotation> Modes = {{TEXT("fixed"), EJointRotation::Fixed}, {TEXT("hinge"), EJointRotation::Hinge},
			{TEXT("ball"), EJointRotation::Ball}, {TEXT("rotation_vector"), EJointRotation::RotationVector}, {TEXT("orientation"), EJointRotation::Orientation}};
		FString Name;
		const auto* Mode = Row.TryGetStringField(TEXT("rotation"), Name) ? Modes.Find(Name) : nullptr;
		if (!Mode) return Fail(TEXT("rotation"), TEXT("Choose fixed, hinge, ball, rotation_vector or orientation."));
		Frame.Rotation = *Mode;
	}
	for (const bool Scale : {false,true})
	{
		const TCHAR* Field = Scale ? TEXT("scale") : TEXT("translation");
		if (!Row.HasField(Field)) continue;
		TArray<FString> Axes;
		if (!Row.TryGetStringArrayField(Field, Axes)) return Fail(Field, TEXT("Expected an array of x, y, z axes."));
		uint8& Mask = Scale ? Frame.ScaleAxes : Frame.SlideAxes;
		for (const FString& Axis : Axes)
		{
			const int Index = Axis == TEXT("x") ? 0 : Axis == TEXT("y") ? 1 : Axis == TEXT("z") ? 2 : INDEX_NONE;
			if (Index == INDEX_NONE || (Mask & (1 << Index))) return Fail(Field, TEXT("Select each enabled x, y, z axis once."));
			Mask |= (1 << Index);
		}
	}
	if (const auto Basis = Row.TryGetField(TEXT("joint_basis")))
	{
		if (Basis->Type == EJson::Object)
		{
			FVector X, Y;
			const auto B = Basis->AsObject();
			if (B->Values.Num() != 2 || !VectorField(*B, TEXT("x"), X) || !VectorField(*B, TEXT("y"), Y))
				return Fail(TEXT("joint_basis"), TEXT("Supply finite joint X and Y direction vectors."));
			const double XL = X.Length(), YL = Y.Length();
			if (!(XL > 1.e-8 && YL > 1.e-8) || !FMath::IsFinite(XL) || !FMath::IsFinite(YL))
				return Fail(TEXT("joint_basis"), TEXT("Both joint directions need finite length greater than 1e-8."));
			X /= XL;
			Y /= YL;
			Y -= X * FVector::DotProduct(X,Y);
			const double Perpendicular = Y.Length();
			if (Perpendicular < 1.e-6) return Fail(TEXT("joint_basis"), TEXT("The joint X and Y directions are collinear or nearly collinear."));
			Frame.Basis = FRotationMatrix::MakeFromXY(X, Y / Perpendicular).ToQuat().GetNormalized();
		}
		else if (Basis->Type != EJson::String || Basis->AsString() != TEXT("reference"))
			return Fail(TEXT("joint_basis"), TEXT("Choose reference or a pair of joint axes."));
	}
	if (Row.HasField(TEXT("zero_pose")))
	{
		const auto Zero = Child(Row, TEXT("zero_pose"));
		FVector Translation, Scale;
		double Q[4];
		if (!Zero || Zero->Values.Num() != 3 || !VectorField(*Zero, TEXT("translation_cm"), Translation)
			|| !Numbers(*Zero, TEXT("rotation_xyzw"), Q) || !VectorField(*Zero, TEXT("scale"), Scale))
			return Fail(TEXT("zero_pose"), TEXT("Supply finite translation_cm[3], rotation_xyzw[4] and scale[3]."));
		const FQuat Rotation(Q[0], Q[1], Q[2], Q[3]);
		if (FMath::Abs(Rotation.Size() - 1.) > 1.e-4 || Scale.GetMin() <= 0.)
			return Fail(TEXT("zero_pose"), TEXT("The zero pose needs a unit quaternion (tolerance 1e-4) and positive scale."));
		Frame.ZeroLocal = FTransform(Rotation.GetNormalized(), Translation, Scale);
	}
	return true;
}
}

bool FCompiledSkeletonDefinition::Compile(const UUeAgentSkeletonDefinition& D, USkeletalMesh* BindingMesh,
	TConstArrayView<FName> Selection, FCompiledSkeletonDefinition& Out, AssetEdit::FIssue& Issue)
{
	USkeleton* Skeleton = D.Skeleton.LoadSynchronous();
	USkeletalMesh* Declared = D.TargetMesh.LoadSynchronous();
	auto Fields = D.ReadOverrides();
	if (!Skeleton || !Fields || (!D.TargetMesh.IsNull() && !Declared))
		return Failure(Issue, {!Skeleton ? TEXT("skeleton") : !Fields ? TEXT("bones") : TEXT("target_mesh")}, TEXT("A saved definition dependency could not be loaded."));
	return Compile(*Skeleton, Declared, BindingMesh, *Fields, Selection, Out, Issue);
}

bool FCompiledSkeletonDefinition::Compile(const USkeleton& Skeleton, const USkeletalMesh* Declared, const USkeletalMesh* Bound,
	const FJsonObject& Fields, TConstArrayView<FName> Selection, FCompiledSkeletonDefinition& Out, AssetEdit::FIssue& Issue)
{
	const USkeletalMesh* Mesh = Bound ? Bound : Declared;
	if (Mesh && ((Bound && Declared && Bound != Declared) || Mesh->GetSkeleton() != &Skeleton))
		return Failure(Issue, {TEXT("target_mesh")}, FString::Printf(TEXT("Mesh %s uses %s; this definition expects %s on skeleton %s."),
			*Mesh->GetPathName(), *GetPathNameSafe(Mesh->GetSkeleton()), Declared ? *Declared->GetPathName() : TEXT("a compatible mesh"), *Skeleton.GetPathName()));
	const auto Pose = Child(Fields, TEXT("reference_pose"));
	FString From = TEXT("skeleton");
	if (Fields.HasField(TEXT("reference_pose")) && (!Pose || !Pose->TryGetStringField(TEXT("source"), From) ||
		(From != TEXT("skeleton") && From != TEXT("mesh")) || (From == TEXT("mesh") && !Declared)))
		return Failure(Issue, {TEXT("reference_pose"),TEXT("source")}, TEXT("Choose skeleton or choose mesh with an explicit target_mesh."));
	const bool MeshZero = From == TEXT("mesh");
	const auto& Ref = Skeleton.GetReferenceSkeleton();
	const auto& Names = Ref.GetRawRefBoneInfo();
	const auto& Poses = Ref.GetRawRefBonePose();
	const auto* MeshRef = Mesh ? &Mesh->GetRefSkeleton() : nullptr;
	TArray<int32> Chosen;
	if (!Selection.IsEmpty())
	{
		TSet<int32> Indices;
		for (FName Name : Selection)
		{
			int32 I = Ref.FindRawBoneIndex(Name);
			if (I == INDEX_NONE) return Failure(Issue, {TEXT("bones"), Name.ToString()}, TEXT("No such raw skeleton bone."));
			while (I != INDEX_NONE && !Indices.Contains(I))
			{
				Indices.Add(I);
				I = Names[I].ParentIndex;
			}
		}
		Chosen = Indices.Array();
		Chosen.Sort();
	}
	const auto Overrides = Child(Fields, TEXT("bones"));
	FCompiledSkeletonDefinition Result;
	Result.DeclaredMeshLODCount = Declared ? Declared->GetLODNum() : INDEX_NONE;
	const int32 Count = Selection.IsEmpty() ? Names.Num() : Chosen.Num();
	Result.Bones.Reserve(Count);
	Result.IndexByName.Reserve(Count);
	for (int32 N = 0; N < Count; ++N)
	{
		const int32 Raw = Selection.IsEmpty() ? N : Chosen[N];
		const auto& Info = Names[Raw];
		FCompiledBone& Bone = Result.Bones.AddDefaulted_GetRef();
		Bone.Frame.Name = Info.Name;
		Bone.SkeletonIndex = Raw;
		if (Info.ParentIndex != INDEX_NONE)
			Bone.Parent = Selection.IsEmpty() ? Info.ParentIndex : Result.IndexByName.FindChecked(Names[Info.ParentIndex].Name);
		Result.IndexByName.Add(Info.Name, N);
		const FString Name = Info.Name.ToString();
		auto Definition = Overrides ? Child(*Overrides, Name) : nullptr;
		Bone.MeshIndex = MeshRef ? MeshRef->FindRawBoneIndex(Info.Name) : INDEX_NONE;
		Bone.Frame.ReferenceLocal = Poses[Raw];
		if (MeshRef && Bone.MeshIndex != INDEX_NONE)
		{
			const int32 MeshParent = MeshRef->GetRawParentIndex(Bone.MeshIndex);
			const FName NativeParent = Info.ParentIndex == INDEX_NONE ? NAME_None : Names[Info.ParentIndex].Name;
			const FName ActualParent = MeshParent == INDEX_NONE ? NAME_None : MeshRef->GetRawRefBoneInfo()[MeshParent].Name;
			if (ActualParent != NativeParent)
				return Failure(Issue, {TEXT("bones"), Name}, FString::Printf(TEXT("Mesh parent %s differs from Skeleton parent %s."), *ActualParent.ToString(), *NativeParent.ToString()));
			if (MeshZero)
			{
				Bone.Frame.ReferenceLocal = MeshRef->GetRawRefBonePose()[Bone.MeshIndex];
				Bone.ReferenceCoverage = EReferenceCoverage::Mesh;
			}
		}
		Bone.Frame.ZeroLocal = Bone.Frame.ReferenceLocal;
		if (Definition && !ParseFrame(*Definition, Bone.Frame, Issue)) return false;
		if (MeshZero && Bone.MeshIndex == INDEX_NONE)
		{
			const bool Fixed = Bone.Frame.Rotation == EJointRotation::Fixed && !Bone.Frame.SlideAxes && !Bone.Frame.ScaleAxes
				&& Definition && !Definition->HasField(TEXT("derived"));
			Bone.ReferenceCoverage = Fixed ? EReferenceCoverage::FixedSkeletonFallback : EReferenceCoverage::MissingMeshBone;
			Bone.Frame.bHasReference = Fixed;
		}
	}
	if (Fields.HasField(TEXT("physics")) && Result.Bones.Num() == Names.Num() &&
		!Dynamics::CompileDefinition(Fields, Mesh, Result, Issue)) return false;
	Out = MoveTemp(Result);
	return true;
}

bool FCompiledSkeletonDefinition::BuildComponentPose(TConstArrayView<FTransform> Local, TArray<FTransform>& Component, FString& Error) const
{
	if (Local.Num() != Bones.Num())
	{
		Error = TEXT("A local transform is required for every compiled bone in parent order.");
		return false;
	}
	Component.SetNumUninitialized(Bones.Num());
	for (int32 I = 0; I < Bones.Num(); ++I)
	{
		if (Local[I].ContainsNaN() || !Local[I].IsRotationNormalized())
		{
			Error = FString::Printf(TEXT("Bone %s has an invalid local transform."), *Bones[I].Frame.Name.ToString());
			return false;
		}
		const int32 Parent = Bones[I].Parent;
		Component[I] = Parent == INDEX_NONE ? Local[I] : Local[I] * Component[Parent];
	}
	return true;
}
}
