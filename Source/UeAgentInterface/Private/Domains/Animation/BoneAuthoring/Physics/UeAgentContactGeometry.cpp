#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactGeometry.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Dom/JsonObject.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalBody.h"
#include "Chaos/GJK.h"
#include "Algo/Sort.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSkinContact.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentSweepHistory.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
namespace Surface
{
constexpr double Tol=FContactGeometry::DistanceEpsilon;
static const FShape& Shape(const FScene& S,const FProxy& P)
{
	return S.Model.Bodies[P.Body].Shapes[P.Id];
}

static double Bound(const FShape& S)
{
	double R=S.Radius+S.HalfLength;
	if (S.Kind==EShape::Box) R=S.Half.Size();
	if (S.Kind==EShape::Convex) for (const auto& P:S.Points) R=FMath::Max(R,P.Size());
	return S.Pose.GetTranslation().Size()+S.Pose.GetScale3D().GetAbsMax()*R;
}

using FCloud=TArray<FVector,TInlineAllocator<8>>;

struct FShapeAt
{
	const FShape& S;
	FVector Origin,X,Y,Z;
	const FVector* FacePoints=nullptr;
	FShapeAt(const FShape& Shape,const FTransform& Bone):S(Shape)
	{
		Origin=Bone.TransformPosition(S.Pose.GetTranslation());
		X=Bone.TransformVector(S.Pose.TransformVector(FVector::XAxisVector));
		Y=Bone.TransformVector(S.Pose.TransformVector(FVector::YAxisVector));
		Z=Bone.TransformVector(S.Pose.TransformVector(FVector::ZAxisVector));
	}
	FVector Normal() const
	{
		auto N=(X^Y).GetSafeNormal(1.e-32);
		return (Z|N)<0.?-N:N;
	}
	FVector Point(FVector L) const {return Origin+X*L.X+Y*L.Y+Z*L.Z;}
	FVector Dual(FVector N) const {return FVector(X|N,Y|N,Z|N);}
	bool CircularSection() const
	{
		if (FacePoints || (S.Kind!=EShape::Sphere && S.Kind!=EShape::Capsule)) return false;
		const double D=X.SizeSquared();
		return D>1.e-30 && FMath::Abs(D-Y.SizeSquared())+FMath::Abs(D-Z.SizeSquared())+
			FMath::Abs(X|Y)+FMath::Abs(Y|Z)+FMath::Abs(Z|X)<=1.e-12*D;
	}
	bool Round() const { return S.Kind==EShape::Sphere && CircularSection(); }
	FVector Extremum(const FVector& N,int32& Id) const
	{
		Id=0;
		if (FacePoints)
		{
			for (int I=1;I<3;++I) if ((FacePoints[I]|N)>(FacePoints[Id]|N)) Id=I;
			return FacePoints[Id];
		}
		const FVector D=Dual(N);
		if (S.Kind==EShape::Box)
		{
			Id=int(D.X>0.)+int(D.Y>0.)*2+int(D.Z>0.)*4;
			return Box(Id);
		}
		if (S.Kind==EShape::Convex)
		{
			double Best=-DBL_MAX;
			for (int I=0;I<S.Points.Num();++I)
			{
				const double Test=S.Points[I]|D;
				if (Test>Best){Best=Test; Id=I;}
			}
			return Point(S.Points[Id]);
		}
		FVector L=D.GetSafeNormal(1.e-32)*S.Radius;
		if (S.Kind==EShape::Capsule)
		{
			Id=int(D.Z>0.);
			L.Z+=Id?S.HalfLength:-S.HalfLength;
		}
		return Point(L);
	}
	FVector Box(int I) const
	{
		return Point(FVector(I&1?S.Half.X:-S.Half.X,I&2?S.Half.Y:-S.Half.Y,I&4?S.Half.Z:-S.Half.Z));
	}
	FVector Support(FVector N) const {int32 Id;return Extremum(N,Id);}
	void Face(FVector N,FCloud& C) const
	{
		const double End=Support(N)|N;
		auto Test=[&](FVector P){ if (End-(P|N)<=Tol) C.Add(P); };
		if (S.Kind==EShape::Box) for (int I=0;I<8;++I) Test(Box(I));
		else if (S.Kind==EShape::Convex) for (FVector V:S.Points) Test(Point(V));
		else if (S.Kind==EShape::Capsule)
		{
			const FVector V=Point(Dual(N).GetSafeNormal(1.e-32)*S.Radius);
			Test(V+Z*S.HalfLength);
			Test(V-Z*S.HalfLength);
		}
		else C.Add(Support(N));
	}
};

// Use the engine's double precision GJK/EPA, normalized around this pair.
// SupportCore maps the direction with the transpose, not an inverse transform.
struct FConvex
{
	const FShapeAt& At;
	FVector Center;
	double Units;
	float GetMarginf() const {return 0.f;}
	FVector SupportCore(const FVector& D,double,double* Error,int32& Id) const
	{
		if (Error) *Error=0.;
		return (At.Extremum(D,Id)-Center)*Units;
	}
};

// A flat support certificate also works for nonuniform component scale
// and for a local shape rotated under that scale. Use reciprocal axes so
// projecting onto a sheared face never tests against its AABB instead.
static bool BoxFace(const FShapeAt& Box,const FShapeAt& Other,FTouchPoint& W)
{
	const FVector Axis[]={Box.Y^Box.Z,Box.Z^Box.X,Box.X^Box.Y};
	const double D=Box.X|Axis[0];
	if (FMath::Abs(D)<1.e-30) return false;
	for (int K=0;K<3;++K)
	{
		const double Side=((Other.Origin-Box.Origin)|Axis[K])*D<0. ? -1. : 1.;
		const FVector N=Axis[K].GetSafeNormal(1.e-30)*(D<0.?-Side:Side);
		const FVector Q=Other.Support(-N);
		const double Gap=((Q-Box.Origin)|N)-Box.S.Half[K]*FMath::Abs(D)/Axis[K].Size();
		// For a deep overlap a different face or an edge may give a
		// smaller translation. Leave that case to the penetration solver.
		if (Gap<-Tol) continue;
		const FVector P=Q-N*Gap;
		const FVector Offset=P-Box.Origin;
		const int I=(K+1)%3,J=(K+2)%3;
		if (FMath::Abs(Offset|Axis[I])>FMath::Abs(D)*Box.S.Half[I] ||
			FMath::Abs(Offset|Axis[J])>FMath::Abs(D)*Box.S.Half[J]) continue;
		W={P,Q,N,Gap};
		return true;
	}
	return false;
}

// With a round capsule and an orthogonal box, the squared distance from
// the spine to the box is quadratic between successive slab crossings.
// This handles parallel edges without relying on iterative feature ties.
static bool BoxCapsule(const FShapeAt& Box,const FShapeAt& Rod,FTouchPoint& W)
{
	if (Box.FacePoints || Rod.S.Kind!=EShape::Capsule || !Rod.CircularSection()) return false;
	const FVector Scale(Box.X.Size(),Box.Y.Size(),Box.Z.Size());
	if (Scale.GetMin()<=1.e-15) return false;
	const FVector X=Box.X/Scale.X,Y=Box.Y/Scale.Y,Z=Box.Z/Scale.Z;
	if (FMath::Abs(X|Y)+FMath::Abs(X|Z)+FMath::Abs(Y|Z)>1.e-12) return false;
	const FVector C=Box.Dual(Rod.Origin-Box.Origin)/Scale;
	const FVector D=Box.Dual(Rod.Z*Rod.S.HalfLength)/Scale;
	const FVector H=Box.S.Half*Scale;
	double Cuts[8]={-1.,1.};
	int Count=2;
	for (int I=0;I<3;++I)
	{
		if (D[I]==0.) continue;
		for (const double Side:{-H[I],H[I]})
		{
			const double T=(Side-C[I])/D[I];
			if (T>-1. && T<1.) Cuts[Count++]=T;
		}
	}
	Algo::Sort(MakeArrayView(Cuts,Count));
	double Best=DBL_MAX,BestSpan=-1.;
	FVector Closest=FVector::ZeroVector,Delta=FVector::ZeroVector;
	for (int K=1;K<Count;++K)
	{
		const double Lo=Cuts[K-1],Hi=Cuts[K];
		if (Lo==Hi) continue;
		const double Mid=(Lo+Hi)*.5;
		const FVector M=C+D*Mid;
		double Num=0.,Den=0.;
		for (int I=0;I<3;++I)
		{
			if (FMath::Abs(M[I])<=H[I]) continue;
			Num+=((M[I]>0.?H[I]:-H[I])-C[I])*D[I];
			Den+=D[I]*D[I];
		}
		const double T=Den>0.?FMath::Clamp(Num/Den,Lo,Hi):Mid;
		const FVector P=C+D*T,Q=P.ComponentMax(-H).ComponentMin(H);
		const double Squared=(P-Q).SizeSquared();
		const double Span=Den>0.?0.:Hi-Lo;
		if (Squared<Best || (Squared==Best && Span>BestSpan))
		{
			Best=Squared;
			BestSpan=Span;
			Closest=Q;
			Delta=P-Q;
		}
	}
	// A spine inside the box needs the full penetration query.
	if (Best<=1.e-30 || Best==DBL_MAX) return false;
	const double Dist=FMath::Sqrt(Best);
	W.N=(X*Delta.X+Y*Delta.Y+Z*Delta.Z)/Dist;
	W.A=Box.Origin+X*Closest.X+Y*Closest.Y+Z*Closest.Z;
	W.Gap=Dist-Rod.X.Size()*Rod.S.Radius;
	W.B=W.A+W.N*W.Gap;
	return true;
}

static FTouchPoint Witness(const FShapeAt& A,const FShapeAt& B,double Size)
{
	FTouchPoint W;
	if (A.S.Kind==EShape::Plane)
	{
		W.N=A.Normal();
		W.B=B.Support(-W.N);
		W.Gap=(W.B-A.Origin)|W.N;
		W.A=W.B-W.N*W.Gap;
		return W;
	}
	const FVector D=B.Origin-A.Origin;
	W.N=D.GetSafeNormal(1.e-30,FVector::XAxisVector);
	if (A.Round() && B.Round())
	{
		W.A=A.Support(W.N);
		W.B=B.Support(-W.N);
		W.Gap=W.N|(W.B-W.A);
		return W;
	}
	// For a circular swept segment paired with a ball the witness is the
	// orthogonal projection on its spine. GJK feature id ties near the
	// equator must not turn a positive gap into an ambiguous whole arc.
	if ((A.Round() || B.Round()) && A.CircularSection() && B.CircularSection())
	{
		const FShapeAt& Rod=A.Round()?B:A;
		const FShapeAt& Ball=A.Round()?A:B;
		const FVector Foot=Rod.Origin+Rod.Z*FMath::Clamp(((Ball.Origin-Rod.Origin)|Rod.Z)/Rod.Z.SizeSquared(),
			-Rod.S.HalfLength,Rod.S.HalfLength);
		const FVector Axis=A.Round()?Foot-Ball.Origin:Ball.Origin-Foot;
		const double Length=Axis.Size();
		if (Length>1.e-15)
		{
			W.N=Axis/Length;
			W.A=(A.Round()?A.Origin:Foot)+W.N*(A.X.Size()*A.S.Radius);
			W.B=(B.Round()?B.Origin:Foot)-W.N*(B.X.Size()*B.S.Radius);
			W.Gap=W.N|(W.B-W.A);
			return W;
		}
	}
	if (A.S.Kind==EShape::Box && BoxFace(A,B,W)) return W;
	if (B.S.Kind==EShape::Box && BoxFace(B,A,W)) return {W.B,W.A,-W.N,W.Gap};
	if (A.S.Kind==EShape::Box && BoxCapsule(A,B,W)) return W;
	if (B.S.Kind==EShape::Box && BoxCapsule(B,A,W)) return {W.B,W.A,-W.N,W.Gap};
	const double Units=10./FMath::Max(1.e-5,Size);
	const FVector Center=(A.Origin+B.Origin)*.5;
	int32 Ia,Ib;
	double Depth;
	Chaos::FVec3 U,V,Normal;
	Chaos::GJKPenetration<true,double>(FConvex{A,Center,Units},FConvex{B,Center,Units},Chaos::FRigidTransform3(FTransform::Identity),
		Depth,U,V,Normal,Ia,Ib,0.,0.,Chaos::FVec3(W.N),1.e-7);
	W.N=FVector(Normal).GetSafeNormal(1.e-20,W.N);
	W.A=Center+FVector(U)/Units;
	W.B=Center+FVector(V)/Units;
	W.Gap=-Depth/Units;
	return W;
}

static FTransform Along(const FTransform& A,const FTransform& B,double T)
{
	if (T<=0.) return A;
	if (T>=1.) return B;
	return FTransform(FQuat::Slerp(A.GetRotation(),B.GetRotation(),T),
		FMath::Lerp(A.GetTranslation(),B.GetTranslation(),T),A.GetScale3D());
}

static double Angle(const FTransform& A,const FTransform& B)
{
	return A.GetRotation().AngularDistance(B.GetRotation());
}

// For any common separating axis, each material pair has a projected
// gap >= lerp(D,E,s)-K*s*(1-s). A rotating point's second derivative is
// bounded by radius * angle^2. 3 * |q0 +/- q1|^2 dominates angle^2 / 2
// on the shortest arc (also the normalized small-angle branch). Linear
// vertices and translations contribute no curvature.
static double Turn(const FTransform& A,const FTransform& B,double Radius)
{
	const auto& X=A.GetRotation();
	const auto& Y=B.GetRotation();
	return 3.*Radius*((X|Y)<0.?(X+Y).SizeSquared():(X-Y).SizeSquared());
}
static double SafeFraction(double D,double E,double K)
{
	// Bias the certificate toward visiting. No narrow-phase tolerance
	// is subtracted from an actual material point or applied as a load.
	D-=1.e-12;
	E-=1.e-12;
	if (D<=0.) return 0.;
	const double B=D-E+K;
	if (B<=0.) return 1.;
	const double Disc=B*B-4.*D*K;
	if (Disc<0.) return 1.;
	return FMath::Min(1.,2.*D/(B+FMath::Sqrt(Disc)));
}

// Intersect projected support features. For planar faces the resulting polygon
// preserves the attainable support torques. Include segment/edge crossings even
// when no corner falls inside the opposite polygon.
using FPoly=TArray<FVector2D,TInlineAllocator<8>>;
static double Cross(FVector2D A,FVector2D B) {return A.X*B.Y-A.Y*B.X;}
static FPoly Hull(const FCloud& Cloud,FVector Base,FVector X,FVector Y)
{
	FPoly P,H;
	for (FVector A:Cloud) P.Emplace(X|(A-Base),Y|(A-Base));
	if (P.Num()<=2) return P;
	P.Sort([](FVector2D A,FVector2D B){return A.X==B.X?A.Y<B.Y:A.X<B.X;});
	for (int Side=0;Side<2;++Side)
	{
		int First=H.Num();
		for (int K=0;K<P.Num();++K)
		{
			const FVector2D A=P[Side?P.Num()-1-K:K];
			while (H.Num()>=First+2 && Cross(H.Last()-H.Last(1),A-H.Last())<=1.e-18) H.Pop(EAllowShrinking::No);
			H.Add(A);
		}
		H.Pop(EAllowShrinking::No);
	}
	return H;
}
static bool Inside(FVector2D P,const FPoly& H)
{
	if (H.Num()==1) return (P-H[0]).SizeSquared()<=Tol*Tol;
	if (H.Num()==2 && ((P-H[0])|(P-H[1]))>Tol*Tol) return false;
	for (int I=0;I<H.Num();++I)
	{
		const auto E=H[(I+1)%H.Num()]-H[I];
		if (Cross(E,P-H[I])<-Tol*E.Size()) return false;
	}
	return !H.IsEmpty();
}

static void Feature(const FShapeAt& A,const FShapeAt& B,const FTouchPoint& W,
	int IA,int IB,TArray<FTouch>& Out)
{
	const int Start=Out.Num();
	auto Put=[&](FVector P,FVector Q)
	{
		for (int I=Start;I<Out.Num();++I) if ((Out[I].Point.A-P).SizeSquared()<Tol*Tol) return;
		Out.Add({IA,IB,{P,Q,W.N,(Q-P)|W.N}});
	};
	FCloud U,V;
	B.Face(-W.N,V);
	if (A.S.Kind==EShape::Plane)
		for (FVector Q:V) Put(Q-W.N*((Q-A.Origin)|W.N),Q);
	else
	{
		A.Face(W.N,U);
		if (U.Num()>1 || V.Num()>1)
		{
			FVector X,Y;
			W.N.FindBestAxisVectors(X,Y);
			const auto L=Hull(U,W.A,X,Y);
			const auto R=Hull(V,W.A,X,Y);
			auto Add=[&](FVector2D P)
			{
				const FVector P0=W.A+X*P.X+Y*P.Y;
				Put(P0,P0+W.N*W.Gap);
			};
			for (auto P:L) if (Inside(P,R)) Add(P);
			for (auto P:R) if (Inside(P,L)) Add(P);
			for (int I=0;I<L.Num();++I)
				for (int J=0;J<R.Num();++J)
				{
					const auto E=L[(I+1)%L.Num()]-L[I],F=R[(J+1)%R.Num()]-R[J];
					const auto O=R[J]-L[I];
					const double Den=Cross(E,F);
					if (FMath::Abs(Den)<1.e-18) continue;
					const double S=Cross(O,F)/Den,T=Cross(O,E)/Den;
					if (S>=0. && S<=1. && T>=0. && T<=1.) Add(L[I]+E*S);
				}
		}
	}
	if (Start==Out.Num()) Out.Add({IA,IB,W});
}
}

// Signed support distance from a rigid convex surface to a point.
// For a plane, the only valid separating direction is its own normal.
double SupportDistance(const FScene& S,const FProxy& P,const FTransform& World,FVector X,FVector N)
{
	const Surface::FShapeAt U(Surface::Shape(S,P),World);
	if (P.Plane) return (X-U.Origin)|U.Normal();
	return (X-U.Support(N))|N;
}

double FaceAdvance(const FScene& S,const FProxy& Rigid,const FTransform& First,const FTransform& From,const FTransform& To,
	const FVector (&A)[3],const FVector (&B)[3],FVector N,double Remaining)
{
	using namespace Surface;
	const auto& ShapeData=Shape(S,Rigid);
	const FShapeAt U(ShapeData,From),V(ShapeData,To);
	const FVector Start=U.Support(N),End=V.Support(N);
	const double D=FMath::Min3((A[0]-Start)|N,(A[1]-Start)|N,(A[2]-Start)|N);
	const double E=FMath::Min3((B[0]-End)|N,(B[1]-End)|N,(B[2]-End)|N);
	// Rotating a true sphere about its own centre cannot create an
	// earlier support. Off-centre shapes still sweep their whole orbit.
	double Arm=Rigid.Radius;
	if (ShapeData.Kind==EShape::Sphere &&
		From.GetScale3D().GetAbs().GetMin()==From.GetScale3D().GetAbsMax() &&
		ShapeData.Pose.GetScale3D().GetAbs().GetMin()==ShapeData.Pose.GetScale3D().GetAbsMax())
		Arm=(U.Origin-From.GetTranslation()).Size();
	return SafeFraction(D,E,Turn(First,To,Arm)*Remaining*Remaining);
}

// Work in the rest metric of the primitive. Using an absolute normal
// cutoff from world-scale mesh helpers here can discard a valid small
// face. Test its relative Gram determinant, then the three closed edges.
static FVector PrimitiveClosest(FVector A,FVector B,FVector C)
{
	const FVector E=B-A,F=C-A;
	const FVector N=E^F;
	const double D=N.SizeSquared();
	if (D>1.e-28*E.SizeSquared()*F.SizeSquared())
	{
		const double Y=(F^A)|N;
		const double Z=(A^E)|N;
		if (Y>=0. && Z>=0. && Y+Z<=D)
			return A+(Y/D)*E+(Z/D)*F;
	}
	const auto Closest=[](FVector X,FVector V)
	{
		const double L=V.SizeSquared();
		return L>0.?X+FMath::Clamp(-(X|V)/L,0.,1.)*V:X;
	};
	FVector Best=Closest(A,E);
	const FVector BC=Closest(B,C-B),CA=Closest(C,A-C);
	if (BC.SizeSquared()<Best.SizeSquared()) Best=BC;
	if (CA.SizeSquared()<Best.SizeSquared()) Best=CA;
	return Best;
}

FTouchPoint ShapePoint(const FShape& Shape,const FTransform& World,FVector P)
{
	FShape Dot; Dot.Kind=EShape::Sphere;
	return Surface::Witness(Surface::FShapeAt(Shape,World),Surface::FShapeAt(Dot,FTransform(P)),Surface::Bound(Shape));
}
FTouchPoint ShapePair(const FShape& A,const FTransform& X,const FShape& B,const FTransform& Y)
{
	return Surface::Witness(Surface::FShapeAt(A,X),Surface::FShapeAt(B,Y),Surface::Bound(A)+Surface::Bound(B));
}
static FTouchPoint BoundedTriangle(const FShape& Shape,const FTransform& World,double Radius,const FVector (&Triangle)[3],bool Distance)
{
	const Surface::FShapeAt Body(Shape,World);
	if (Body.S.Kind==EShape::Box)
	{
		// A triangle supported in the interior of a finite face has an
		// exact witness without a GJK iteration. Use reciprocal directions:
		// even a nonuniform parent scale need not leave these axes orthogonal.
		const FVector Dual[3]={Body.Y^Body.Z,Body.Z^Body.X,Body.X^Body.Y};
		const double Det=Body.X|Dual[0];
		if (FMath::Abs(Det)>1.e-30)
		for (int K=0;K<3;++K)
		{
			const double Scale=FMath::Abs(Det)*Body.S.Half[K];
			const double D=(Triangle[0]-Body.Origin)|Dual[K];
			if (FMath::Abs(D)<Scale) continue;
			const double Sign=D<0.?-1.:1.;
			const double U=Sign*((Triangle[1]-Body.Origin)|Dual[K]);
			const double V=Sign*((Triangle[2]-Body.Origin)|Dual[K]);
			if (U<Scale || V<Scale) continue;
			const int Near=FMath::Abs(D)<=FMath::Min(U,V)?0:(U<=V?1:2);
			const double Inverse=1./Dual[K].Size();
			const auto B=Triangle[Near];
			const auto N=Dual[K]*(Sign*Inverse);
			const double Gap=(FMath::Min3(FMath::Abs(D),U,V)-Scale)*Inverse;
			const auto A=B-Gap*N;
			const int I=(K+1)%3,J=(K+2)%3;
			if (FMath::Abs((A-Body.Origin)|Dual[I])<=FMath::Abs(Det)*Body.S.Half[I] &&
				FMath::Abs((A-Body.Origin)|Dual[J])<=FMath::Abs(Det)*Body.S.Half[J]) return {A,B,N,Gap};
		}
	}
	if (Body.S.Kind==EShape::Capsule && Body.CircularSection())
	{
		// A capsule is a spine plus a ball. Use the exact witness against
		// the triangle, including degenerate edges and the pierced prism.
		const FVector Span=Body.S.HalfLength*Body.Z;
		const FVector D=2.*Span,Base=Body.Origin-Span;
		const double DD=D.SizeSquared(),R=Body.S.Radius*Body.X.Size();
		FVector P[3]={Triangle[0]-Base,Triangle[1]-Base,Triangle[2]-Base};
		const FVector N=(P[1]-P[0])^(P[2]-P[0]);
		FVector U=FVector::ZeroVector,V=FVector::ZeroVector;
		const auto Closest=[&]()
		{
			double Shortest=DBL_MAX;
			const auto Test=[&](FVector A,FVector B)
			{
				const double D2=(B-A).SizeSquared();
				if (D2<Shortest) {Shortest=D2;U=A;V=B;}
			};
			Test(FVector::ZeroVector,PrimitiveClosest(P[0],P[1],P[2]));
			Test(D,D+PrimitiveClosest(P[0]-D,P[1]-D,P[2]-D));
			const double ND=N|D;
			if (ND!=0.)
			{
				const double T=(N|P[0])/ND;
				if (T>=0. && T<=1.)
				{
					const auto A=T*D;
					Test(A,A+PrimitiveClosest(P[0]-A,P[1]-A,P[2]-A));
				}
			}
			if (DD>0.)
			for (int I=0;I<3;++I)
			{
				const auto A=P[I],E=P[(I+1)%3]-A;
				Test(D*FMath::Clamp((D|A)/DD,0.,1.),A);
				const auto Cross=D^E;
				const double Det=Cross.SizeSquared();
				if (Det<=0.) continue;
				const double T=((A^E)|Cross)/Det,S=((A^D)|Cross)/Det;
				if (T>0. && T<1. && S>0. && S<1.) Test(T*D,A+S*E);
			}
			return FMath::Sqrt(Shortest);
		};
		const double Len=Closest();
		if (Len>1.e-13)
		{
			const FVector Axis=(V-U)/Len;
			return {Base+U+R*Axis,Base+V,Axis,Len-R};
		}
		// The closest face of triangle minus spine supplies the exit
		// direction. On the translated face recover both material points.
		double Largest=-DBL_MAX;
		FVector Best=FVector::ZeroVector;
		const auto Plane=[&](FVector Raw)
		{
			if (!Raw.Normalize(1.e-32)) return;
			for (const double Sign:{1.,-1.})
			{
				const auto Axis=Sign*Raw;
				const double Gap=FMath::Min3(P[0]|Axis,P[1]|Axis,P[2]|Axis)-FMath::Max(0.,D|Axis);
				if (Gap>Largest) {Largest=Gap;Best=Axis;}
			}
		};
		Plane(N);
		for (int I=0;I<3;++I) Plane(D^(P[(I+1)%3]-P[I]));
		if (Largest==-DBL_MAX)
		{
			const FVector F=D.GetSafeNormal(1.e-32,FVector::XAxisVector);
			FVector Other;
			F.FindBestAxisVectors(Best,Other);
			Largest=0.;
		}
		for (auto& X:P) X-=Best*Largest;
		Closest();
		return {Base+U+R*Best,Base+V+Largest*Best,Best,Largest-R};
	}
	if (Body.S.Kind==EShape::Sphere && (!Distance || Body.Round()))
	{
		// In the primitive's native coordinates even a scaled, rotated
		// ellipsoid is a sphere. The closest material point in that metric
		// gives an exact separating plane (not Euclidean distance) in world.
		const FVector I=Body.Y^Body.Z,J=Body.Z^Body.X,K=Body.X^Body.Y;
		const double Det=Body.X|I;
		if (FMath::Abs(Det)>1.e-30)
		{
			auto Native=[&](FVector P)
			{
				P-=Body.Origin;
				return FVector(P|I,P|J,P|K)/Det;
			};
		const FVector L=PrimitiveClosest(Native(Triangle[0]),Native(Triangle[1]),Native(Triangle[2]));
			const FVector N=((I*L.X+J*L.Y+K*L.Z)/Det).GetSafeNormal(1.e-28);
			if (!N.IsZero())
			{
				const FVector A=Body.Support(N),B=Body.Point(L);
				return {A,B,N,(B-A)|N};
			}
		}
	}
	FShape X;
	X.Kind=EShape::Convex;
	Surface::FShapeAt V(X,FTransform::Identity);
	V.FacePoints=Triangle;
	V.Origin=(Triangle[0]+Triangle[1]+Triangle[2])/3.;
	const double Size=Radius+(Triangle[1]-Triangle[0]).Size()+(Triangle[2]-Triangle[0]).Size();
	return Surface::Witness(Body,V,Size);
}
FTouchPoint FaceContact(const FScene& S,const FProxy& Rigid,const FTransform& World,const FVector (&Triangle)[3])
{
	return BoundedTriangle(Surface::Shape(S,Rigid),World,Rigid.Radius,Triangle,false);
}
FTouchPoint ShapeFace(const FShape& Shape,const FTransform& World,const FVector (&Triangle)[3])
{
	return BoundedTriangle(Shape,World,Surface::Bound(Shape),Triangle,true);
}

// Diagnostic only. Use exactly the frozen ownership regions and the represented
// primitive, including pose and scale. Dense output can be between two trials,
// so neither the sweep endpoints nor the previous manifold is a pose witness.
int FContactGeometry::SkinGap(const FScene& Scene,int Node,int Reference,FTouchPoint& Best) const
{
	if (!Skins || Node==Reference) return INDEX_NONE;
	const auto& World=Scene.Step.World;
	int Triangle=INDEX_NONE;
	TArray<FVector,TInlineAllocator<256>> Points;
	for (const FProxy& Other:Proxies)
	{
		if (Other.Node!=Reference || Other.Skin>=0 || Other.Plane) continue;
		const auto& Shape=Surface::Shape(Scene,Other);
		for (const FProxy& P:Proxies)
		{
			if (P.Node!=Node || P.Skin<0) continue;
			const auto& Patch=Skins->Patches[P.Skin];
			Points.Reset(Patch.Skin.Num());
			for (const auto& Vertex:Patch.Skin)
			{
				FVector X=FVector::ZeroVector;
				for (const auto& W:Vertex) X+=World[W.Node].TransformPosition(W.Local)*W.Weight;
				Points.Add(X);
			}
			for (const auto& Face:Patch.Region->Faces)
			{
				const auto V=Face.Vertices;
				const FVector X[]={Points[V.X],Points[V.Y],Points[V.Z]};
				const auto Hit=ShapeFace(Shape,World[Reference],X);
				if (FMath::IsFinite(Hit.Gap) && (Triangle<0 || Hit.Gap<Best.Gap))
				{
					Triangle=Face.RenderTriangle;
					Best=Hit;
				}
			}
		}
	}
	return Triangle;
}


void FContactGeometry::Skin(const FScene& Scene,int Site,TSharedPtr<const Collision::FMeshLOD> Mesh,
	TSharedPtr<const AnimationSurface::FReferenceFoldShapes> Folds,const FSurfaceLayers* Layers)
{
	if (!Skins) Skins=MakeShared<FMeshContacts>();
	Skins->Bind(Scene,Site,Mesh,Folds,*this,Layers);
}

void FTrialMotion::Build(const FScene& Scene,TConstArrayView<FTransform> Start,double H)
{
	// A reusable scene address is not an identity across trial steps.
	static std::atomic<uint64> Next{1};
	Generation=Next.fetch_add(1,std::memory_order_relaxed);
	const auto& M=Scene.Model;
	Arcs.SetNum(M.Links.Num());
	for (int I=0;I<M.Links.Num();++I)
	{
		auto& A=Arcs[I];
		A=FArc{};
		const auto& L=M.Links[I];
		A.Parent=L.Parent;
		A.Tangent=L.Tangent;
		A.Ball=L.Rotation==EJointRotation::Ball;
		A.Base=L.Rest.GetRotation()*L.Basis;
		A.Chart=L.Basis.Inverse();
		A.Scale=L.Rest.GetScale3D();
		A.P=L.Rest.GetTranslation();
		if (A.Parent<0 && L.Axes.IsEmpty())
		{
			// Prescribed frames use a linear translation and shortest slerp.
			// Frame boundaries are already in the event clock.
			const auto& End=Scene.Step.World[I];
			A.Base=Start[I].GetRotation(); A.Chart=FQuat::Identity;
			A.P=Start[I].GetTranslation(); A.DP=End.GetTranslation()-A.P;
			A.DQ=RotationLog(A.Base.Inverse()*End.GetRotation());
			A.Ball=false;
			A.Tangent=true;
		}
		else
		{
			A.Q=L.FixedTurn;
			FVector U=L.FixedSlide,V=L.FixedSlide;
			for (int J:L.Axes)
			{
				const auto& Axis=M.Axes[J];
				if (Axis.Slide)
				{
					U[Axis.Dimension]=Initial[J];
					V[Axis.Dimension]=Scene.State.Q[J];
				}
				else
				{
					A.Q[Axis.Dimension]=Initial[J];
					A.DQ[Axis.Dimension]=L.Tangent ? H*Scene.Step.Predicted[J] : Scene.State.Q[J]-Initial[J];
				}
			}
			if (L.Map>=0)
			{
				const auto& Map=M.Dependent[L.Map];
				const double Left=Map.Value(Initial),Right=Map.Value(Scene.State.Q);
				if (Map.Slide>=0) { U[Map.Slide]=Left;V[Map.Slide]=Right; }
				else { A.Q.X=Left;A.DQ.X=Right-Left; }
			}
			A.P+=A.Base.RotateVector(U);
			// Include the root translation accepted by momentum transport.
			A.DP=A.Base.RotateVector(V-U);
		}
		// Every swept sample in this chart shares the left rotation.
		// A rigid attachment or a sliding joint has no angular path at all.
		if (A.Tangent) A.StartRotation=ExpRotation(A.Q);
		if (A.DQ.IsZero())
		{
			A.StartRotation=A.Local(0.).GetRotation();
			A.ConstantRotation=true;
		}
		const auto* Parent=A.Parent<0?nullptr:&Arcs[A.Parent];
		const double Omega=Parent?Parent->Spin:0.;
		const double Gamma=Parent?Parent->AngularAccel:0.;
		const auto Scale=Parent?Start[A.Parent].GetScale3D():FVector::OneVector;
		const double R=FMath::Max((A.P*Scale).Size(),((A.P+A.DP)*Scale).Size());
		const double D=(A.DP*Scale).Size();
		const double Turn=A.Ball?FMath::Abs(A.DQ.X)+FVector(0.,A.DQ.Y,A.DQ.Z).Size():A.DQ.Size();
		A.Turn=Turn; A.Shift=D; A.Reach=R;
		A.Spin=Omega+Turn;
		// The directional derivative of the exponential Jacobian has
		// norm <= |dq|/2. The extra product bound covers swing * twist.
		A.AngularAccel=Gamma+Omega*Turn+(A.Tangent?0.:Turn*Turn);
		A.Speed=(Parent?Parent->Speed:0.)+D+Omega*R;
		A.Accel=(Parent?Parent->Accel:0.)+(Gamma+Omega*Omega)*R+2.*Omega*D;
	}
}

FString FProxy::SurfaceName(const FScene& Scene) const
{
	if (Layer>=0) return Scene.Surfaces[Layer].Id;
	return Skin<0?Scene.Model.Bodies[Body].Shapes[Id].Id:FString(TEXT("mesh"));
}
void FContactGeometry::Prepare(const FScene& Scene)
{
	for (int I=0;I<Scene.Model.Bodies.Num();++I)
	{
		const auto& Body=Scene.Model.Bodies[I];
		if (Body.MaterialNode || Replaced.Contains(I) || SharedSkin.Contains(I)) continue;
		if (!Body.Shapes.Num()) ++Partial;
		for (int J=0;J<Body.Shapes.Num();++J)
		{
			const auto& S=Body.Shapes[J];
			const int Site=Scene.Owners[I];
			const double R=Surface::Bound(S)*Scene.Step.World[Body.Bone].GetScale3D().GetAbsMax();
			if (S.Kind==EShape::Plane) Planes.Add(Proxies.Num());
			Proxies.Add({I,J,Body.Bone,Site,R,S.Kind==EShape::Plane});
		}
	}
	Enabled=Proxies.Num()>1 || (Proxies.Num() && Proxies[0].Layer>=0);
#if WITH_DEV_AUTOMATION_TESTS
	// Preserve the same material laws and accepted events. Only
	// invalidate the shortcuts across queries in a developer comparison.
	FreshSearch=FParse::Param(FCommandLine::Get(),TEXT("UaiPhysicsFreshSearch"));
#endif
	Start.Reserve(Proxies.Num());
	Bounds.Reserve(Proxies.Num());
}
void FContactGeometry::PrepareBounds(const FScene& Scene,bool Swept)
{
	Bounds.Reset();
	SupportBounds.SetNumUninitialized(Proxies.Num());
	for (int I=0;I<Proxies.Num();++I)
	{
		const auto& P=Proxies[I];
		if (P.Plane) continue;
		const double ExtraBand=Swept?0.:Extra(P.Site);
		if (P.Skin>=0)
		{
			const auto& Root=Skins->Patches[P.Skin].BVH[0];
			const auto Box=Root.Begin+Root.Finish;
			const double Margin=Swept?Path.Sag[I]:FMath::Max3(ExtraBand,SupportBand*.5,Scene.Model.Bodies[P.Body].Material.Compression.Depth);
			Bounds.Add({Box.Min-FVector(Margin),Box.Max+FVector(Margin),I});
			continue;
		}
		// Tight world-axis support intervals for rigid translation. A sphere
		// around the pivot of a wide, thin or offset shape is extremely loose.
		const auto& First=Start[I];
		const auto& Last=Scene.Step.World[P.Node];
		if (!Swept || (First.GetRotation()==Last.GetRotation() && First.GetScale3D()==Last.GetScale3D()))
		{
			const Surface::FShapeAt A(Surface::Shape(Scene,P),First);
			const auto D=Swept?Last.GetTranslation()-First.GetTranslation():FVector::ZeroVector;
			FVector Low,High;
			for (int K=0;K<3;++K)
			{
				FVector Axis=FVector::ZeroVector;
				Axis[K]=1.;
				Low[K]=A.Support(-Axis)[K]+FMath::Min(0.,D[K])-DistanceEpsilon;
				High[K]=A.Support(Axis)[K]+FMath::Max(0.,D[K])+DistanceEpsilon;
			}
			// A resting skin support can change its material vertex within
			// this interval. Expand discovery only, never the contact test.
			const double Band=!Swept && (A.S.Kind==EShape::Capsule || A.S.Kind==EShape::Sphere ||
				(Scene.Sites[P.Site].Mode==EBase::Fixed && A.S.Kind==EShape::Box)) ? SupportBand : 0.;
			SupportBounds[I]=FBox(Low,High).ExpandBy(Swept?Path.Sag[I]:FMath::Max(Band,ExtraBand));
			Bounds.Add({SupportBounds[I].Min,SupportBounds[I].Max,I});
			continue;
		}
		const auto A=Start[I].GetTranslation();
		const auto B=Swept?Scene.Step.World[P.Node].GetTranslation():A;
		const FVector R(P.Radius+DistanceEpsilon+(Swept?Path.Sag[I]:0.));
		SupportBounds[I]=FBox(A.ComponentMin(B)-R,A.ComponentMax(B)+R);
		Bounds.Add({SupportBounds[I].Min,SupportBounds[I].Max,I});
	}
}

void FContactGeometry::Pairs(const FScene& Scene,bool Swept,TFunctionRef<void(int,int)> Visit)
{
	auto Check=[&](int I,int J)
	{
		const auto& A=Proxies[I]; const auto& B=Proxies[J];
		if (A.Skin<0 && B.Skin<0)
		{
			const auto& U=Scene.Model.Links[A.Node].Path;
			const auto& V=Scene.Model.Links[B.Node].Path;
			// Identical ancestry has zero relative mobility. Adjacent mobile
			// parts and disjoint links are both still eligible.
			if (U==V && Scene.Model.Links[A.Node].Chain==Scene.Model.Links[B.Node].Chain) return;
		}
		++Candidates;
		if (Swept && Scene.Model.Blocks.Num()>1) SweptLinks.Emplace(A.Node,B.Node);
		if ((!A.Plane && J<I) || B.Plane) Swap(I,J);
		Visit(I,J);
	};
	Bounds.Sort([](const FBoxEntry& A,const FBoxEntry& B){return A.Lo.X==B.Lo.X ? A.Index<B.Index : A.Lo.X<B.Lo.X;});
	if (!Scene.Model.Sheets.IsEmpty()) for (int I=0;I<Proxies.Num();++I)
	{
		const int Layer=Proxies[I].Layer;
		if (Layer>=0 && Scene.Surfaces[Layer].SheetIndex>=0) Check(I,I);
	}
	// At low counts a linear sweep has the smaller working set.
	if (!FreshSearch && Bounds.Num()>=40)
	{
		Clock.Pairs(Bounds,Proxies.Num(),Swept?Horizon:0.,Check,Planes);
		return;
	}
	for (int I=0;I<Bounds.Num();++I)
	{
		const auto& A=Bounds[I];
		for (int J=I+1;J<Bounds.Num() && Bounds[J].Lo.X<=A.Hi.X;++J)
		{
			const auto& B=Bounds[J];
			if (A.Lo.Y<=B.Hi.Y && A.Hi.Y>=B.Lo.Y && A.Lo.Z<=B.Hi.Z && A.Hi.Z>=B.Lo.Z)
				Check(A.Index,B.Index);
		}
		for (int J:Planes) Check(J,A.Index);
	}
}

bool FProxy::FixedFrame(const FScene& Scene) const
{
	const auto& Link=Scene.Model.Links[Node];
	return Link.Chain<0 && Scene.Sites[Site].Mode==EBase::Fixed && Link.Path.IsEmpty();
}

// Certify the face once for an entire skin region. A point crossing
// the infinite supporting plane must also cross the finite box face.
// Near an edge (or under shear) use the full face/triangle narrow phase.
bool FContactGeometry::FixedFace(const FScene& Scene,int32 I,const FBox& Swept,FVector& Point,FVector& Normal) const
{
	const auto& P=Proxies[I];
	if (!P.FixedFrame(Scene)) return false;
	const auto& Shape=Surface::Shape(Scene,P);
	const Surface::FShapeAt B(Shape,Start[I]);
	if (P.Plane)
	{
		Point=B.Origin;
		Normal=B.Normal();
		return !Normal.IsZero();
	}
	if (Shape.Kind!=EShape::Box) return false;
	const FVector Directions[]={B.X,B.Y,B.Z};
	const FVector Local=Swept.GetCenter()-B.Origin,Size=Swept.GetExtent();
	int Outside=INDEX_NONE;
	for (int K=0;K<3;++K)
	{
		const double Scale=Directions[K].Size();
		if (!(Scale>1.e-12)) return false;
		const FVector Unit=Directions[K]/Scale;
		for (int J=0;J<K;++J) if (FMath::Abs(Unit|Directions[J])>1.e-13*Directions[J].Size()) return false;
		const double Center=Unit|Local,Radius=Unit.GetAbs()|Size,Half=Scale*Shape.Half[K];
		if (FMath::Abs(Center)+Radius<Half-1.e-10) continue;
		if (Outside>=0 || FMath::Abs(Center)<=Radius+1.e-10) return false;
		Outside=K;
		Normal=Center<0.?-Unit:Unit;
		Point=B.Origin+Half*Normal;
	}
	return Outside>=0;
}

bool FContactGeometry::FacesPoint(const FScene& Scene,int32 A,const FVector& P,const FVector& N) const
{
	const auto& Proxy=Proxies[A];
	if (Proxy.Plane) return true;
	const auto& Shape=Surface::Shape(Scene,Proxy);
	if (Shape.Kind!=EShape::Box) return false;
	const auto& World=Start[A];
	const FVector Q=Shape.Pose.InverseTransformPosition(World.InverseTransformPosition(P));
	const auto Body=Surface::FShapeAt(Shape,World);
	const auto D=Body.Dual(N).GetSafeNormal(1.e-30);
	for (int K=0;K<3;++K)
	{
		const int I=(K+1)%3,J=(K+2)%3;
		if (FMath::Abs(D[I])+FMath::Abs(D[J])>1.e-10 || FMath::Abs(D[K])<.99) continue;
		return FMath::Abs(Q[I])<=Shape.Half[I] && FMath::Abs(Q[J])<=Shape.Half[J] &&
			FMath::Abs(Q[K]*D[K]-Shape.Half[K])<=1.e-10*(1.+Shape.Half[K]);
	}
	return false;
}

// A declared point/line footprint is the area of its material patch,
// never a per-vertex multiplier. Polyhedral witnesses receive positive
// area coordinates with the same total and first moment as their hull.
static void AllocateArea(const FScene& Scene,const TArray<FProxy>& Objects,TArray<FTouch>& Patches)
{
	bool Any=false;
	for (const auto& C:Patches)
	{
		if (Scene.Model.Bodies[Objects[C.A].Body].Material.Compression.Active() ||
			Scene.Model.Bodies[Objects[C.B].Body].Material.Compression.Active()) { Any=true; break; }
	}
	if (!Any) return;
	TMap<FIntPoint,TArray<int>> Groups;
	for (int I=0;I<Patches.Num();++I)
	{
		const auto& C=Patches[I];
		if (C.Area>0. || C.AreaSlope>0.) continue;
		Groups.FindOrAdd({C.A,C.B}).Add(I);
	}
	for (auto& Pair:Groups)
	{
		const auto& A=Objects[Pair.Key.X];const auto& B=Objects[Pair.Key.Y];
		FPressureLaw Law;
		Law.Bind(Scene.Model.Bodies[A.Body].Material.Compression,Scene.Model.Bodies[B.Body].Material.Compression);
		if (!(Law.Stroke>0.)) continue;
		auto& Indices=Pair.Value;
		const double Limit=Law.AreaLimit();
		if (Limit>0.)
		{
			for (int I:Indices) Patches[I].CoveredArea=Patches[I].Area=Limit/Indices.Num();
			continue;
		}
		if (A.Skin>=0 || B.Skin>=0) continue;
		if (Indices.Num()==1)
		{
			auto Curvature=[&](const FProxy& O)
			{
				const auto& S=Surface::Shape(Scene,O);
				if (S.Kind==EShape::Plane || S.Kind==EShape::Box) return 0.;
				const auto Scale=Scene.Step.World[O.Node].GetScale3D().GetAbs();
				return S.Kind==EShape::Sphere && Scale.GetMax()-Scale.GetMin()<=1.e-9 && S.Radius>0.?
					1./(S.Radius*Scale.GetMax()):-1.;
			};
			const double X=Curvature(A),Y=Curvature(B);
			if (X>=0. && Y>=0. && X+Y>0.)
			{
				auto& C=Patches[Indices[0]];
				// Tangent paraboloids. Integrate the current material law
				// over their radial gap rather than charging peak pressure
				// against the entire projected cap.
				const double D=FMath::Clamp(-C.Point.Gap,FMath::Min(1.e-7,Law.Stroke),Law.Stroke);
				const auto Tip=Law.Sample(D);
				const double Rate=2.*UE_DOUBLE_PI/(X+Y);
				if (Tip.Pressure>0.) C.AreaSlope=Rate*Tip.Potential/(D*Tip.Pressure);
				C.CoveredArea=FMath::Max(0.,-C.Point.Gap)*Rate;
			}
			continue;
		}
		if (Indices.Num()<3) continue;
		FVector Origin=FVector::ZeroVector;
		for (int I:Indices) Origin+=Patches[I].Point.B;
		Origin/=Indices.Num();
		FVector X,Y;
		const FVector N=Patches[Indices[0]].Point.N;
		N.FindBestAxisVectors(X,Y);
		auto Angle=[&](int I){const auto P=Patches[I].Point.B-Origin;return FMath::Atan2(P|X,P|Y);};
		Indices.Sort([&](int I,int J){return Angle(I)<Angle(J);});
		double Center=0.;
		for (int K=0;K<Indices.Num();++K)
		{
			auto& I=Patches[Indices[K]];
			auto& J=Patches[Indices[(K+1)%Indices.Num()]];
			const double Share=FMath::Abs(((I.Point.B-Origin)^(J.Point.B-Origin))|N)/6.;
			I.Area+=Share;J.Area+=Share;Center+=Share;
		}
		for (int I:Indices) { Patches[I].Area+=Center/Indices.Num(); Patches[I].CoveredArea=Patches[I].Area; }
	}
}

// A zero-thickness intersection has two sides. Where several faces
// already cross at entry there is no incident velocity to disambiguate
// them. Construct the material contour before choosing the reaction side.
// Keep every witness, skin weight, tangent test and friction coefficient.
void FContactGeometry::OrientContours()
{
	struct FArc
	{
		int Parent=0, Count=0;
		double Sign=1., Total=0.;
		FVector Origin=FVector::ZeroVector, Area=FVector::ZeroVector;
		FVector Vote=FVector::ZeroVector, History=FVector::ZeroVector, Along=FVector::ZeroVector;
		FVector Side=FVector::ZeroVector;
		bool Ambiguous=false;
	};
	struct FEnd { FVector P; int Id; };
	TArray<FArc> Arcs;
	TArray<FEnd> Ends;
	const double Tol=DistanceEpsilon*.08;
	for (int I=0;I<Patches.Num();++I)
	{
		auto& W=Patches[I];
		if (W.Edge.IsZero()) continue;
		const FVector P=.5*(W.Point.A+W.Point.B);
		Ends.Add({P-.5*W.Edge,I}); Ends.Add({P+.5*W.Edge,I});
	}
	if (Ends.Num()<4) return;
	Arcs.SetNum(Patches.Num());
	for (int I=0;I<Arcs.Num();++I) Arcs[I].Parent=I;
	auto Root=[&](int I,double& Sign)
	{
		Sign=1.;
		while (Arcs[I].Parent!=I) { Sign*=Arcs[I].Sign; I=Arcs[I].Parent; }
		return I;
	};
	Ends.Sort([](const FEnd& A,const FEnd& B){return A.P.X!=B.P.X?A.P.X<B.P.X:A.Id<B.Id;});
	for (int K=0;K<Ends.Num();++K)
	{
		const auto& E=Ends[K];
		const auto& U=Patches[E.Id];
		for (int J=K-1;J>=0;--J)
		{
			const auto& F=Ends[J];
			if (E.P.X-F.P.X>Tol) break;
			if (F.Id==E.Id || (E.P-F.P).SizeSquared()>Tol*Tol) continue;
			const auto& V=Patches[F.Id];
			double X,Y;
			int A=Root(E.Id,X),B=Root(F.Id,Y);
			if (A==B) continue;
			const bool Direct=Contiguous(U.A,U.Face.X,V.A,V.Face.X) && Contiguous(U.B,U.Face.Y,V.B,V.Face.Y);
			if (!Direct && !(Contiguous(U.A,U.Face.X,V.B,V.Face.Y) && Contiguous(U.B,U.Face.Y,V.A,V.Face.X))) continue;
			if (A>B) Swap(A,B);
			Arcs[B].Parent=A;
			Arcs[B].Sign=Direct?X*Y:-X*Y;
		}
	}
	for (int I=0;I<Patches.Num();++I)
	{
		const auto& W=Patches[I];
		if (W.Edge.IsZero()) continue;
		double Sign;
		auto& C=Arcs[Root(I,Sign)];
		const FVector P=.5*(W.Point.A+W.Point.B);
		const double D=W.Edge.Size();
		if (!C.Count++) C.Origin=P;
		C.Total+=D;
		C.Vote+=Sign*D*W.Point.N;
		C.Area+=.5*Sign*((P-C.Origin)^W.Edge);
		C.Along+=Sign*W.Edge;
		if (const auto* N=IncidentSides.Find(FIntVector4(W.A,W.B,W.Face.X,W.Face.Y))) C.History+=Sign*D*(*N);
	}
	for (auto& C:Arcs) if (C.Count>=3)
	{
		// For an oriented closed curve the area vector is the flux
		// through either cap. For an open arc the cap is underdetermined.
		const bool Closed=C.Along.Size()<=C.Total*.015 && C.Area.Size()>1.e-3*C.Total*C.Total;
		if (Closed) C.Side=C.Area.GetSafeNormal(1.e-28);
		else if (C.Vote.Size()>.18*C.Total) C.Side=C.Vote.GetSafeNormal(1.e-24);
		if (C.Side.IsZero()) continue;
		const FVector Guide=C.History.Size()>.25*C.Total?C.History:C.Vote;
		if ((C.Side|Guide)<0.) C.Side=-C.Side;
		++MaterialContours;
	}
	for (int I=0;I<Patches.Num();++I)
	{
		const auto& W=Patches[I];
		if (W.Edge.IsZero()) continue;
		double Sign;
		auto& C=Arcs[Root(I,Sign)];
		if (Sign*(W.Point.N|C.Side)<-.05) C.Ambiguous=true;
	}
	for (int I=0;I<Patches.Num();++I)
	{
		auto& W=Patches[I];
		if (W.Edge.IsZero()) continue;
		double Sign;
		const auto& C=Arcs[Root(I,Sign)];
		if (!C.Ambiguous) continue;
		W.Point.N=Sign*C.Side;
		++OrientedWitnesses;
	}
}

void FContactGeometry::Gather(const FScene& Scene)
{
	using namespace Surface;
	Patches.Reset();
	Adjacent.Reset();
	Proximity.Reset();
	Arrival=DBL_MAX;
	if (!Enabled) return;
	Start.Reset();
	Path.Initial=Scene.State.Q;
	MaterialStart=Scene.Step.World;
	if (Skins) { Incoming=Scene.Step.Velocity; Skins->Update(Scene,false,MaterialStart); }
	for (const auto& P:Proxies) Start.Add(Scene.Step.World[P.Node]);
	PrepareBounds(Scene,false);
	Pairs(Scene,false,[&](int I,int J)
	{
		const auto& A=Proxies[I]; const auto& B=Proxies[J];
		if (A.Skin>=0 || B.Skin>=0)
		{
			if (B.Skin<0) Swap(I,J);
			Skins->Queue(I,J,Patches.Num());
			return;
		}
		FShapeAt U(Shape(Scene,A),Start[I]),V(Shape(Scene,B),Start[J]);
		++DistanceCalls;
		const auto W=Witness(U,V,A.Radius+B.Radius);
		if (W.Gap>DistanceEpsilon)
		{
			if (W.Gap<Requested(Proxies[I],Proxies[J])) Proximity.Add({I,J,W});
			return;
		}
		const int First=Patches.Num();
		Feature(U,V,W,I,J,Patches);
		++InitialContacts;
		if (Patches.Num()-First>MaxPatch) {MaxPatch=Patches.Num()-First; Largest={I,J};}
	});
	if (Skins) Skins->Collect(Scene,*this);
	if (!ResolveSites.IsEmpty()) OrientContours();
	AllocateArea(Scene,Proxies,Patches);
	if (!SampledInitial && !Input::FNativePhase::Cancelled())
	{
		SampledInitial=true;
		InitialWitnesses=Patches.Num();
		for (const auto& C:Patches) if (C.Crossing>DistanceEpsilon)
		{
			++InitialSegments;
			if (C.Crossing>LongestInitial)
			{
				LongestInitial=C.Crossing;
				InitialPair={C.A,C.B};
			}
		}
	}
	for (const auto& C:Patches)
		if (-C.Point.Gap>Depth) {Depth=-C.Point.Gap;Deepest={C.A,C.B};}
}

double FCrossing::Trial(double H) const
{
	if (Uncertain) return .5;
	if (Advance<=1.e-14 || H<=4.e-9) return Fraction;
	// D(u) = u*v0*h + u^2*(advance-v0*h), D(1)=advance.
	// Use the cancellation-safe root of D(u) = fraction*advance.
	const double Start=Initial*H,Remaining=Advance-Start;
	// Aim inside the contact band on skin, not at the opposite edge.
	const double Gap=FMath::Max(.125*Fraction*Advance,Fraction*Advance+Offset);
	const double Discriminant=Start*Start+4.*Remaining*Gap;
	if (!(Discriminant>0.)) return Fraction;
	const double V=FMath::Sqrt(Discriminant);
	const double U=Start>=0.?2.*Gap/(Start+V):(V-Start)/(2.*Remaining);
	// Make progress even when an active constraint changes branch.
	const double Estimated=FMath::Clamp(U,.125*Fraction,.5+.5*Fraction);
	return (1.-Estimated)*H>2.e-9?Estimated:Fraction;
}

FCrossing FContactGeometry::Sweep(const FScene& Scene,double H,TFunctionRef<bool(const FCrossing&)> CanCut)
{
	using namespace Surface;
	FCrossing Result;
	SweptLinks.Reset();
	if (!Enabled) return Result;
	Horizon=H;
	Path.Build(Scene,MaterialStart,H);
	if (Reuse) Reuse->Prepare(Scene,*this);
	if (Skins) Skins->Update(Scene,true,MaterialStart);
	Path.Sag.SetNumZeroed(Proxies.Num());
	for (int I=0; I<Proxies.Num(); ++I)
	{
		const auto& P=Proxies[I];
		double Rise=0.;
		if (P.Skin<0)
		{
			const auto& S=Shape(Scene,P);
			// An isotropic sphere is invariant under spin about its centre.
			const bool Round=S.Kind==EShape::Sphere && S.Pose.GetScale3D().GetAbs().AllComponentsEqual(1.e-14)
				&& Start[I].GetScale3D().GetAbs().AllComponentsEqual(1.e-14);
			const double Arm=Round ? Start[I].TransformVector(S.Pose.GetTranslation()).Size() : P.Radius;
			Rise=Path.Arcs[P.Node].Error(Arm);
		}
		else
		{
			const auto& Patch=Skins->Patches[P.Skin];
			const auto& Root=Patch.BVH[0];
			for (int K=Root.Offset; K<Root.Offset+Root.Count; ++K)
			{
				const auto& Span=Patch.Spans[K];
				const double Arm=((Span.Local.GetCenter().GetAbs()+Span.Local.GetExtent())*MaterialStart[Span.Node].GetScale3D()).Size();
				Rise=FMath::Max(Rise,Path.Arcs[Span.Node].Error(Arm));
			}
		}
		Path.Sag[I]=Rise+1.e-12;
		MaxSag=FMath::Max(MaxSag,Rise);
		RotatingPaths+=Rise>DistanceEpsilon*.125;
	}
	PrepareBounds(Scene,true);
	// Rigid pairs precede the skinned batches.
	const auto Check=[&](int I,int J)
	{
		const auto& A=Proxies[I]; const auto& B=Proxies[J];
		if (A.Skin>=0 || B.Skin>=0)
		{
			++SweepTests;
			const auto Before=Result.Fraction;
			Skins->Narrow(Scene,*this,I,J,&Result);
			if (Result.Fraction<Before && !Result.Uncertain){++Hits;FirstCross=FMath::Min(FirstCross,Result.Fraction);}
			return;
		}
		const auto& A0=Start[I]; const auto& B0=Start[J];
		const auto& A1=Scene.Step.World[A.Node]; const auto& B1=Scene.Step.World[B.Node];
		const FVector D0=B0.GetTranslation()-A0.GetTranslation();
		const FVector D1=B1.GetTranslation()-A1.GetTranslation();
		const FVector Delta=D1-D0;
		const double Arm=A.Plane ? FMath::Max(D0.Size(),D1.Size())+B.Radius+A.Radius : A.Radius;
		const double Spin=Arm*Angle(A0,A1)+B.Radius*Angle(B0,B1);
		++SweepTests;
		const auto& M0=Path.Arcs[A.Node];
		const auto& M1=Path.Arcs[B.Node];
		const double Sag=Path.Sag[I]+Path.Sag[J]+(A.Plane?M0.Error(Arm):0.);
		if (Sag>DistanceEpsilon*.0625 || M0.Spin+M1.Spin>UE_DOUBLE_PI*.5)
		{
			struct FPairSample { double T; FTouchPoint W; FTransform X,Y; };
			auto Eval=[&](double T,FPairSample& At)
			{
				At.T=T;
				At.X=T<=0.?A0:T>=1.?A1:Path.Pose(A.Node,T);
				At.Y=T<=0.?B0:T>=1.?B1:Path.Pose(B.Node,T);
				At.W=Witness(FShapeAt(Shape(Scene,A),At.X),FShapeAt(Shape(Scene,B),At.Y),A.Radius+B.Radius);
				++DistanceCalls; ++ArcProbes;
			};
			auto Gap=[&](const FPairSample& At,FVector N)
			{
				const FShapeAt U(Shape(Scene,A),At.X),V(Shape(Scene,B),At.Y);
				if (A.Plane) {const auto D=U.Normal();return D|(V.Support(-D)-U.Origin);}
				return N|(V.Support(-N)-U.Support(N));
			};
			auto Cover=[&](const FPairSample& L,const FPairSample& R)
			{
				const auto Change=[](const FTransform& P,const FTransform& Q,FVector X,FVector Y,double Angle)
				{
					return (X-P.TransformPosition(Q.InverseTransformPosition(Y))).Size()*Angle*.25;
				};
				return (R.T-L.T)*(Change(L.X,R.X,L.W.A,R.W.A,M0.Spin)+Change(L.Y,R.Y,L.W.B,R.W.B,M1.Spin));
			};
			FPairSample Left,Right,Found;
			Eval(0.,Left); Eval(1.,Right);
			const double Rate=M0.Speed+M0.Spin*Arm+M1.Speed+M1.Spin*B.Radius;
			const double Pad=A.Plane?.125*(2.*M0.Spin*Rate+M0.AngularAccel*Arm):0.;
			const auto Checkpoint=ArcProbes;
			const bool Crossed=TraceEncounter(Rate,Sag+Pad,DistanceEpsilon,Left,Right,Eval,Gap,Cover,
				[](const auto&,const auto&,double){return false;},
				[](){return Input::FNativePhase::Cancelled();},Found);
			if (ArcProbes-Checkpoint>=4096) UE_LOG(LogTemp,Display,TEXT("Rigid probes=%lld pair=%d/%d kinds=%d/%d gap=[%.10g,%.10g] duration=%.10g elapsed_angle=%.10g"),ArcProbes-Checkpoint,I,J,int(Shape(Scene,A).Kind),int(Shape(Scene,B).Kind),Left.W.Gap,Right.W.Gap,H,M0.Spin+M1.Spin);
			if (Crossed && Found.T<Result.Fraction)
			{
				Result={Found.T,I,J,false};
				Result.Direction=Found.W.N;
				FirstCross=FMath::Min(FirstCross,Found.T);
				++Hits;
			}
			return;
		}
		double T=0.;
		for (int Pass=0;Pass<48 && T<Result.Fraction;++Pass)
		{
			FShapeAt U(Shape(Scene,A),Along(A0,A1,T)),V(Shape(Scene,B),Along(B0,B1,T));
			++DistanceCalls;
			auto W=Witness(U,V,A.Radius+B.Radius);
			// The left state includes every existing contact. On approach
			// aim inside the contact band. Repeatedly stopping at the very
			// outer epsilon made a loaded, sliding feature alternate between
			// a new impact and separation on almost every clock tick.
			const double Lower=A.Plane ? W.Gap : W.N|(V.Support(-W.N)-U.Support(W.N));
			if (!A.Plane && (Pass || W.Gap>DistanceEpsilon) && W.Gap>DistanceEpsilon*.125 && Lower>1.e-12)
			{
				const auto Ua=FShapeAt(U.S,A1),Vb=FShapeAt(V.S,B1);
				const double Last=W.N|(Vb.Support(-W.N)-Ua.Support(W.N));
				const double K=(Turn(A0,A1,A.Radius)+Turn(B0,B1,B.Radius))*FMath::Square(1.-T);
				const double Safe=SafeFraction(Lower,Last,K);
				if (Safe>=1.) return;
				if (Safe>1.e-12) { T+=Safe*(1.-T); continue; }
			}
			if (W.Gap<=DistanceEpsilon)
			{
				if (Pass)
				{
					Result={T,I,J,false};
					FirstCross=FMath::Min(FirstCross,T);
					++Hits;
				}
				return;
			}
			// Speed bound along a fixed separating plane, including angular
			// reach of both bodies. Re-evaluate at each conservative advance.
			const double Closing=Spin-(W.N|Delta);
			if (!(Closing>0.)) return;
			const double Step=FMath::Max(Lower,DistanceEpsilon*.25)/Closing;
			if (T+Step>=Result.Fraction) return;
			T+=Step;
		}
		if (T<Result.Fraction) Result={T,I,J,true};
	};
	TArray<FIntPoint,TInlineAllocator<320>> Pending;
	Pairs(Scene,true,[&](int I,int J)
	{
		if (Proxies[I].Skin>=0 && Proxies[J].Skin<0) Swap(I,J);
		if (!FreshSearch && Reuse && Reuse->Reuse(I,J,*this)) return;
		// A simple stationary support is cheap to sweep and its contact
		// transfers are frequent. Do these before scheduling deforming pairs.
		// Only an already rejected trial can leave any pair unchecked.
		if (Proxies[J].Skin>=0 && Proxies[I].Skin<0 && Scene.Sites[Proxies[I].Site].Mode==EBase::Fixed &&
			(Proxies[I].Plane || Shape(Scene,Proxies[I]).Kind==EShape::Box)) Skins->Queue(I,J);
		else if (Proxies[J].Skin>=0) Pending.Emplace(I,J);
		else Check(I,J);
	});
	if (Skins)
	{
		// Each fixed support pair owns its traversal and witnesses. Reduce
		// the first-hit results in the original queue order before scheduling
		// the remaining deformable pairs for this same trial.
		Skins->Sweeps(Scene,*this,Result);
		if (!Pending.IsEmpty() && Result.A>=0 && !Result.Uncertain && CanCut(Result))
		{
			// No state, event order, or partial clearance certificate from
			// this rejected proposal can be published. Re-evaluate the new
			// time interval, including all earlier potential collisions.
			++DiscardedEarly;
			return Result;
		}
		for (const auto& Pair:Pending) Skins->Queue(Pair.X,Pair.Y);
		Skins->Sweeps(Scene,*this,Result);
	}
	if (Result.A>=0) ++FirstEvents.FindOrAdd({Result.A,Result.B});
	return Result;
}

TSharedPtr<FJsonObject> FContactGeometry::Summary(const FScene& Scene) const
{
	auto Out=MakeShared<FJsonObject>();
	if (Skins) Skins->Describe(*Out);
	if (FreshSearch) Out->SetBoolField(TEXT("fresh_search"),true);
	if (Clock.Restarts)
	{
		auto Stats=MakeShared<FJsonObject>();
		Stats->SetNumberField(TEXT("valid"),Clock.Valid);
		Stats->SetNumberField(TEXT("refits"),Clock.Expired);
		Stats->SetNumberField(TEXT("early"),Clock.Early);
		Stats->SetNumberField(TEXT("rebuilds"),Clock.Restarts);
		Stats->SetNumberField(TEXT("visits"),Clock.Visited);
		Stats->SetNumberField(TEXT("pairs"),Clock.PairTests);
		Stats->SetNumberField(TEXT("excluded"),Clock.Pruned);
		Stats->SetNumberField(TEXT("bytes"),Clock.Bytes());
		Out->SetObjectField(TEXT("pair_clock"),Stats);
	}
	Out->SetNumberField(TEXT("mesh_replaced_parts"),Replaced.Num());
	Out->SetNumberField(TEXT("shared_skin_parts"),SharedSkin.Num());
	Out->SetNumberField(TEXT("shapes"),Proxies.Num());
	Out->SetNumberField(TEXT("planes"),Planes.Num());
	Out->SetNumberField(TEXT("uncovered_parts"),Partial);
	Out->SetNumberField(TEXT("static_instances"),Scene.Scenery);
	if (!Scene.Uncovered.IsEmpty())
	{
		Out->SetNumberField(TEXT("uncovered_static"),Scene.Uncovered.Num());
		Out->SetStringField(TEXT("first_uncovered_static"),Scene.Uncovered[0]);
	}
	Out->SetNumberField(TEXT("candidate_pairs"),double(Candidates));
	Out->SetNumberField(TEXT("distance_queries"),double(DistanceCalls));
	Out->SetNumberField(TEXT("sweeps"),double(SweepTests));
	Out->SetNumberField(TEXT("crossings"),double(Hits));
	Out->SetNumberField(TEXT("early_retry_sweeps"),double(DiscardedEarly));
	Out->SetNumberField(TEXT("arc_queries"),double(ArcProbes));
	Out->SetNumberField(TEXT("nonlinear_paths"),double(RotatingPaths));
	Out->SetNumberField(TEXT("max_sag_mm"),1000.*MaxSag);
	if (Hits) Out->SetNumberField(TEXT("first_step_fraction"),FirstCross);
	Out->SetNumberField(TEXT("pairs_in_contact"),double(InitialContacts));
	Out->SetNumberField(TEXT("max_patch_points"),MaxPatch);
	auto Label=[&](int I)
	{
		const auto& Shape=Proxies[I];
		const auto& Body=Scene.Model.Bodies[Shape.Body];
		return Scene.Sites[Shape.Site].Alias+TEXT(".")+Body.Id+TEXT(".")+Shape.SurfaceName(Scene);
	};
	if (SampledInitial)
	{
		Out->SetNumberField(TEXT("initial_witnesses"),InitialWitnesses);
		Out->SetNumberField(TEXT("material_contours"),double(MaterialContours));
		Out->SetNumberField(TEXT("oriented_witnesses"),double(OrientedWitnesses));
		Out->SetNumberField(TEXT("initial_segment_witnesses"),InitialSegments);
		if (InitialSegments)
		{
			Out->SetNumberField(TEXT("longest_initial_segment_mm"),1000.*LongestInitial);
			Out->SetStringField(TEXT("initial_segment_pair"),Label(InitialPair.X)+TEXT(" / ")+Label(InitialPair.Y));
		}
	}
	if (Skins && !Skins->Queries.IsEmpty())
	{
		TArray<FIntPoint> Keys;
		Skins->Queries.GetKeys(Keys);
		Keys.Sort([&](FIntPoint A,FIntPoint B){return Skins->Queries[A]->Visited>Skins->Queries[B]->Visited;});
		auto Top=MakeShared<FJsonObject>();
		for (int K=0;K<FMath::Min(Keys.Num(),6);++K)
		{
			const auto Pair=Keys[K];
			Top->SetNumberField(Label(Pair.X)+TEXT(" / ")+Label(Pair.Y),Skins->Queries[Pair]->Visited);
		}
		Out->SetObjectField(TEXT("box_visits_by_pair"),Top);
		// Per-pair worker sums may overlap. They locate an expensive
		// material region, not an additional wall-time subtotal.
		Keys.Sort([&](FIntPoint A,FIntPoint B){return Skins->Queries[A]->JobSeconds>Skins->Queries[B]->JobSeconds;});
		TArray<TSharedPtr<FJsonValue>> Costs;
		for (int K=0;K<FMath::Min(Keys.Num(),6);++K)
		{
			const auto Pair=Keys[K];
			const auto& Query=*Skins->Queries[Pair];
			auto P=MakeShared<FJsonObject>();
			P->SetStringField(TEXT("a"),Label(Pair.X));
			P->SetStringField(TEXT("b"),Label(Pair.Y));
			P->SetNumberField(TEXT("job_ms"),Query.JobSeconds*1000.);
			P->SetNumberField(TEXT("fold_ms"),Query.FoldSeconds*1000.);
			P->SetNumberField(TEXT("tested"),double(Query.Tested));
			P->SetNumberField(TEXT("near"),double(Query.Tested-Query.Pruned));
			P->SetNumberField(TEXT("visited"),double(Query.Visited));
			P->SetNumberField(TEXT("covered"),double(Query.PriorFeatures));
			P->SetNumberField(TEXT("intersecting"),double(Query.NormalPairs));
			Costs.Add(MakeShared<FJsonValueObject>(P));
		}
		Out->SetArrayField(TEXT("surface_costs"),MoveTemp(Costs));
	}
	if (!FirstEvents.IsEmpty())
	{
		TArray<FIntPoint> Keys;
		FirstEvents.GetKeys(Keys);
		Keys.Sort([&](FIntPoint A,FIntPoint B){return FirstEvents[A]>FirstEvents[B];});
		auto Events=MakeShared<FJsonObject>();
		auto Examples=MakeShared<FJsonObject>();
		for (int K=0;K<FMath::Min(Keys.Num(),6);++K)
		{
			const auto Pair=Keys[K];
			const FString Key=Label(Pair.X)+TEXT(" / ")+Label(Pair.Y);
			Events->SetNumberField(Key,FirstEvents[Pair]);
			if (Skins)
				if (const auto* Query=Skins->Queries.Find(Pair); Query && !(*Query)->Reason.IsEmpty())
					Examples->SetStringField(Key,(*Query)->Reason);
		}
		Out->SetObjectField(TEXT("first_crossings_by_pair"),Events);
		if (!Examples->Values.IsEmpty()) Out->SetObjectField(TEXT("first_fold_reason"),Examples);
	}
	if (Largest.X>=0) Out->SetStringField(TEXT("largest_pair"),Label(Largest.X)+TEXT(" / ")+Label(Largest.Y));
	if (Deepest.X>=0)
	{
		Out->SetStringField(TEXT("deepest_pair"),Label(Deepest.X)+TEXT(" / ")+Label(Deepest.Y));
		Out->SetNumberField(TEXT("deepest_entry_mm"),Depth*1000.);
	}
	TArray<TSharedPtr<FJsonValue>> Origins;
	for (int I=0;I<Scene.Model.Bodies.Num();++I)
	{
		const auto& B=Scene.Model.Bodies[I];
		if (B.MaterialNode) continue;
		auto Entry=MakeShared<FJsonObject>();
		Entry->SetStringField(TEXT("binding"),Scene.Sites[Scene.Owners[I]].Alias);
		Entry->SetStringField(TEXT("part"),B.Id);
		Entry->SetStringField(TEXT("source"),B.Source);
		Entry->SetStringField(TEXT("surface"),Replaced.Contains(I)?TEXT("mesh"):SharedSkin.Contains(I)?TEXT("shared_mesh"):B.MeshSurface?TEXT("fallback"):TEXT("shapes"));
		Entry->SetStringField(TEXT("material"),B.Material.Source);
		Entry->SetObjectField(TEXT("coefficients"),MaterialValues(B.Material));
		Entry->SetNumberField(TEXT("shapes"),B.Shapes.Num());
		Origins.Add(MakeShared<FJsonValueObject>(Entry));
	}
	Out->SetArrayField(TEXT("coverage"),Origins);
	return Out;
}
}
