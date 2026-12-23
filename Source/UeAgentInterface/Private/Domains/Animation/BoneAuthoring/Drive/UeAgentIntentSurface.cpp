#include "Domains/Animation/BoneAuthoring/Drive/UeAgentIntentSurface.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSkinContact.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
void FSensedPoint::Add(int Axis,const FVector& Column)
{
	for (auto& T:Columns) if (T.Axis==Axis) {T.J+=Column;return;}
	Columns.Add({Axis,Column});
}
void FSensedPoint::Add(const FScene& S,int Node,FVector Point,double Weight)
{
	if (Capture && !Centroid && Weight!=0.) Sample.Add({Node,S.Step.World[Node].InverseTransformPosition(Point),Weight});
	Position+=Weight*Point;
	Velocity+=Weight*S.Step.Velocity[Node].At(Point);
	for (int J:S.Model.Links[Node].Path) Add(J,Weight*S.Step.Columns[J].At(Point));
	S.Step.DependentColumns(S.Model,Node,[&](int I,const FTwist& Axis,double Gain){Add(I,(Weight*Gain)*Axis.At(Point));});
}
void FSensedPoint::Add(const FScene& S,int Base,const FRegionSurface::FCorner& Corner,double Weight)
{
	for (const auto& W:Corner.Weights)
		Add(S,Base+W.Bone,S.Step.World[Base+W.Bone].TransformPosition(W.PointM),Weight*W.Weight);
}
namespace Observation
{
using FTriangle=FVector[3];
struct FMesh
{
	const FScene& S;
	const FIntentArea& View;
	const FRegionSurface* Surface=nullptr;
	const FSkinPatch* Skin=nullptr;
	TArray<FVector,TInlineAllocator<40>> X;
	bool Build(const FSkinPatch* Patch=nullptr)
	{
		Skin=Patch;
		if (Skin)
		{
			X.SetNumUninitialized(Skin->Skin.Num());
			for (int I=0;I<X.Num();++I)
			{
				FVector P(0.);
				for (const auto& W:Skin->Skin[I]) P+=W.Weight*S.Step.World[W.Node].TransformPosition(W.Local);
				X[I]=P;
			}
			return true;
		}
		Surface=View.Region?View.Region->Surface.Get():nullptr;
		if (!Surface || Surface->Analytic) return false;
		X.SetNumUninitialized(Surface->Corners.Num());
		for (int I=0;I<X.Num();++I)
		{
			FVector P(0.);
			for (const auto& W:Surface->Corners[I].Weights) P+=W.Weight*S.Step.World[View.Base+W.Bone].TransformPosition(W.PointM);
			X[I]=P;
		}
		return true;
	}
	int Count() const {return Skin?Skin->Region->Faces.Num():(Surface?Surface->Pieces.Num():0);}
	void Points(int I,FTriangle& P) const
	{
		if (Skin)
		{
			const auto& T=Skin->Region->Faces[I].Vertices;
			for (int J=0;J<3;++J) P[J]=X[T[J]];
			return;
		}
		const auto& F=Surface->Pieces[I];
		for (int K=0;K<3;++K)
		{
			const auto B=F.Bary[K];
			P[K]=X[F.Index.X]*B.X+X[F.Index.Y]*B.Y+X[F.Index.Z]*B.Z;
		}
	}
	void Corner(int I,FVector B,FSensedPoint& P,double W=1.) const
	{
		if (Skin)
		{
			const auto& T=Skin->Region->Faces[I].Vertices;
			for (int K=0;K<3;++K) for (const auto& U:Skin->Skin[T[K]])
				P.Add(S,U.Node,S.Step.World[U.Node].TransformPosition(U.Local),W*B[K]*U.Weight);
			return;
		}
		const auto& F=Surface->Pieces[I];
		const FVector C=B.X*F.Bary[0]+B.Y*F.Bary[1]+B.Z*F.Bary[2];
		for (int K=0;K<3;++K) if (C[K]!=0.) P.Add(S,View.Base,Surface->Corners[F.Index[K]],W*C[K]);
	}
	void Sample(int I,FVector P,FSensedPoint& Out) const
	{
		FTriangle T;
		Points(I,T);
		const FVector AB=T[1]-T[0],AC=T[2]-T[0],N=AB^AC;
		const double D=N.SizeSquared();
		FVector B(1.,0.,0.);
		if (D>1.e-32)
		{
			B.Y=FMath::Clamp((((P-T[0])^AC)|N)/D,0.,1.);
			B.Z=FMath::Clamp(((AB^(P-T[0]))|N)/D,0.,1.-B.Y);
			B.X=1.-B.Y-B.Z;
		}
		Corner(I,B,Out);
	}
	double Center(FSensedPoint* Mean,bool Material) const
	{
		// For a material resultant freeze the normalized area weights at the
		// current pose. For a moving centroid also differentiate those weights.
		double Area=0.;
		for (int I=0;I<Count();++I)
		{
			FTriangle T;Points(I,T);
			const double W=.5*((T[1]-T[0])^(T[2]-T[0])).Size();
			if (W>1.e-16)
			{
				Area+=W;
				if (Mean) Corner(I,FVector(1./3.),*Mean,W);
			}
		}
		if (!Mean || Area<=0.) return Area;
		Mean->Position/=Area;Mean->Velocity/=Area;
		for (auto& W:Mean->Sample) W.Weight/=Area;
		for (auto& M:Mean->Columns) M.J/=Area;
		if (Material) return Area;
		for (int I=0;I<Count();++I)
		{
			FTriangle T;Points(I,T);
			const FVector Normal=((T[1]-T[0])^(T[2]-T[0])).GetSafeNormal(1.e-32);
			const FVector Delta=((T[0]+T[1]+T[2])/3.-Mean->Position)*(.5/Area);
			for (int K=0;K<3;++K)
			{
				FSensedPoint C;
				FVector B(0.);B[K]=1.;
				Corner(I,B,C);
				const auto Derivative=(T[(K+1)%3]-T[(K+2)%3])^Normal;
				Mean->Velocity+=Delta*(Derivative|C.Velocity);
				for (const auto& A:C.Columns) Mean->Add(A.Axis,Delta*(Derivative|A.J));
			}
		}
		return Area;
	}
};
static FVector Closest(const FVector& X,const FTriangle& T)
{
	const FVector E=T[1]-T[0],F=T[2]-T[0],N=E^F;
	const auto D=N.SizeSquared();
	if (D>1.e-32)
	{
		const auto V=X-T[0];
		const double B=(V^F)|N,C=(E^V)|N;
		if (B>=0. && C>=0. && B+C<=D) return T[0]+(B*E+C*F)/D;
	}
	double Best=DBL_MAX;
	FVector Point=T[0];
	for (int I=0;I<3;++I)
	{
		const auto Dir=T[(I+1)%3]-T[I];
		const auto Xp=T[I]+Dir*FMath::Clamp(((X-T[I])|Dir)/FMath::Max(1.e-32,Dir.SizeSquared()),0.,1.);
		if ((Xp-X).SizeSquared()<Best) {Best=(Xp-X).SizeSquared();Point=Xp;}
	}
	return Point;
}
static FTouchPoint Triangles(const FTriangle& A,const FTriangle& B)
{
	FTouchPoint W;W.Gap=DBL_MAX;
	auto Offer=[&](FVector U,FVector V)
	{
		const double D=(V-U).Size();
		if (D<W.Gap) W={U,V,(V-U).GetSafeNormal(1.e-30),D};
	};
	auto Cross=[&](const FTriangle& X,const FTriangle& Y,int K)
	{
		const auto N=(Y[1]-Y[0])^(Y[2]-Y[0]);
		double D=(X[K]-Y[0])|N,E=(X[(K+1)%3]-Y[0])|N;
		if (D*E>=0.) return;
		const auto P=X[K]+(X[(K+1)%3]-X[K])*(D/(D-E));
		if ((P-Closest(P,Y)).SizeSquared()<1.e-26) Offer(P,P);
	};
	for (int I=0;I<3;++I)
	{
		Offer(A[I],Closest(A[I],B));Offer(Closest(B[I],A),B[I]);
		Cross(A,B,I);Cross(B,A,I);
		for (int J=0;J<3;++J)
		{
			const auto U=A[(I+1)%3]-A[I],V=B[(J+1)%3]-B[J],N=U^V,D=B[J]-A[I];
			const auto H=N.SizeSquared();
			if (H<=1.e-32) continue;
			const auto T=((D^V)|N)/H,S=((D^U)|N)/H;
			if (T>0. && T<1. && S>0. && S<1.) Offer(A[I]+T*U,B[J]+S*V);
		}
	}
	if (W.Gap<1.e-14) W.N=((A[1]-A[0])^(A[2]-A[0])).GetSafeNormal(1.e-32);
	return W;
}
}
double FSurfaceReading::Area(const FScene& Scene,const FIntentArea& Region)
{
	Observation::FMesh M{Scene,Region};
	if (M.Build()) return M.Center(nullptr,true);
	return Region.Region && Region.Region->Surface ? Region.Region->Surface->Area*.0001:0.;
}
FVector FSensedPoint::AtPose(TConstArrayView<FTransform> World) const
{
	if (Centroid)
	{
		const auto& S=*Centroid->Region->Surface;
		double Area=0.;
		FVector Sum(0.);
		TArray<FVector> X;
		X.Init(FVector::ZeroVector,S.Corners.Num());
		for (int I=0;I<X.Num();++I)
			for (const auto& W:S.Corners[I].Weights)
				X[I]+=W.Weight*World[Centroid->Base+W.Bone].TransformPosition(W.PointM);
		for (const auto& F:S.Pieces)
		{
			FVector P[3];
			for (int K=0;K<3;++K)
			{
				const FVector B=F.Bary[K];
				P[K]=X[F.Index.X]*B.X+X[F.Index.Y]*B.Y+X[F.Index.Z]*B.Z;
			}
			const double A=.5*((P[1]-P[0])^(P[2]-P[0])).Size();
			if (A<=1.e-16) continue;
			Sum+=(P[0]+P[1]+P[2])*(A/3.);
			Area+=A;
		}
		return Area>0.?Sum/Area:Position;
	}
	if (Sample.IsEmpty()) return Position;
	FVector Value(0.);
	for (const auto& M:Sample) Value+=M.Weight*World[M.Node].TransformPosition(M.Local);
	return Value;
}
bool FSensedPoint::Center(const FScene& Scene,const FIntentArea& Area,bool Material)
{
	Observation::FMesh M{Scene,Area};
	if (M.Build())
	{
		if (Capture && !Material) Centroid=&Area;
		return M.Center(this,Material)>0.;
	}
	if (!Area.Shape) return false;
	Add(Scene,Area.Node,Scene.Step.World[Area.Node].TransformPosition(Area.Shape->Pose.GetTranslation()),1.);
	return true;
}

bool FSurfaceReading::Measure(const FScene& Scene,const FIntentPort& Port,const FTransform& Site)
{
	using namespace Observation;
	const auto& A=Port.From;
	const auto& B=Port.To;
	const auto& X=Scene.Step.World;
	FMesh L{Scene,A}; L.Build();
	const auto U=Site.GetTranslation();
	double Best=DBL_MAX;
	auto Search=[&](int Node,const FShape* Shape,const FSkinPatch* Skin)
	{
		FMesh R{Scene,B};
		const bool Faces=R.Build(Skin);
		if (!Faces && !Shape) return;
		auto Offer=[&](const FTouchPoint& Pair,int Face,int Other,bool Oriented)
		{
			if (!FMath::IsFinite(Pair.Gap) || Pair.Gap>=Best-1.e-13 || Pair.N.IsNearlyZero(1.e-15)) return;
			if (B.Region && Shape && !B.Region->Planes.IsEmpty())
				for (auto& Plane:B.Region->Planes) if (Plane.PlaneDot(X[Node].InverseTransformPosition(Pair.A)*100.)>1.e-9) return;
			if (A.Region && A.Shape && !A.Region->Planes.IsEmpty())
				for (auto& Plane:A.Region->Planes) if (Plane.PlaneDot(X[A.Node].InverseTransformPosition(Pair.B)*100.)>1.e-9) return;
			Best=Gap=Pair.Gap;Normal=Pair.N;Signed=Oriented;
			const bool Audit=P.Capture;
			P={};Q={};
			P.Capture=Q.Capture=Audit;
			if (Face>=0) L.Sample(Face,Pair.B,P); else P.Add(Scene,A.Node,Pair.B,1.);
			if (Other>=0) R.Sample(Other,Pair.A,Q); else Q.Add(Scene,Node,Pair.A,1.);
		};
		if (Faces)
		{
			FBox Extent(ForceInit);
			if (L.Count()) for (const auto& Pos:L.X) Extent+=Pos;
			for (int J=0;J<R.Count();++J)
			{
				FTriangle Y;R.Points(J,Y);
				if (A.Shape)
				{
					const auto W=ShapeFace(*A.Shape,X[A.Node],Y);
					Offer({W.B,W.A,-W.N,W.Gap},-1,J,true);
				}
				else if (L.Count())
				{
					const FBox BBox(Y,3);
					if (Best<DBL_MAX && !BBox.ExpandBy(FMath::Max(0.,Best)).Intersect(Extent)) continue;
					for (int I=0;I<L.Count();++I)
					{
						FTriangle Z;L.Points(I,Z);
						if (Best<DBL_MAX && !BBox.ExpandBy(FMath::Max(0.,Best)).Intersect(FBox(Z,3))) continue;
						Offer(Triangles(Y,Z),I,J,false);
					}
				}
				else
				{
					const auto V=Closest(U,Y);
					const auto N=(U-V).GetSafeNormal(1.e-28,((Y[1]-Y[0])^(Y[2]-Y[0])).GetSafeNormal(1.e-32));
					Offer({V,U,N,(U-V).Size()},-1,J,false);
				}
			}
		}
		else if (A.Shape) Offer(ShapePair(*Shape,X[Node],*A.Shape,X[A.Node]),-1,-1,true);
		else if (L.Count())
		{
			for (int I=0;I<L.Count();++I)
			{
				FTriangle Z;L.Points(I,Z);
				Offer(ShapeFace(*Shape,X[Node],Z),I,-1,true);
			}
		}
		else Offer(ShapePoint(*Shape,X[Node],U),-1,-1,true);
	};
	if (B.Region) Search(B.Node,B.Shape,nullptr);
	else if (Port.Geometry && B.Owner>=0)
	{
		const auto& Geometry=*Port.Geometry;
		for (const auto& R:Geometry.Proxies)
		{
			if (R.Site!=B.Owner || (!B.Whole && R.Node!=B.Node)) continue;
			if (R.Skin>=0) Search(R.Node,nullptr,&Geometry.Skins->Patches[R.Skin]);
			else Search(R.Node,&Scene.Model.Bodies[R.Body].Shapes[R.Id],nullptr);
		}
	}
	return Best<DBL_MAX;
}
} // namespace UE::UAI::BoneAuthoring::Dynamics
