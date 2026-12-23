#include "Domains/Animation/BoneAuthoring/Preview/UeAgentRelationReuse.h"
#include "Domains/Animation/BoneAuthoring/Trajectory/UeAgentRelationPath.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"
#include "Domains/Animation/BoneAuthoring/Preview/UeAgentBoneNativePreview.h"
#include "Domains/Animation/BoneAuthoring/Models/UeAgentBoneFollowProfile.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Misc/ScopeLock.h"

namespace UE::UAI::BoneAuthoring::Relations
{
namespace
{
// One published solution only. No UObject, draft or transaction pointer
// escapes the worker. A stale/missing dependency is a cold solve, never a
// partially trusted animation. Reuse does not depend on a file name or hash.
struct FStored
{
	TSharedPtr<FJsonObject> Draft,Definition;
	TSharedPtr<const Collision::FMeshLOD> Mesh;
	TArray<Input::FRational> Clock;
	Input::FRational Hold,Release;
	FString Producer;
	FGuid Binding,Model;
	TArray<FTransform> World,Ref;
	TArray<FName> Names;
	TArray<int> Indices;
	TArray<FRuleScalar> Fixed;
	TArray<FVariable> Variables;
	TArray<FRelationPath::FRail> Rails;
	TArray<FPose> Curve;
	TArray<uint16> Ownership;
	TArray<int> Option;
};
FCriticalSection Mutex;
TSharedPtr<const FStored> Last;

bool Matches(const Collision::FMeshLOD& A,const Collision::FMeshLOD& B)
{
	if (&A==&B) return true;
	if (A.Asset!=B.Asset || A.Lod!=B.Lod || A.RenderVersion!=B.RenderVersion ||
		A.Topology!=B.Topology || A.Names!=B.Names || A.Parents!=B.Parents ||
		A.Outward!=B.Outward || A.Reference!=B.Reference || A.Origins!=B.Origins ||
		A.InverseBind.Num()!=B.InverseBind.Num() || A.Skin.Num()!=B.Skin.Num() ||
		A.Faces.Num()!=B.Faces.Num()) return false;
	for (int j=0;j<A.InverseBind.Num();++j) if (!A.InverseBind[j].Equals(B.InverseBind[j],0.f)) return false;
	for (int j=0;j<A.Faces.Num();++j)
	{
		const auto& X=A.Faces[j];const auto& Y=B.Faces[j];
		if (X.Vertices!=Y.Vertices || X.Bone!=Y.Bone || X.RenderTriangle!=Y.RenderTriangle || X.Section!=Y.Section) return false;
	}
	for (int j=0;j<A.Skin.Num();++j)
	{
		const auto& X=A.Skin[j];const auto& Y=B.Skin[j];
		if (X.Sum!=Y.Sum || X.Influences.Num()!=Y.Influences.Num()) return false;
		for (int k=0;k<X.Influences.Num();++k)
			if (X.Influences[k].Bone!=Y.Influences[k].Bone || X.Influences[k].Weight!=Y.Influences[k].Weight) return false;
	}
	return true;
}

TSharedPtr<FJsonObject> CopyFields(const FJsonObject& In)
{
	auto Out=MakeShared<FJsonObject>();
	for (const auto& Field:In.Values) Out->SetField(Field.Key,FJsonValue::Duplicate(Field.Value));
	return Out;
}
TSharedPtr<FStored> Snapshot(const FPoseProblem& J,const Input::FInputSnapshot& S)
{
	const auto& A=J.Actor;
	if (A.Preview || A.Unversioned || A.Periodic || A.Loop || !A.Mesh || !A.Source || !A.Definition ||
		A.Relations.Num()!=1 || !A.Signals.IsEmpty() || !A.Groups.IsEmpty() || !A.Retained.IsEmpty() ||
		(A.Follow && !A.Follow->Spans.IsEmpty()) || A.Times.Num()<5) return {};
	const auto* B=S.Bindings.Find(A.Clip->Alias);
	if (!B || !B->bReferenceBase) return {};
	// Only a position target in a known component frame has no incoming
	// orientation branch to recover. Other references need a larger boundary.
	for (const auto* T:A.Tracks)
		if (T->Reference.Kind!=Input::EReferenceKind::Component || T->Goal.Channel!=Solve::EGoalChannel::Position) return {};
	const auto& R=A.Relations[0];
	if (R.Hold.Begin>=R.Hold.End || R.Hold.End>=R.Range.End || R.Range.Begin>=R.Hold.Begin) return {};
	const int64 Bytes=int64(J.Tree.Bones.Num())*int64(A.Times.Num()+32)*sizeof(FJointCoordinates);
	if (Bytes>32*1024*1024 || A.Mesh->Skin.Num()>250000 || A.Mesh->Faces.Num()>500000) return {};
	auto Rec=MakeShared<FStored>();
	Rec->Producer=A.Producer;Rec->Binding=B->Id;
	Rec->Mesh=A.Mesh;
	Rec->Draft=CopyFields(*A.Source);
	Rec->Definition=CopyFields(*A.Definition);
	const TSharedPtr<FJsonObject>* Rows=nullptr;
	if (!Rec->Draft->TryGetObjectField(TEXT("relations"),Rows) || (*Rows)->Values.Num()!=1) return {};
	const TSharedPtr<FJsonObject>* Field=nullptr;
	if (!(*Rows)->TryGetObjectField(R.Key.Last(),Field)) return {};
	(*Field)->RemoveField(TEXT("hold"));
	Rec->Hold=R.Hold.Begin;Rec->Release=R.Hold.End;
	Rec->Clock.Append(A.Times.GetData(),A.Times.Num());
	for (const auto At:A.Times)
	{
		const auto* T=S.Times.Find(At);
		const auto* P=T?T->Poses.Find(A.Clip->Alias):nullptr;
		if (!P) return {};
		Rec->World.Add(P->ComponentWorld);
	}
	Rec->Ref=J.Ref;
	for (const auto& Node:J.Tree.Bones)
	{
		Rec->Names.Add(Node.Frame.Name);
		Rec->Indices.Append({Node.Parent,Node.MeshIndex});
	}
	for (const auto& F:A.NativeTranslations) Rec->Fixed.Add(F.Field);
	Rec->Variables=J.Variables;
	return Rec;
}
bool Same(const FStored& A,const FStored& B)
{
	if (A.Producer!=B.Producer || A.Binding!=B.Binding || !(A.Hold==B.Hold) || A.Release==B.Release ||
		A.Clock!=B.Clock || A.Names!=B.Names || A.Indices!=B.Indices || A.Fixed!=B.Fixed ||
		A.Variables.Num()!=B.Variables.Num() || A.World.Num()!=B.World.Num() || A.Ref.Num()!=B.Ref.Num() ||
		!FJsonValue::CompareEqual(FJsonValueObject(A.Draft),FJsonValueObject(B.Draft)) ||
		!FJsonValue::CompareEqual(FJsonValueObject(A.Definition),FJsonValueObject(B.Definition))) return false;
	for (int i=0;i<A.Ref.Num();++i) if (!A.Ref[i].Equals(B.Ref[i],0.)) return false;
	for (int i=0;i<A.World.Num();++i) if (!A.World[i].Equals(B.World[i],0.)) return false;
	for (int i=0;i<A.Variables.Num();++i)
	{
		const auto& U=A.Variables[i];const auto& V=B.Variables[i];
		if (!(U.Key==V.Key) || U.Axis!=V.Axis || U.Radius!=V.Radius || U.Comfort!=V.Comfort) return false;
	}
	return Matches(*A.Mesh,*B.Mesh);
}
}

void ResumeRelease(FRelationPath& Path,const Input::FInputSnapshot& Snap)
{
	TSharedPtr<const FStored> Prior;
	{FScopeLock Lock(&Mutex);Prior=Last;}
	if (!Prior) return;
	auto& Job=Path.Job;
	auto Now=Snapshot(Job,Snap);
	if (!Now || !Same(*Now,*Prior)) return;
	const auto End=FMath::Min(Prior->Release,Now->Release);
	int At=INDEX_NONE;
	for (int i=0;i<Now->Clock.Num();++i) if (Now->Clock[i]<=End) At=i;
	// Two prescribed geometric neighbours decouple both sides of the
	// acceleration rows. No speculative suffix can update the stored copy.
	if (At<2 || Now->Clock[At-1]<Now->Hold || !Prior->Curve.IsValidIndex(At)) return;
	Path.PreserveThrough=At;
	Path.PreviousModel=Prior->Model;
	Path.Curve.Append(Prior->Curve.GetData(),At+1);
	Path.Rails=Prior->Rails;
	Job.Q=Path.Rails[0].Knots[0].X;
	Job.Option=Prior->Option;
	Job.Ownership=Prior->Ownership;
}

TFunction<void(FGuid)> OnPublished(const FRelationPath& Path,const Input::FInputSnapshot& Snap)
{
	const auto& J=Path.Job;
	if (Path.Rails.Num()!=1 || Path.Curve.Num()!=J.Actor.Times.Num() || J.PathReview.Num()!=1) return {};
	const auto& R=J.PathReview[0];
	if (R.TravelError()>0. || R.Surface.Open || R.Support.Open || R.Surface.Hits || R.Support.Hits) return {};
	auto New=Snapshot(J,Snap);
	if (!New) return {};
	New->Rails=Path.Rails;New->Curve=Path.Curve;New->Ownership=J.Ownership;New->Option=J.Option;
	return [New=MoveTemp(New)](FGuid Model){FScopeLock Lock(&Mutex);New->Model=Model;Last=New;};
}
}
