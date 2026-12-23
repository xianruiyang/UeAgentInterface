#include "Domains/Animation/BoneAuthoring/Collision/UeAgentContactSurface.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionScene.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Components/StaticMeshComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/SplineMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "GameFramework/Actor.h"
#include "StaticMeshResources.h"

namespace UE::UAI::BoneAuthoring::Collision
{
// A surface belongs to one captured component, not to a particular
// sample, actor class or skeleton. The tree is built once in rest space.
// Scale its boxes as well as its triangles so nonuniform or negative
// component scale does not change which point is nearest.
struct FRigidField final : Solve::Hard::IMaterialSurface
{
	TSharedPtr<const FMeshLOD> Mesh;
	TArray<int32> Order;
	TArray<double> Sign;
	AnimationSurface::FFaceRefit Tree;
	// A closed, outward, single-cover radial surface admits a useful
	// conservative signed-distance bound. Use the same welded topology
	// test as mesh review. Non-star solids and open components keep the
	// ordinary oriented-triangle path.
	bool Solid=false;
	bool ClosedShell() const
	{
		const auto& M=*Mesh;
		const FVector Origin=Tree.Nodes[1].GetCenter();
		double Area=0.;
		auto Faces=M.Faces;
		for (int I=0; I<Faces.Num(); ++I)
		{
			if (!(I&2047) && Input::FNativePhase::Cancelled()) return false;
			auto& V=Faces[I].Vertices;
			if (Sign[I]<0.) Swap(V.Y,V.Z);
			const auto A=FVector(M.Reference[V.X])-Origin;
			const auto B=FVector(M.Reference[V.Y])-Origin;
			const auto C=FVector(M.Reference[V.Z])-Origin;
			const double Triple=A.Dot((B-A).Cross(C-A));
			if (!(Triple>0.)) return false;
			const double X=A.Size(),Y=B.Size(),Z=C.Size();
			Area+=2.*FMath::Atan2(Triple,X*Y*Z+A.Dot(B)*Z+B.Dot(C)*X+C.Dot(A)*Y);
		}
		if (FMath::Abs(Area-4.*UE_DOUBLE_PI)>1.e-6) return false;
		TArray<int32> Topology;
		TMap<FVector3f,int32> Weld;
		Topology.Reserve(M.Reference.Num());
		for (int I=0; I<M.Reference.Num(); ++I) Topology.Add(Weld.FindOrAdd(M.Reference[I],I));
		const AnimationSurface::FSurface Shape(MoveTemp(Faces),M.Reference,{},MoveTemp(Topology));
		return Shape.ShellCount==1 && Shape.ClosedCount==1;
	}
	bool Prepare(TSharedPtr<const FMeshLOD> Source, const FStaticMeshVertexBuffer& Buffer)
	{
		Mesh=MoveTemp(Source);
		const auto& M=*Mesh;
		if (M.Faces.IsEmpty() || Buffer.GetNumVertices()!=uint32(M.Reference.Num())) return false;
		Order=AnimationSurface::SpatialFaceOrder(M.Faces,M.Reference);
		if (!Tree.Prepare(M.Faces,M.Reference,0.,[] { return Input::FNativePhase::Cancelled(); },Order)) return false;
		Sign.Reserve(M.Faces.Num());
		for (const auto& Face : M.Faces)
		{
			const auto V=Face.Vertices;
			const FVector Smooth=FVector(Buffer.VertexTangentZ(V.X))+FVector(Buffer.VertexTangentZ(V.Y))+FVector(Buffer.VertexTangentZ(V.Z));
			Sign.Add(M.Orientation(V,Smooth)<0 ? -1. : 1.);
		}
		if (!Tree.Nodes.IsEmpty()) Solid=ClosedShell();
		UE_LOG(LogTemp,Display,TEXT("Interaction field triangles=%d solid_bounds=%d"),M.Faces.Num(),Solid);
		return !Tree.Nodes.IsEmpty();
	}
	using FHit = Solve::Hard::FSurfaceHit;
	struct FTriangle
	{
		FVector A,B,C,N;
		int32 Face;
		void Test(FVector P,double& Best,FHit& Hit) const
		{
			const FVector D=P-FMath::ClosestPointOnTriangleToPoint(P,A,B,C);
			const double D2=D.SizeSquared();
			if (D2>Best || (D2==Best && Face>=Hit.Face)) return;
			Best=D2;
			Hit.Face=Face;
			const double Distance=FMath::Sqrt(D2);
			Hit.SignedCm=N.Dot(D)<0. ? -Distance : Distance;
			// At an edge differentiate the closest feature; on the
			// surface itself the oriented face supplies the normal.
			Hit.Normal=Distance>UE_DOUBLE_SMALL_NUMBER ? D/Hit.SignedCm : N/FMath::Sqrt(N.SizeSquared());
		}
	};
	FTriangle Triangle(int32 Id,FVector Scale,double Handedness) const
	{
		const auto& Face=Mesh->Faces[Id];
		const auto V=Face.Vertices;
		const FVector A=Scale*FVector(Mesh->Reference[V.X]);
		const FVector B=Scale*FVector(Mesh->Reference[V.Y]);
		const FVector C=Scale*FVector(Mesh->Reference[V.Z]);
		return {A,B,C,(B-A).Cross(C-A)*(Sign[Id]*Handedness),Face.RenderTriangle};
	}
	double Bounds(int32 I,FVector P,FVector Scale) const
	{
		const FBox& Box=Tree.Nodes[I];
		const FVector A=Box.Min*Scale,B=Box.Max*Scale;
		return (P-P.ComponentMax(A.ComponentMin(B)).ComponentMin(A.ComponentMax(B))).SizeSquared();
	}
	FHit Nearest(FVector P, FVector Scale) const override
	{
		FHit Hit;
		double Best=TNumericLimits<double>::Max();
		const double Handedness=Scale.X*Scale.Y*Scale.Z<0. ? -1. : 1.;
		const int32 Base=Tree.Nodes.Num()/2;
		constexpr int32 Leaf=AnimationSurface::FFaceRefit::LeafSize;
		auto Visit=[&](auto&& Next,int32 I)->void {
			if (I<Base)
			{
				const double A=Bounds(2*I,P,Scale),B=Bounds(2*I+1,P,Scale);
				const int32 Near=2*I+int32(B<A);
				if (FMath::Min(A,B)<=Best) Next(Next,Near);
				if (FMath::Max(A,B)<=Best) Next(Next,Near^1);
				return;
			}
			const int32 First=(I-Base)*Leaf;
			for (int32 J=First; J<FMath::Min(First+Leaf,Order.Num()); ++J)
			{
				const FTriangle T=Triangle(Order[J],Scale,Handedness);
				if (T.N.SizeSquared()>UE_DOUBLE_SMALL_NUMBER*UE_DOUBLE_SMALL_NUMBER) T.Test(P,Best,Hit);
			}
		};
		Visit(Visit,1);
		return Hit;
	}
	// For every unit n, signed_distance(x) >= dot(n,x)-support(n).
	// Outside this is separation from a supporting plane. Inside, the
	// ball about x up to the nearest surface lies within that plane.
	// Test the extreme source first, then tighten the plane at that
	// sample. Only prune strict inequalities. No contact budget or
	// simplification of the render triangles is involved.
	double MaxProjection(FVector Axis) const
	{
		const int Base=Tree.Nodes.Num()/2;
		constexpr int Leaf=AnimationSurface::FFaceRefit::LeafSize;
		double Best=-TNumericLimits<double>::Max();
		auto Upper=[&](int I) {
			const FBox& Box=Tree.Nodes[I];
			return Axis.X*(Axis.X<0. ? Box.Min.X : Box.Max.X)+Axis.Y*(Axis.Y<0. ? Box.Min.Y : Box.Max.Y)
				+Axis.Z*(Axis.Z<0. ? Box.Min.Z : Box.Max.Z);
		};
		auto Visit=[&](auto&& Self,int I)->void {
			if (I<Base)
			{
				const double A=Upper(2*I), B=Upper(2*I+1);
				const int Near=2*I+int(B>A);
				if (FMath::Max(A,B)>Best) Self(Self,Near);
				if (FMath::Min(A,B)>Best) Self(Self,Near^1);
				return;
			}
			const int Last=FMath::Min((I-Base+1)*Leaf,Order.Num());
			for (int J=(I-Base)*Leaf; J<Last; ++J)
			{
				const auto V=Mesh->Faces[Order[J]].Vertices;
				for (int K=0; K<3; ++K)
					Best=FMath::Max(Best,Axis.Dot(FVector(Mesh->Reference[V[K]])));
			}
		};
		Visit(Visit,1);
		return Best;
	}
	int32 SolidMinimum(TConstArrayView<FVector> P,FVector Scale,FVector Axis,double Pad) const
	{
		int Seed=0;
		double Min=P[0].Dot(Axis);
		for (int I=1; I<P.Num(); ++I)
		{
			const double D=P[I].Dot(Axis);
			if (D<Min) { Seed=I; Min=D; }
		}
		auto Best=Nearest(P[Seed],Scale);
		if (Best.Face==INDEX_NONE) return IMaterialSurface::MinimumSigned(P,Scale);
		int Winner=Seed;
		const double H=MaxProjection(Axis*Scale)+Pad;
		if (Min-H>Best.SignedCm) return Seed;
		FVector Cut=Best.Normal;
		double Limit=MaxProjection(Cut*Scale)+Pad;
		for (int I=0; I<P.Num(); ++I)
		{
			if (I==Seed || P[I].Dot(Cut)-Limit>Best.SignedCm || P[I].Dot(Axis)-H>Best.SignedCm) continue;
			const auto U=Nearest(P[I],Scale);
			if (U.Face==INDEX_NONE || U.SignedCm>Best.SignedCm || (U.SignedCm==Best.SignedCm && I>Winner)) continue;
			Best=U;
			Winner=I;
			if (Cut.Dot(U.Normal)<.99999)
			{
				Cut=U.Normal;
				Limit=MaxProjection(Cut*Scale)+Pad;
			}
		}
		return Winner;
	}
	int32 MinimumSigned(TConstArrayView<FVector> Points,FVector Scale) const override
	{
		// A is the closest point to the cluster centre c. For any
		// x=c+u, |u|<=r, A gives an upper bound on dist(x,mesh).
		// For any triangle, choose q on it and v=c-q. Let h be the
		// greatest v.(y-q) on the triangle. Expansion of |x-y|^2
		// and dropping |u-(y-q)|^2 gives a lower bound
		//     |v|^2 - 2h + 2v.u.
		// Compare it to |x-A|^2 first for the whole ball, then at
		// individual points. This stays conservative at edges, on
		// concave objects and under nonuniform scaling.
		if (Points.Num()<8) return IMaterialSurface::MinimumSigned(Points,Scale);
		FVector Centre=FVector::ZeroVector;
		for (const FVector P : Points) Centre+=P;
		Centre/=double(Points.Num());
		double R2=0.;
		for (const FVector P : Points) R2=FMath::Max(R2,(P-Centre).SizeSquared());
		const auto Anchor=Nearest(Centre,Scale);
		if (Anchor.Face==INDEX_NONE) return IMaterialSurface::MinimumSigned(Points,Scale);
		const FVector ToCentre=Anchor.Normal*Anchor.SignedCm;
		const double R=FMath::Sqrt(R2);
		const double Bound=FMath::Abs(Anchor.SignedCm)+2.*R;
		const double Padding=UE_DOUBLE_SMALL_NUMBER*(1.+Centre.GetAbsMax()+Bound);
		if (Solid && Scale.GetAbsMin()>UE_DOUBLE_SMALL_NUMBER)
			return SolidMinimum(Points,Scale,Anchor.Normal,Padding);
		const double Limit=FMath::Square(Bound+Padding);
		const double Error2=Padding*(2.*Bound+Padding);
		const int32 Base=Tree.Nodes.Num()/2;
		constexpr int32 Leaf=AnimationSurface::FFaceRefit::LeafSize;
		const double Handedness=Scale.X*Scale.Y*Scale.Z<0. ? -1. : 1.;
		// Use the original tree for a wide footprint. The threshold
		// chooses an algorithm; it never truncates the candidate set.
		struct FBoundedFace
		{
			FTriangle Triangle;
			FVector TwiceV;
			double Lower;
		};
		constexpr int32 Budget=48;
		TArray<FBoundedFace,TInlineAllocator<Budget>> Faces;
		auto Collect=[&](auto&& Next,int32 I)->bool {
			if (Bounds(I,Centre,Scale)>Limit) return true;
			if (I<Base) return Next(Next,2*I) && Next(Next,2*I+1);
			const int32 First=(I-Base)*Leaf;
			for (int32 J=First; J<FMath::Min(First+Leaf,Order.Num()); ++J)
			{
				const FTriangle T=Triangle(Order[J],Scale,Handedness);
				if (T.N.SizeSquared()<=UE_DOUBLE_SMALL_NUMBER*UE_DOUBLE_SMALL_NUMBER) continue;
				const FVector Q=FMath::ClosestPointOnTriangleToPoint(Centre,T.A,T.B,T.C);
				const FVector V=Centre-Q;
				const double H=FMath::Max3(V.Dot(T.A-Q),V.Dot(T.B-Q),V.Dot(T.C-Q));
				const double Lower=V.SizeSquared()-2.*H-Error2;
				const double Extra=Lower-ToCentre.SizeSquared()-R2;
				if (T.Face!=Anchor.Face && Extra>0. && Extra*Extra>4.*R2*(V-ToCentre).SizeSquared()) continue;
				if (Faces.Num()>=Budget) return false;
				const FBoundedFace Item{T,2.*V,Lower};
				if (T.Face==Anchor.Face) Faces.Insert(Item,0);
				else Faces.Add(Item);
			}
			return true;
		};
		if (!Collect(Collect,1) || Faces.IsEmpty() || Faces[0].Triangle.Face!=Anchor.Face)
			return IMaterialSurface::MinimumSigned(Points,Scale);
		// A cheap signed bound for all points in the batch. For every
		// remaining face with outward unit normal n, its plane value at
		// c+u is at least min(n.(c-A)) + axis.u - r*max(|n-axis|).
		// A strictly positive value rules out the inward sign, even on
		// an open or concave part. Only then may a separating plane
		// along axis also bound signed (rather than unsigned) distance.
		const FVector Axis=Anchor.Normal;
		double Plane=TNumericLimits<double>::Max(),Support=Plane,Spread2=0.;
		for (const auto& Face : Faces)
		{
			const auto& T=Face.Triangle;
			const FVector N=T.N/FMath::Sqrt(T.N.SizeSquared());
			const FVector A=Centre-T.A,B=Centre-T.B,C=Centre-T.C;
			Spread2=FMath::Max(Spread2,(N-Axis).SizeSquared());
			Plane=FMath::Min(Plane,FMath::Min3(A.Dot(N),B.Dot(N),C.Dot(N)));
			Support=FMath::Min(Support,FMath::Min3(A.Dot(Axis),B.Dot(Axis),C.Dot(Axis)));
		}
		Plane-=R*FMath::Sqrt(Spread2)+Padding;
		Support-=Padding;
		// Start at the extreme sample. This is a search hint, not a
		// surrogate point. Tie-breaking still uses the input order.
		const auto Project=[&](int32 K) { return Axis.Dot(Points[K]-Centre); };
		int32 Seed=0;
		double Lowest=Project(0);
		for (int32 K=1; K<Points.Num(); ++K)
		{
			const double V=Project(K);
			if (V<Lowest) { Lowest=V; Seed=K; }
		}
		double Minimum=TNumericLimits<double>::Max();
		int32 Winner=0;
		for (int32 J=0; J<Points.Num(); ++J)
		{
			const int32 K=J==0 ? Seed : J==Seed ? 0 : J;
			const FVector U=Points[K]-Centre;
			const double Along=Axis.Dot(U);
			if (Plane+Along>0. && FMath::Max(Plane,Support)+Along>Minimum) continue;
			FHit Hit;
			double Best=TNumericLimits<double>::Max();
			Faces[0].Triangle.Test(Points[K],Best,Hit);
			if (Minimum<0. && Best<FMath::Square(Minimum)-Error2) continue;
			for (int32 I=1; I<Faces.Num(); ++I)
			{
				const auto& Face=Faces[I];
				if (Face.Lower+Face.TwiceV.Dot(U)<=Best)
					Face.Triangle.Test(Points[K],Best,Hit);
			}
			if (Hit.Face!=INDEX_NONE && (Hit.SignedCm<Minimum || (Hit.SignedCm==Minimum && K<Winner)))
			{
				Minimum=Hit.SignedCm;
				Winner=K;
			}
		}
		return Winner;
	}
};

using Solve::Hard::FContact;
using Solve::Hard::FMaterialTerm;
namespace
{
struct FPick
{
	int32 Face = INDEX_NONE;
	FVector Point = FVector::ZeroVector, Weights = FVector::ZeroVector;
	double Distance2 = TNumericLimits<double>::Max();
	double Fraction=-1.;
	bool Secondary=false;
};

// Skin weights vary affinely inside each render triangle. A non-zero
// influence at a corner does not give a joint ownership of the far side.
// Clip in barycentric space, so a shared edge is usable from either side
// without modifying a single vertex, weight or local kinematic frame.
struct FFaceWeights
{
	struct FChannel { int32 Joint; FVector At; };
	TArray<FChannel,TInlineAllocator<12>> Channels;
	FVector Selected=FVector::ZeroVector;
	FFaceWeights(const FMeshLOD& Mesh, FIntVector V, int32 Joint)
	{
		for (int K=0; K<3; ++K)
		{
			const auto& Skin=Mesh.Skin[V[K]];
			if (!Skin.Sum) continue;
			for (const auto& W : Skin.Influences)
			{
				const double Influence=double(W.Weight)/Skin.Sum;
				if (W.Bone==Joint) { Selected[K]+=Influence; continue; }
				auto* Other=Channels.FindByPredicate([&](const auto& C){return C.Joint==W.Bone;});
				if (!Other) Other=&Channels.Add_GetRef(FChannel{W.Bone,FVector::ZeroVector});
				Other->At[K]+=Influence;
			}
		}
	}
	bool Owner(FVector W) const
	{
		const double Own=Selected.Dot(W);
		for (const auto& C : Channels) if (C.At.Dot(W)>Own+1.e-12) return false;
		return Own>0.;
	}
	using FPolygon=TArray<FVector,TInlineAllocator<12>>;
	bool Clip(FPolygon& Poly) const
	{
		FPolygon Next;
		Poly.Add(FVector::XAxisVector);
		Poly.Add(FVector::YAxisVector);
		Poly.Add(FVector::ZAxisVector);
		for (const auto& C : Channels)
		{
			const FVector N=Selected-C.At;
			if (N.GetMin()>=0.) continue;
			if (N.GetMax()<0.) return false;
			Next.Reset();
			FVector U=Poly.Last();
			double X=N.Dot(U);
			for (const FVector& V : Poly)
			{
				const double Y=N.Dot(V);
				if ((X<0.)!=(Y<0.)) Next.Add(U+(V-U)*(X/(X-Y)));
				if (Y>=0.) Next.Add(V);
				U=V; X=Y;
			}
			if (Next.IsEmpty()) return false;
			Swap(Poly,Next);
		}
		return true;
	}
	bool ClosestBoundary(const FVector& A,const FVector& E,const FVector& F,const FVector& P,FVector& Weights) const
	{
		FPolygon Poly;
		if (!Clip(Poly)) return false;
		double Best=TNumericLimits<double>::Max();
		FVector U=Poly.Last();
		for (const auto& V : Poly)
		{
			const FVector Q=A+U.Y*E+U.Z*F;
			const FVector D=(V.Y-U.Y)*E+(V.Z-U.Z)*F;
			const double L=D.SizeSquared();
			const double T=L>0. ? FMath::Clamp((P-Q).Dot(D)/L,0.,1.) : 0.;
			const double R=(P-(Q+T*D)).SizeSquared();
			if (R<Best) { Best=R; Weights=U+T*(V-U); }
			U=V;
		}
		return Selected.Dot(Weights)>0.;
	}
};

// Search in bind space once per datum. A corrective joint need not own
// any region. In that case keep the nearest supported seam as an
// explicit fallback, rather than silently binding to an unrelated joint.
bool Project(const FMeshLOD& Mesh, const FVector& P, int32 Bone, FPick& Pick)
{
	FPick Fallback;
	for (int32 I=0; I<Mesh.Faces.Num(); ++I)
	{
		if (!(I & 1023) && Input::FNativePhase::Cancelled()) return false;
		const auto V=Mesh.Faces[I].Vertices;
		if (Bone!=INDEX_NONE)
		{
			auto Supports=[&](int32 Id) {
				return Mesh.Skin[Id].Influences.ContainsByPredicate([&](const auto& W) {
					return W.Bone==Bone && W.Weight>0;
				});
			};
			if (!Supports(V.X) && !Supports(V.Y) && !Supports(V.Z)) continue;
		}
		const FVector A(Mesh.Reference[V.X]), B(Mesh.Reference[V.Y]), C(Mesh.Reference[V.Z]);
		const FVector E=B-A,F=C-A,N=E.Cross(F);
		const double Area2=N.SizeSquared();
		if (Area2<=UE_DOUBLE_SMALL_NUMBER*UE_DOUBLE_SMALL_NUMBER) continue;
		const FVector Q=FMath::ClosestPointOnTriangleToPoint(P,A,B,C);
		const double D=(Q-P).SizeSquared();
		if (D>=Pick.Distance2) continue;
		const double W1=FMath::Max(0.,(Q-A).Cross(F).Dot(N)/Area2);
		const double W2=FMath::Max(0.,E.Cross(Q-A).Dot(N)/Area2);
		FVector W=FVector(FMath::Max(0.,1.-W1-W2),W1,W2)/FMath::Max(1.,W1+W2);
		if (Bone==INDEX_NONE)
		{
			Pick={I,Q,W,D};
			continue;
		}
		const FFaceWeights Field(Mesh,V,Bone);
		if (!Field.Owner(W))
		{
			if (Pick.Face==INDEX_NONE)
			{
				// Minimum-distance projected seam with real influence.
				// If it misses the positive field, retain a supported vertex.
				auto Keep=[&](FVector U) {
					const FVector R=A+U.Y*E+U.Z*F;
					const double Dist=(R-P).SizeSquared();
					const double Share=Field.Selected.Dot(U);
					if (Share>0. && Dist<Fallback.Distance2)
						Fallback={I,R,U,Dist,Share,true};
				};
				Keep(W);
				for (int J=0; J<3; ++J) if (Field.Selected[J]>0.) { FVector U=FVector::ZeroVector; U[J]=1.; Keep(U); }
			}
			if (!Field.ClosestBoundary(A,E,F,P,W)) continue;
		}
		const FVector R=A+W.Y*E+W.Z*F;
		const double Dist=(R-P).SizeSquared();
		if (Dist<Pick.Distance2) Pick={I,R,W,Dist,Field.Selected.Dot(W),false};
	}
	if (Pick.Face==INDEX_NONE) Pick=Fallback;
	return Pick.Face!=INDEX_NONE;
}

// Linear skinning commutes with the barycentric sum. Merge by joint on
// each side independently, preserving both translations and lever arms.
// Vertex extrema are sufficient against a plane, but the closest point
// to a curved body can lie in a face interior. Sample long edges and
// their interior in bind space once. Clip each scan line to the support
// ball before splitting, so even a very long face has bounded work.
void SampleFace(const FRegion& Patch, FIntVector V, const FVector& Centre, double Radius,
                TFunctionRef<void(FIntVector,const FVector&,const FVector&)> Add)
{
	auto At=[&](int K) { return Patch.Vertices[V[K]].Reference; };
	const double AB=(At(1)-At(0)).SizeSquared();
	const double BC=(At(2)-At(1)).SizeSquared();
	const double CA=(At(0)-At(2)).SizeSquared();
	if (FMath::Max3(AB,BC,CA)<=.25*Radius*Radius) return;
	if (BC>AB && BC>=CA) V=FIntVector(V.Y,V.Z,V.X);
	else if (CA>AB && CA>BC) V=FIntVector(V.Z,V.X,V.Y);
	const FVector A=At(0), E=At(1)-A, F=At(2)-A;
	const double Width=E.Size();
	if (!(Width>0.)) return;
	const FVector U=E/Width;
	const double Top=F.Dot(U);
	const FVector H=F-U*Top;
	const double Height=H.Size();
	if (!(Height>0.)) return;
	const FVector Up=H/Height, Offset=Centre-A;
	const double X=Offset.Dot(U), Y=Offset.Dot(Up);
	const double R2=Radius*Radius-(Offset-U*X-Up*Y).SizeSquared();
	if (!(R2>0.)) return;
	const double Depth=FMath::Sqrt(R2);
	const double Low=FMath::Max(0.,Y-Depth), High=FMath::Min(Height,Y+Depth);
	if (High<Low) return;
	auto Steps=[&](double L) { return FMath::Clamp(FMath::CeilToInt(5.*(L/Radius)),1,10); };
	const int Rows=Steps(High-Low);
	for (int I=0; I<=Rows; ++I)
	{
		const double W=FMath::Lerp(Low,High,double(I)/Rows);
		const double Half=FMath::Sqrt(FMath::Max(0.,R2-FMath::Square(W-Y)));
		const double C=W/Height;
		const double Start=FMath::Max(Top*C,X-Half);
		const double End=FMath::Min(Top*C+Width*(1.-C),X+Half);
		if (End<Start) continue;
		const int Count=Steps(End-Start);
		for (int J=0; J<=Count; ++J)
		{
			if (End==Start && J) break;
			const double B=FMath::Clamp((FMath::Lerp(Start,End,double(J)/Count)-Top*C)/Width,0.,1.-C);
			const FVector Weights(1.-B-C,B,C);
			if (Weights.GetMax()>=1.-1.e-10) continue;
			Add(V,Weights,A+E*B+F*C);
		}
	}
}

// A material sample is the barycentric sum of skinned vertices, including
// each joint's first moment. Keep the slot union fixed across active sets.
void AddSample(const FMeshLOD& Mesh,const FRegion& Patch,FIntVector V,const FVector& W,
               const FVector& Position,int Joint,TArray<FMaterialTerm>& Terms,Solve::Hard::FSupportRegion& Side)
{
	auto& Candidate=Side.Points.AddDefaulted_GetRef();
	Candidate.BindLocal=FVector(Mesh.InverseBind[Joint].TransformPosition(FVector3f(Position)));
	for (int K=0; K<3; ++K)
	for (const auto& A : Patch.Vertices[V[K]].Anchors)
	{
		const double Mass=W[K]*A.Weight;
		if (!(Mass>0.)) continue;
		int J=Side.First;
		while (J<Terms.Num() && Terms[J].Bone!=A.Bone) ++J;
		if (J==Terms.Num()) Terms.Add({A.Bone,A.Local,0.});
		auto* Term=Candidate.Terms.FindByPredicate([J](const auto& Item){return Item.Slot==J;});
		if (!Term) Term=&Candidate.Terms.Add_GetRef({J,FVector::ZeroVector,0.});
		Term->Local+=A.Local*Mass;
		Term->Weight+=Mass;
	}
	for (auto& Term : Candidate.Terms) Term.Local/=Term.Weight;
}

// Build the incident lists once per requested render LOD. Clipping also
// finds regions in a face interior when the bone owns none of its corners.
struct FRegionIndex
{
	TArray<TArray<int>> Incident;
	struct FBound
	{
		TSharedPtr<const Solve::Hard::FMaterialFootprint> Footprint;
		TArray<FMaterialTerm> Terms;
		double Radius=0.;
	};
	TMap<FIntPoint,FBound> Bound;
	bool Prepare(const FMeshLOD& Mesh)
	{
		Incident.SetNum(Mesh.Names.Num());
		for (int I=0; I<Mesh.Faces.Num(); ++I)
		{
			if (!(I&1023) && Input::FNativePhase::Cancelled()) return false;
			const auto V=Mesh.Faces[I].Vertices;
			for (int K=0; K<3; ++K)
			for (const auto& Influence : Mesh.Skin[V[K]].Influences)
			if (Influence.Weight>0)
			{
				auto& Ids=Incident[Influence.Bone];
				if (Ids.IsEmpty() || Ids.Last()!=I) Ids.Add(I);
			}
		}
		return true;
	}
	const FBound* Region(const FMeshLOD& Mesh,int Joint,int Owner)
	{
		const FIntPoint Key(Joint,Owner);
		if (const auto* Found=Bound.Find(Key)) return Found->Footprint ? Found : nullptr;
		auto& Entry=Bound.Add(Key);
		if (!Mesh.InverseBind.IsValidIndex(Joint) || !Incident.IsValidIndex(Owner)) return nullptr;
		const auto Patch=Mesh.Select({},Incident[Owner]);
		if (!Patch) return nullptr;
		const auto Foot=MakeShared<Solve::Hard::FMaterialFootprint>();
		auto& Side=Foot->From;
		TBitArray<> Used(false,Patch->Vertices.Num());
		FBox Box(ForceInit);
		const auto& Vertices=Patch->Vertices;
		auto Add=[&](FIntVector V,FVector W,FVector P) {
			AddSample(Mesh,*Patch,V,W,P,Joint,Entry.Terms,Side);
			Box+=P;
		};
		for (const auto& Tri : Patch->Faces)
		{
			const FIntVector V=Tri.Vertices;
			const FFaceWeights Field(Mesh,FIntVector(Vertices[V.X].Id,Vertices[V.Y].Id,Vertices[V.Z].Id),Owner);
			FFaceWeights::FPolygon Poly;
			if (!Field.Clip(Poly)) continue;
			for (const FVector& W : Poly)
			{
				const int K=W.X==1. ? 0 : W.Y==1. ? 1 : W.Z==1. ? 2 : INDEX_NONE;
				if (K>=0)
				{
					if (Used[V[K]]) continue;
					Used[V[K]]=true;
				}
				if (Field.Selected.Dot(W)>0.)
					Add(V,W,Vertices[V.X].Reference*W.X+Vertices[V.Y].Reference*W.Y+Vertices[V.Z].Reference*W.Z);
			}
		}
		if (Side.Points.IsEmpty()) return nullptr;
		const FVector Centre=Box.GetCenter();
		const double Radius=Box.GetExtent().Size();
		if (Radius>UE_DOUBLE_SMALL_NUMBER)
		{
			// Preserve clipped corners. Subdivide coarse faces so an object
			// smaller than the separation of the corners can touch the interior.
			for (const auto& Tri : Patch->Faces)
				SampleFace(*Patch,Tri.Vertices,Centre,Radius,[&](FIntVector V,const FVector& W,const FVector& P) {
					const FFaceWeights Field(Mesh,FIntVector(Vertices[V.X].Id,Vertices[V.Y].Id,Vertices[V.Z].Id),Owner);
					if (Field.Owner(W)) Add(V,W,P);
				});
		}
		Side.Past=Entry.Terms.Num();
		for (const auto& T : Side.Points[0].Terms)
		{
			Entry.Terms[T.Slot].Local=T.Local;
			Entry.Terms[T.Slot].Coefficient=T.Weight;
		}
		Entry.Footprint=Foot;
		Entry.Radius=Radius;
		return &Entry;
	}
};

bool BindSkin(const FMeshLOD& Mesh, FName Bone, FName RegionBone, FVector Local, double Sign, int32& Face, double& Snap, FVector& Bound,
              TArray<FMaterialTerm>& Terms, Solve::Hard::FMaterialFootprint* Footprint, double Radius, bool Curved,
              Solve::Hard::FMaterialRegion& Ownership)
{
	const int32 Joint = Mesh.Names.IndexOfByKey(Bone);
	if (!Mesh.InverseBind.IsValidIndex(Joint)) return false;
	const FVector Point(FVector3f(Mesh.InverseBind[Joint].Inverse().TransformPosition(FVector3f(Local))));
	FPick Pick;
	const int32 Support = RegionBone.IsNone() ? Joint : Mesh.Names.IndexOfByKey(RegionBone);
	if (Support == INDEX_NONE || !Project(Mesh, Point, Support, Pick)) return false;
	Ownership={Pick.Fraction, Pick.Secondary};
	const auto Region = Mesh.Select({}, MakeArrayView(&Pick.Face, 1));
	if (!Region || Region->Faces.IsEmpty()) return false;
	const int Begin = Terms.Num();
	for (int32 K = 0; K < 3; ++K)
	{
		const auto& Vertex = Region->Vertices[Region->Faces[0].Vertices[K]];
		for (const auto& Weight : Vertex.Anchors)
		{
			const double W = Pick.Weights[K] * Weight.Weight;
			if (W <= 0.) continue;
			int32 J = Begin;
			while (J < Terms.Num() && Terms[J].Bone != Weight.Bone) ++J;
			if (J == Terms.Num()) Terms.Add({Weight.Bone, FVector::ZeroVector, 0.});
			Terms[J].Local += W * Weight.Local;
			Terms[J].Coefficient += W;
		}
	}
	if (Terms.Num() == Begin) return false;
	for (int32 J = Begin; J < Terms.Num(); ++J)
	{
		Terms[J].Local /= Terms[J].Coefficient;
		Terms[J].Coefficient *= Sign;
	}
	Bound=FVector(Mesh.InverseBind[Joint].TransformPosition(FVector3f(Pick.Point)));
	if (Footprint)
	{
		// Sample the projected centre and nearby vertices influenced by
		// the chosen region. Use the same render LOD and weights as the
		// centre, including secondary influences on articulation seams.
		auto& Side = Sign>0. ? Footprint->From : Footprint->Target;
		Side.First = Begin;
		auto& Centre = Side.Points.AddDefaulted_GetRef();
		Centre.BindLocal=Bound;
		for (int J=Begin; J<Terms.Num(); ++J)
			Centre.Terms.Add({J,Terms[J].Local,FMath::Abs(Terms[J].Coefficient)});
		const double Radius2=Radius*Radius;
		TArray<int32> Faces;
		TBitArray<> Mask(false,Mesh.Reference.Num());
		for (int J=0; J<Mesh.Reference.Num(); ++J)
		{
			if (!(J&2047) && Input::FNativePhase::Cancelled()) return false;
			if ((FVector(Mesh.Reference[J])-Pick.Point).SizeSquared()>Radius2) continue;
			uint32 Own=0,Max=0;
			for (const auto& W : Mesh.Skin[J].Influences)
			{
				if (W.Bone==Support) Own+=W.Weight;
				Max=FMath::Max(Max,W.Weight);
			}
			Mask[J]=Own>0 && (Pick.Secondary ? double(Own)>=Pick.Fraction*Mesh.Skin[J].Sum : Own>=Max);
		}
		for (int J=0; J<Mesh.Faces.Num(); ++J)
		{
			const auto& T=Mesh.Faces[J].Vertices;
			if (Mask[T.X] || Mask[T.Y] || Mask[T.Z]) Faces.Add(J);
			else if (Curved)
			{
				// The whole disk can fall inside a single coarse face.
				const FVector3f& A=Mesh.Reference[T.X];
				const FVector3f& B=Mesh.Reference[T.Y];
				const FVector3f& D=Mesh.Reference[T.Z];
				const FVector Min(A.ComponentMin(B).ComponentMin(D));
				const FVector Max(A.ComponentMax(B).ComponentMax(D));
				if (FBox(Min,Max).ComputeSquaredDistanceToPoint(Pick.Point)>Radius2) continue;
				const FVector Near=FMath::ClosestPointOnTriangleToPoint(Pick.Point,FVector(A),FVector(B),FVector(D));
				if ((Near-Pick.Point).SizeSquared()<=Radius2 && FFaceWeights(Mesh,T,Support).Selected.GetMax()>0.) Faces.Add(J);
			}
		}
		if (!Faces.IsEmpty())
		{
			const auto Patch=Mesh.Select({},Faces);
			if (!Patch) return false;
			for (const auto& Vertex : Patch->Vertices)
			{
				if (!Mask[Vertex.Id] || Vertex.Anchors.IsEmpty()) continue;
				auto& Candidate=Side.Points.AddDefaulted_GetRef();
				Candidate.BindLocal=FVector(Mesh.InverseBind[Joint].TransformPosition(FVector3f(Mesh.Reference[Vertex.Id])));
				for (const auto& A : Vertex.Anchors)
				{
					int J=Begin;
					while (J<Terms.Num() && Terms[J].Bone!=A.Bone) ++J;
					if (J==Terms.Num()) Terms.Add({A.Bone,A.Local,0.});
					Candidate.Terms.Add({J,A.Local,A.Weight});
				}
			}
			if (Curved)
			{
				// Keep a single sample per spatial bin at the resolution of the
				// stencil. Never thin authored anchors or existing vertices.
				TSet<FIntVector> Covered;
				auto Cell=[&](const FVector& P) {
					const auto D=(P-Pick.Point)*(5./Radius);
					return FIntVector(FMath::RoundToInt(D.X),FMath::RoundToInt(D.Y),FMath::RoundToInt(D.Z));
				};
				Covered.Add(FIntVector::ZeroValue);
				for (const auto& V : Patch->Vertices)
					if (Mask[V.Id]) Covered.Add(Cell(V.Reference));
				for (const auto& Triangle : Patch->Faces)
				{
					SampleFace(*Patch,Triangle.Vertices,Pick.Point,Radius,[&](FIntVector V,const FVector& W,const FVector& P) {
						const FIntVector Key=Cell(P);
						if (Covered.Contains(Key)) return;
						const auto& Vertices=Patch->Vertices;
						const FFaceWeights Field(Mesh,FIntVector(Vertices[V.X].Id,Vertices[V.Y].Id,Vertices[V.Z].Id),Support);
						if (Pick.Secondary ? Field.Selected.Dot(W)<Pick.Fraction : !Field.Owner(W)) return;
						for (int K=0; K<3; ++K)
							if (W[K]>0. && Vertices[V[K]].Anchors.IsEmpty()) return;
						Covered.Add(Key);
						AddSample(Mesh,*Patch,V,W,P,Joint,Terms,Side);
					});
				}
			}
		}
		Side.Past=Terms.Num();
	}
	Face = Mesh.Faces[Pick.Face].RenderTriangle;
	Snap = FMath::Sqrt(Pick.Distance2);
	return true;
}
} // namespace

void FContactSurfaces::Request(const FContact& C)
{
	if (C.Material && C.Material->TargetLOD >= 0 && C.Reference.Kind == Input::EReferenceKind::ExternalBinding)
	{
			Requested.FindOrAdd(C.Reference.Binding).AddUnique(C.Material->TargetLOD);
		if (C.Material->Closest || C.Material->GuardCm>=0.) NeedField.Add({C.Reference.Binding,C.Material->TargetLOD});
	}
}

void FContactSurfaces::Capture(const FString& Alias, UObject& Selected)
{
	const auto* Lods = Requested.Find(Alias);
	if (!Lods) return;
	auto* Component = Cast<UStaticMeshComponent>(&Selected);
	if (auto* Actor = Cast<AActor>(&Selected)) Component = Cast<UStaticMeshComponent>(Actor->GetRootComponent());
	UStaticMesh* Mesh = nullptr;
	if (Component && !Component->IsA<UInstancedStaticMeshComponent>() && !Component->IsA<USplineMeshComponent>())
		Mesh = Component->GetStaticMesh();
	const auto* Render = Mesh ? Mesh->GetRenderData() : nullptr;
	for (int32 Lod : *Lods)
	{
		const TPair<FString, int32> Key{Alias, Lod};
		if (Missing.Contains(Key)) continue;
		if (!Render || !Render->LODResources.IsValidIndex(Lod))
		{
			Missing.Add(Key, TEXT("Select a rigid static mesh component or its root binding and a valid render LOD."));
			continue;
		}
		if (const auto* Prior = Rigid.Find(Key))
		{
			if ((*Prior)->Asset != Mesh->GetPathName())
				Missing.Add(Key, TEXT("The rigid mesh changed during a material contact. Split the binding or supply calibrated anchors."));
			continue;
		}
		Input::FNativePhase::Observe(Mesh);
		const auto& Data = Render->LODResources[Lod];
		const auto& Positions = Data.VertexBuffers.PositionVertexBuffer;
		const auto Indices = Data.IndexBuffer.GetArrayView();
		if (!Positions.GetNumVertices() || !Positions.GetVertexData() || Indices.Num() < 3)
		{
			Missing.Add(Key, TEXT("No CPU-readable triangles on the selected rigid render LOD."));
			continue;
		}
		auto Surface = MakeShared<FMeshLOD>();
		Surface->Asset = Mesh->GetPathName();
		Surface->Lod = Lod;
		Surface->Reference.Reserve(Positions.GetNumVertices());
		for (uint32 I = 0; I < Positions.GetNumVertices(); ++I) Surface->Reference.Add(Positions.VertexPosition(I));
		Surface->Faces.Reserve(Indices.Num() / 3);
		for (int32 I = 0; I+2 < Indices.Num(); I+=3)
		{
			const FIntVector V(Indices[I], Indices[I+1], Indices[I+2]);
			if (V.GetMin()<0 || V.GetMax()>=Surface->Reference.Num()) continue;
			const FVector A(Surface->Reference[V.X]),B(Surface->Reference[V.Y]),C(Surface->Reference[V.Z]);
			if ((B-A).Cross(C-A).SizeSquared()>UE_DOUBLE_SMALL_NUMBER*UE_DOUBLE_SMALL_NUMBER)
				Surface->Faces.Add({V, 0, I/3, 0});
		}
		Rigid.Add(Key, Surface);
		if (NeedField.Contains(Key))
		{
			const auto Field=MakeShared<FRigidField>();
			if (Field->Prepare(Surface,Data.VertexBuffers.StaticMeshVertexBuffer)) Fields.Add(Key,Field);
		}
	}
}

bool FContactSurfaces::BindAll(const FString& Owner,const FSceneObservation& Scene,TArray<FContact>& Contacts,AssetEdit::FIssue& Issue) const
{
	TMap<int32,FRegionIndex> Index;
	for (const auto& C : Contacts)
	if (C.Material && (C.Material->Whole || C.Material->GuardCm>=0.) && !Index.Contains(C.Material->FromLOD))
	{
		const auto* Mesh=Scene.Meshes.Find({Owner,C.Material->FromLOD});
		if (Mesh && !Index.Add(C.Material->FromLOD).Prepare(**Mesh)) return false;
	}

	// Only the selected branch, only during this patch. An explicit
	// whole-region response already controls that part of the envelope.
	TArray<FContact> Added;
	for (const auto& C : Contacts)
	{
		const auto* P=C.Material.Get();
		if (!P || P->GuardCm<0.) continue;
		auto* Lookup=Index.Find(P->FromLOD);
		if (!Lookup) continue; // Binding below reports the missing source LOD.
		const auto& Mesh=*Scene.Meshes.FindChecked({Owner,P->FromLOD});
		const int Root=Mesh.Names.IndexOfByKey(C.Bone);
		TSet<FName> Explicit;
		for (const auto& Other : Contacts)
			if (Other.Material && Other.Material->Whole && Other.Source.Last(2)==C.Source.Last(2))
				Explicit.Add(Other.Material->FromSupport.IsNone() ? Other.Bone : Other.Material->FromSupport);
		TBitArray<> Branch(false,Mesh.Names.Num());
		for (int J=0; J<Mesh.Names.Num(); ++J)
		{
			Branch[J]=J==Root || (Mesh.Parents[J]!=INDEX_NONE && Branch[Mesh.Parents[J]]);
			if (!Branch[J] || Explicit.Contains(Mesh.Names[J]) || !Lookup->Region(Mesh,Root,J)) continue;
			auto& G=Added.Add_GetRef(C);
			auto Guard=MakeShared<Solve::Hard::FMaterialPair>();
			Guard->Closest=Guard->Whole=Guard->HasNormal=Guard->GeneratedGuard=true;
			Guard->FromSupport=Mesh.Names[J];
			Guard->FromLOD=P->FromLOD;
			Guard->TargetLOD=P->TargetLOD;
			Guard->FromFrame=P->FromFrame;
			Guard->TargetFrame=P->TargetFrame;
			G.From=P->FromFrame;
			G.Reference.Anchor=FTransform::Identity;
			G.Material=Guard;
			G.Mode=Solve::Hard::EContactMode::Avoid;
			G.GapCm=P->GuardCm;
			G.Grip=0.;
			G.Strength=P->GuardStrength;
			G.Source.Last(1)=TEXT("guard_cm");
			G.Source.Last()=Mesh.Names[J].ToString();
		}
	}
	Contacts.Append(MoveTemp(Added));
	auto Bind=[&](FContact& C)->bool {
		if (!C.Material) return true;
		auto Pair = MakeShared<Solve::Hard::FMaterialPair>(*C.Material);
		TSharedPtr<Solve::Hard::FMaterialFootprint> Footprint;
		if (Pair->SupportCm>0.)
		{
			Footprint=MakeShared<Solve::Hard::FMaterialFootprint>();
			Footprint->Normal=C.Normal();
		}
		auto Fail = [&](const FString& Reason) {
			Issue = {TEXT("animation_contact_surface_unavailable"), Reason, C.Source};
			Issue.File = TEXT("animation.hjson");
			return false;
		};
		auto Skin = [&](int32 LOD, FName Bone, FName RegionBone, FVector& Local, double Sign, int32& Face, double& Snap) {
			const TPair<FString, int32> Key{Owner, LOD};
			for (const auto& Frame : Scene.Times)
				if (C.Window.Contains(Frame.Key) || Frame.Key == C.Window.End)
					if (const auto* Reason = Frame.Value.MissingMesh.Find(Key)) return Fail(*Reason);
			const auto* Mesh = Scene.Meshes.Find(Key);
			if (Mesh && Sign>0. && Pair->Whole)
			{
				const int Root=(*Mesh)->Names.IndexOfByKey(Bone);
				const int Support=RegionBone.IsNone() ? Root : (*Mesh)->Names.IndexOfByKey(RegionBone);
				const auto* Bound=Index.FindChecked(LOD).Region(**Mesh,Root,Support);
				if (!Bound) return Fail(FString::Printf(TEXT("No skin region owned by %s at LOD %d. Select a weighted region or supply from_cm for an explicit seam."),
					*(RegionBone.IsNone() ? Bone : RegionBone).ToString(),LOD));
				Pair->Footprint=Bound->Footprint;
				Pair->Terms=Bound->Terms;
				Pair->FromLocal=Bound->Footprint->From.Points[0].BindLocal;
				Pair->SupportCm=Bound->Radius;
				return true;
			}
			if (Mesh && BindSkin(**Mesh, Bone, RegionBone, Local, Sign, Face, Snap, Local, Pair->Terms, Footprint.Get(), Pair->SupportCm, Pair->Closest,
				Sign>0. ? Pair->FromRegion : Pair->TargetRegion)) return true;
			return Fail(FString::Printf(TEXT("No nondegenerate surface supported by %s at LOD %d."), *(RegionBone.IsNone() ? Bone : RegionBone).ToString(), LOD));
		};
		if (Pair->FromLOD >= 0)
		{
			if (!Skin(Pair->FromLOD, C.Bone, Pair->FromSupport, Pair->FromLocal, 1., Pair->FromFace, Pair->FromSnapCm)) return false;
		}
		else Pair->Terms.Add({C.Bone, C.From.GetTranslation(), 1.});
		if (Pair->TargetLOD >= 0)
		{
			const FVector Target = C.Reference.Anchor.GetTranslation();
			if (C.Reference.Kind == Input::EReferenceKind::SameTreeBone)
			{
				if (!Skin(Pair->TargetLOD, C.Reference.Bone, Pair->TargetSupport, Pair->TargetLocal, -1., Pair->TargetFace, Pair->TargetSnapCm)) return false;
			}
			else
			{
				const TPair<FString, int32> Key{C.Reference.Binding, Pair->TargetLOD};
				if (const auto* Reason = Missing.Find(Key)) return Fail(*Reason);
				if (Pair->Closest)
				{
					const auto* Field=Fields.Find(Key);
					if (!Field) return Fail(TEXT("No rigid surface with oriented CPU triangles at the requested binding and LOD."));
					Pair->Surface=*Field;
				}
				else
				{
					const auto* Mesh = Rigid.Find(Key);
					FPick Pick;
					if (!Mesh || !Project(**Mesh, Target, INDEX_NONE, Pick))
						return Fail(TEXT("No rigid triangle found at the requested reference binding and LOD."));
					C.Reference.Anchor.SetTranslation(Pick.Point);
					Pair->TargetLocal=Pick.Point;
					Pair->TargetFace = (*Mesh)->Faces[Pick.Face].RenderTriangle;
					Pair->TargetSnapCm = FMath::Sqrt(Pick.Distance2);
				}
			}
		}
		if (Footprint) Pair->Footprint=MoveTemp(Footprint);
		C.Material = MoveTemp(Pair);
		return true;
	};
	for (auto& C : Contacts) if (!Bind(C)) return false;
	return true;
}
} // namespace UE::UAI::BoneAuthoring::Collision
