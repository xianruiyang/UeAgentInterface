#include "Domains/Animation/BoneAuthoring/Definition/UeAgentRelationBundle.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentCompiledSkeletonDefinition.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalDefinition.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"

namespace UE::UAI::BoneAuthoring::Relations
{
namespace
{
double Median(TArray<double> Values)
{
	if (Values.IsEmpty()) return 0.;
	Values.Sort();
	return .5 * (Values[Values.Num()/2] + Values[(Values.Num()-1)/2]);
}

// Intersect a plane with the reference triangles. This avoids projecting the length of
// an oblique link onto its width. A missing cut is not evidence for zero thickness.
bool Section(const Collision::FMeshLOD& Mesh,const FMaterialPart& Part,FVector Origin,FVector Axis,
	FVector Transverse,double& Radius,double& Depth)
{
	const FVector X=(Transverse-Axis*FVector::DotProduct(Axis,Transverse)).GetSafeNormal();
	const FVector Y=FVector::CrossProduct(Axis,X);
	FBox2D Bounds(ForceInit);
	for (const int32 Index : Part.Faces)
	{
		const auto V=Mesh.Faces[Index].Vertices;
		for (int j=0;j<3;++j)
		{
			const FVector A=FVector(Mesh.Reference[V[j]])-Origin,B=FVector(Mesh.Reference[V[(j+1)%3]])-Origin;
			const double U=A|Axis, W=B|Axis;
			if ((U<0.)==(W<0.)) continue;
			const FVector P=A+(B-A)*(U/(U-W));
			Bounds+=FVector2D(P|X,P|Y);
		}
	}
	if (!Bounds.bIsValid) return false;
	const FVector2D E=Bounds.GetExtent();
	Radius=E.X;Depth=E.Y;
	return Radius>0. && Depth>0.;
}
}

bool FBundle::Build(const FCompiledSkeletonDefinition& D,const Dynamics::FMemberSet& Set,
	TConstArrayView<FTransform> C,const Collision::FMeshLOD& Mesh)
{
	*this=FBundle{};
	if (C.Num()!=D.Bones.Num() || Set.Members.IsEmpty()) return false;
	auto Parent=[&](int B){return D.Bones[B].Parent;};
	auto Ancestor=[&](int A,int B){while (B!=INDEX_NONE && B!=A) B=Parent(B);return A==B;};
	auto P=[&](int B){return C[B].GetLocation();};
	auto Vertex=[&](int V){return FVector(Mesh.Reference[V]);};
	Root=Set.Members[0].Bone;
	TMap<int,FString> Ids;
	TMap<int,int> MeshToBone;
	for (const auto& M:Set.Members)
	{
		while (Root!=INDEX_NONE && !Ancestor(Root,M.Bone)) Root=Parent(Root);
		if (Root==INDEX_NONE) return false;
		if (!Ids.Contains(M.Bone)) Ids.Add(M.Bone,M.Id);
		if (D.Bones[M.Bone].MeshIndex!=INDEX_NONE) MeshToBone.Add(D.Bones[M.Bone].MeshIndex,M.Bone);
	}
	TMap<int,TSet<int>> Unique;
	for (int i=0;i<Mesh.Faces.Num();++i)
	{
		const auto& F=Mesh.Faces[i];
		const int* Bone=MeshToBone.Find(F.Bone);
		if (!Bone) continue;
		auto& Part=Parts.FindOrAdd(*Bone);
		Part.Faces.Add(i);
		const FIntVector V=F.Vertices;
		Part.Area+=.5*((Vertex(V.Y)-Vertex(V.X))^(Vertex(V.Z)-Vertex(V.X))).Size();
		auto& Included=Unique.FindOrAdd(*Bone);
		for (int j=0;j<3;++j) if (!Included.Contains(V[j])) {Included.Add(V[j]);Part.Vertices.Add(V[j]);}
	}
	// A leaf needs a surface. Zero-weight helper bones never create phantom contact branches.
	TSet<int> NonLeaves;
	for (const auto& Part:Parts)
		for (int B=Parent(Part.Key);B!=INDEX_NONE;B=Parent(B)) NonLeaves.Add(B);
	TArray<double> Distances;
	for (const auto& M:Set.Members)
	{
		const auto* Part=Parts.Find(M.Bone);
		if (!Part || NonLeaves.Contains(M.Bone) || M.Bone==Root || Ids[M.Bone]!=M.Id) continue;
		FStrand S;
		for (int B=M.Bone;B!=Root;B=Parent(B)) S.Bones.Insert(B,0);
		// The first independently steerable joint preceding the distal hinge run can open a gap.
		S.Base=S.Bones.Num()-1;
		while (S.Base>0 && D.Bones[S.Bones[S.Base]].Frame.Rotation==EJointRotation::Hinge) --S.Base;
		for (int i=0;i<S.Base;++i)
			if (D.Bones[S.Bones[i]].Frame.Rotation==EJointRotation::Ball) {S.Base=i;break;}
		S.Id=Ids.FindRef(S.Bones[S.Base]);
		if (S.Id.IsEmpty()) S.Id=M.Id;
		const FVector Aim=(P(M.Bone)-P(Parent(M.Bone))).GetSafeNormal();
		double Furthest=-DBL_MAX;
		for (int V:Part->Vertices)
		{
			const double Dp=(Vertex(V)-P(M.Bone))|Aim;
			if (Dp>Furthest) {Furthest=Dp;S.TipVertex=V;S.Tip=Vertex(V);}
		}
		if (S.TipVertex==INDEX_NONE) continue;
		S.Reach=(S.Tip-P(M.Bone)).Size();
		for (int i=S.Base+1;i<S.Bones.Num();++i)
			S.Reach+=(P(S.Bones[i])-P(S.Bones[i-1])).Size();
		Distances.Add((P(S.Bones[S.Base])-P(Root)).Size());
		Strands.Add(MoveTemp(S));
	}
	if (Strands.IsEmpty()) return !Parts.IsEmpty();
	Length=Median(Distances);
	const FVector O=P(Root);
	FVector Center=FVector::ZeroVector;
	int Count=0;
	for (auto& S:Strands)
	{
		const FVector R=P(S.Bones[S.Base])-O;
		S.Offset=R.Size()<.62*Length;
		if (!S.Offset) {Center+=R;++Count;}
	}
	if (!Count) return true;
	Center/=Count;
	Forward=Center.GetSafeNormal();
	// Dominant projected covariance direction, seeded by the widest baseline.
	double Width=0.;
	for (const auto& A:Strands) if (!A.Offset)
		for (const auto& B:Strands) if (!B.Offset)
		{
			FVector V=P(A.Bones[A.Base])-P(B.Bones[B.Base]);
			V-=Forward*(Forward|V);
			if (V.SizeSquared()>Width) {Width=V.SizeSquared();Across=V.GetSafeNormal();}
		}
	if (Across.IsNearlyZero() || Forward.IsNearlyZero()) return true;
	for (int k=0;k<5;++k)
	{
		FVector U=FVector::ZeroVector;
		for (const auto& S:Strands) if (!S.Offset)
		{
			const FVector R=P(S.Bones[S.Base])-O-Center;
			U+=R*(R|Across);
		}
		Across=(U-Forward*(U|Forward)).GetSafeNormal();
	}
	Inward=(Forward^Across).GetSafeNormal();
	double Curve=0.,Along=0.,Normal=0.,Lo=DBL_MAX,Hi=-DBL_MAX;
	for (auto& S:Strands)
	{
		const int Base=S.Bones[S.Base];
		const FVector A=P(Base),B=S.Bones.IsValidIndex(S.Base+1)?P(S.Bones[S.Base+1]):S.Tip;
		S.Station=(A-O)|Across;
		if (const auto* Part=Parts.Find(Base))
			Section(Mesh,*Part,A+.47*(B-A),(B-A).GetSafeNormal(),Across,S.HalfWidth,S.HalfDepth);
		if (S.Offset) continue;
		Lo=FMath::Min(Lo,S.Station);Hi=FMath::Max(Hi,S.Station);
		Curve+=(S.Tip-A)|Inward;
		Along+=FMath::Square(S.Station);
		Normal+=FMath::Square((A-O)|Inward);
	}
	if (Curve<0.) Inward=-Inward;
	Span=Hi-Lo;
	Ordered=Count>=2 && Along>2.*Normal && Span>UE_SMALL_NUMBER;
	Strands.StableSort([](const FStrand& A,const FStrand& B){return A.Station<B.Station;});
	return true;
}
}
