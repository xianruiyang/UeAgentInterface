#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionScanMemo.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Distance/DistSegment3Triangle3.h"
#include "HAL/PlatformTime.h"
#include "Hash/xxhash.h"
#include <limits>
namespace UE::UAI::BoneAuthoring::Collision
{
const TCHAR* FeatureName(EFeature K)
{
	switch (K)
	{
	case EFeature::Nearest: return TEXT("nearest");
	case EFeature::Touch: return TEXT("touch");
	case EFeature::Crossing: return TEXT("crossing");
	case EFeature::Coplanar: return TEXT("coplanar");
	default: return TEXT("containment");
	}
}
namespace
{
bool Round(const FRegion &R)
{
	return R.Kind == ESurface::Sphere || R.Kind == ESurface::Capsule;
}
FVector3f CenterPoint(const FVector& WorldPoint, const FVector& Origin, double& MaxErrorSquared)
{
	const FVector D = WorldPoint - Origin;
	const FVector3f P(D);
	MaxErrorSquared = FMath::Max(MaxErrorSquared, (FVector(P) - D).SizeSquared());
	return P;
}
double BoxGap(const FBox &A, const FBox &B)
{
	return (A.Min - B.Max).ComponentMax(B.Min - A.Max).ComponentMax(FVector::ZeroVector).Size();
}
FSurfacePoint Point(const FRegionPose &Side, int Face, FVector P)
{
	FSurfacePoint Out;
	Out.World = P;
	Out.LocalFace = Face;
	if (Face == INDEX_NONE)
	{
		Out.Anchors.Add({Side.Region->Id.BodyBone, Side.Component.InverseTransformPosition(P), 1.});
		return Out;
	}
	const auto &F = Side.Region->Faces[Face];
	Out.Triangle = F.RenderTriangle;
	Out.Section = F.Section;
	const auto B = AnimationSurface::FSurface::Barycentric(Side.Points[F.Vertices.X], Side.Points[F.Vertices.Y],
	                                                       Side.Points[F.Vertices.Z], P);
	// Floating point intersection endpoints can lie very slightly outside an edge.
	const FVector Positive = B.ComponentMax(FVector::ZeroVector);
	Out.Barycentric = Positive / (Positive.X + Positive.Y + Positive.Z);
	for (int K = 0; K < 3; ++K)
	{
		const auto &V = Side.Region->Vertices[F.Vertices[K]];
		Out.Vertices[K] = V.Id;
		for (const auto &Anchor : V.Anchors)
		{
			const double Weight = Out.Barycentric[K] * Anchor.Weight;
			if (Weight <= 0.)
				continue;
			auto *A = Out.Anchors.FindByPredicate([&](const FAnchor &X) { return X.Bone == Anchor.Bone; });
			if (!A)
			{
				A = &Out.Anchors.AddDefaulted_GetRef();
				A->Bone = Anchor.Bone;
			}
			A->Local += Weight * Anchor.Local;
			A->Weight += Weight;
		}
	}
	for (auto &A : Out.Anchors)
		A.Local /= A.Weight;
	if (Out.Anchors.IsEmpty())
		Out.Anchors.Add({Side.Region->Id.BodyBone, Side.Component.InverseTransformPosition(P), 1.});
	return Out;
}
FVector Spine(const FRegionPose &S, FVector P)
{
	return FMath::ClosestPointOnSegment(P, S.Ends[0], S.Ends[1]);
}
double SpineDistance(const FRegionPose &S, FVector P)
{
	return FVector::Distance(P, Spine(S, P));
}
void RoundPair(const FRegionPose &A, const FRegionPose &B, double Tol, FPairSample &Out)
{
	FVector P, Q;
	if (A.Ends[0] == A.Ends[1])
	{
		P = A.Ends[0];
		Q = Spine(B, P);
	}
	else if (B.Ends[0] == B.Ends[1])
	{
		Q = B.Ends[0];
		P = Spine(A, Q);
	}
	else
		FMath::SegmentDistToSegmentSafe(A.Ends[0], A.Ends[1], B.Ends[0], B.Ends[1], P, Q);
	const double D = FVector::Distance(P, Q), Gap = D - A.Radius - B.Radius;
	auto &W = Out.Witnesses.AddDefaulted_GetRef();
	const bool Inside =
	    FMath::Max(SpineDistance(A, B.Ends[0]), SpineDistance(A, B.Ends[1])) + B.Radius < A.Radius - Tol ||
	    FMath::Max(SpineDistance(B, A.Ends[0]), SpineDistance(B, A.Ends[1])) + A.Radius < B.Radius - Tol;
	W.Kind = Inside       ? EFeature::Containment
	         : Gap < -Tol ? EFeature::Crossing
	         : Gap <= Tol ? EFeature::Touch
	                      : EFeature::Nearest;
	FVector N;
	if (D > Tol)
	{
		N = (Q - P) / D;
		W.SeparationNormal = N;
		W.SignedGap = Gap;
	}
	else
	{
		// Select support points on the round bodies without claiming an observed separating direction.
		const auto AxisA = (A.Ends[1] - A.Ends[0]).GetSafeNormal();
		const auto AxisB = (B.Ends[1] - B.Ends[0]).GetSafeNormal();
		N = AxisA.Cross(AxisB).GetSafeNormal();
		if (N.IsNearlyZero())
		{
			const auto Axis = AxisA.IsNearlyZero() ? AxisB : AxisA;
			N = Axis.IsNearlyZero()
			        ? FVector::ForwardVector
			        : Axis.Cross(FMath::Abs(Axis.Z) < .8 ? FVector::UpVector : FVector::ForwardVector).GetSafeNormal();
		}
	}
	W.Point[0] = Point(A, INDEX_NONE, P + A.Radius * N);
	W.Point[1] = Point(B, INDEX_NONE, Q - B.Radius * N);
	W.Measure = FMath::Max(0., -Gap);
	Out.DistanceLower = FMath::Max(0., Gap - Tol);
	Out.OutsideKnown = !Inside;
}
void RoundTriangles(const FRegionPose &S, const FRegionPose &M, int SI, double Tol, FPairSample &Out)
{
	using namespace UE::Geometry;
	double Best = MAX_dbl, Angle = 0.;
	int Nearest = INDEX_NONE;
	FVector Outer, Inner;
	const FVector Center = .5 * (S.Ends[0] + S.Ends[1]);
	bool Degenerate = false;
	for (int I = 0; I < M.Region->Faces.Num(); ++I)
	{
		const auto &F = M.Region->Faces[I];
		const FTriangle3d Tri(M.Points[F.Vertices.X], M.Points[F.Vertices.Y], M.Points[F.Vertices.Z]);
		if ((Tri.V[1] - Tri.V[0]).Cross(Tri.V[2] - Tri.V[0]).IsNearlyZero())
		{
			Degenerate = true;
			continue;
		}
		const FVector A = Tri.V[0] - Center, B = Tri.V[1] - Center, C = Tri.V[2] - Center;
		if (M.Region->Kind == ESurface::RigidTriangles)
			Angle += 2. * FMath::Atan2(A.Dot(B.Cross(C)), A.Size() * B.Size() * C.Size() + A.Dot(B) * C.Size() +
			                                                  B.Dot(C) * A.Size() + C.Dot(A) * B.Size());
		const FVector Triangle[] = {Tri.V[0], Tri.V[1], Tri.V[2]};
		FVector P, Q;
		const double D = ClosestRoundAxisToTriangle(S, Triangle, P, Q);
		if (D < Best)
		{
			Best = D;
			Nearest = I;
			Outer = Q;
			Inner = P;
		}
		if (D > S.Radius + Tol)
			continue;
		auto &W = Out.Witnesses.AddDefaulted_GetRef();
		W.Kind = EFeature::Touch;
		FVector Surface = Q;
		if (D < S.Radius - Tol)
		{
			const FVector *Far = nullptr;
			for (const auto &V : Tri.V)
				if (SpineDistance(S, V) > S.Radius)
				{
					Far = &V;
					break;
				}
			if (Far)
			{
				// Along a triangle segment inside -> outside a convex capsule there is one exit.
				FVector Lo = Q, Hi = *Far;
				for (int J = 0; J < 48 && (Hi - Lo).Size() > Tol * .25; ++J)
				{
					const auto Mid = .5 * (Lo + Hi);
					if (SpineDistance(S, Mid) <= S.Radius)
						Lo = Mid;
					else
						Hi = Mid;
				}
				Surface = .5 * (Lo + Hi);
				W.Kind = EFeature::Crossing;
			}
			else
				W.Kind = EFeature::Containment;
		}
		FVector Axis = Spine(S, Surface), N = (Surface - Axis).GetSafeNormal();
		if (N.IsNearlyZero())
			N = Tri.Normal();
		W.Point[SI] = Point(S, INDEX_NONE, Axis + N * S.Radius);
		W.Point[1 - SI] = Point(M, I, Surface);
		W.Measure = FMath::Max(0., S.Radius - D);
	}
	if (Nearest == INDEX_NONE)
	{
		Out.Complete = false;
		Out.Coverage = TEXT("No nondegenerate triangle in the selected surface.");
		return;
	}
	if (Degenerate)
	{
		Out.Complete = false;
		Out.Coverage = TEXT("Degenerate posed triangles have no confirmed boundary.");
	}
	if (Out.Witnesses.IsEmpty())
	{
		const bool Inside = M.Region->ClosedSolid && !Degenerate && FMath::Abs(Angle) > 2. * UE_DOUBLE_PI;
		auto &W = Out.Witnesses.AddDefaulted_GetRef();
		W.Kind = Inside ? EFeature::Containment : EFeature::Nearest;
		const FVector N = (Outer - Inner).GetSafeNormal();
		W.Point[SI] = Point(S, INDEX_NONE, Inner + S.Radius * N);
		W.Point[1 - SI] = Point(M, Nearest, Outer);
		if (!Inside && Best > S.Radius + Tol)
		{
			W.SeparationNormal = SI == 0 ? N : -N;
			W.SignedGap = Best - S.Radius;
		}
		Out.DistanceLower = FMath::Max(0., Best - S.Radius - Tol);
		Out.OutsideKnown = !Inside;
	}
	else
	{
		Out.DistanceLower = 0.;
		// A round primitive has a known radial clearance to this two-sided triangle. Keep its actual crossing
		// point separately. Closed-solid containment cannot take the outside branch from a radial distance alone.
		if (Best > Tol && (!M.Region->ClosedSolid || FMath::Abs(Angle) < 2. * UE_DOUBLE_PI))
		{
			const FVector N = (Outer - Inner) / Best;
			auto &W = Out.Witnesses.AddDefaulted_GetRef();
			W.Kind = Best < S.Radius - Tol ? EFeature::Crossing : EFeature::Touch;
			W.Point[SI] = Point(S, INDEX_NONE, Inner + S.Radius * N);
			W.Point[1 - SI] = Point(M, Nearest, Outer);
			W.SeparationNormal = SI == 0 ? N : -N;
			W.SignedGap = Best - S.Radius;
			W.Measure = FMath::Max(0., S.Radius - Best);
		}
	}
}
} // namespace
double ClosestRoundAxisToTriangle(const FRegionPose& Round, const FVector (&Triangle)[3],
                                  FVector& OnAxis, FVector& OnTriangle)
{
	if (Round.Ends[0] == Round.Ends[1])
	{
		OnAxis = Round.Ends[0];
		OnTriangle = FMath::ClosestPointOnTriangleToPoint(OnAxis, Triangle[0], Triangle[1], Triangle[2]);
		return FVector::Distance(OnAxis, OnTriangle);
	}
	using namespace UE::Geometry;
	FDistSegment3Triangle3d Query(FSegment3d(Round.Ends[0], Round.Ends[1]),
	                             FTriangle3d(Triangle[0], Triangle[1], Triangle[2]));
	const double Distance = Query.Get();
	OnAxis = Query.SegmentClosest;
	OnTriangle = Query.TriangleClosest;
	return Distance;
}

bool FPairSample::Hit() const
{
	return Witnesses.ContainsByPredicate([](const FWitness &W) { return !W.Allowed && W.Kind != EFeature::Nearest; });
}
bool FContactFootprint::Allows(const FWitness &W, const FSurfaceId &A, const FSurfaceId &B) const
{
	const bool Reversed = Id[0] == B && Id[1] == A;
	if ((!(Id[0] == A && Id[1] == B) && !Reversed) || Radius < 0. || W.Kind == EFeature::Nearest ||
	    (SupportPlane && (W.Kind == EFeature::Crossing || W.Kind == EFeature::Containment)))
		return false;
	for (int S = 0; S < 2; ++S)
	{
		const auto &P = W.Point[S];
		if (P.Triangle != INDEX_NONE && !Triangles[Reversed ? 1 - S : S].Contains(P.Triangle))
			return false;
		if (FVector::DistSquared(Anchor, P.World) > Radius * Radius)
			return false;
	}
	if (W.Kind == EFeature::Crossing && (W.Line[1] - W.Line[0]).SizeSquared() > 0. &&
	    (FVector::Distance(Anchor, W.Line[0]) > Radius || FVector::Distance(Anchor, W.Line[1]) > Radius))
		return false;
	return W.Kind == EFeature::Touch || (AcceptedKind && *AcceptedKind == W.Kind && W.Measure <= AcceptedMeasure);
}
void FSurfacePair::RememberCrossing(double Threshold)
{
	if(!Geometry || ScanMissing || Review || !Cached.Complete ||
		!Cached.Witnesses.ContainsByPredicate([Threshold](const FWitness& W){return W.Kind==EFeature::Crossing && W.Measure>Threshold;}))return;
	const AnimationSurface::FPairFeature* Best=nullptr;
	for(const auto& Hit:ScanFeatures.Hits)
		if(!Hit.Touch && !Hit.Coplanar && !Hit.Contained && Hit.Measure>Threshold &&
			!Geometry->MayFilter(Hit.A,Hit.B) && (!Best || Hit.Measure>Best->Measure))Best=&Hit;
	if(!Best)return;
	PriorFaces={Best->A,Best->B};
	for(int S=0;S<2;++S)
	{
		const auto& V=Geometry->Face(S ? PriorFaces.Y : PriorFaces.X).Vertices;
		for(int K=0;K<3;++K)PriorTriangle[S][K]=ScanVertices[V[K]];
	}
	PriorTolerance=ScanTolerance;
	PriorCrossing=AnimationSurface::FSurface::InteriorCrossing(PriorTriangle,PriorTolerance);
}
bool FSurfacePair::ProvesCrossing(const FRegionPose& A,const FRegionPose& B,double Tol,double AcceptedGap,bool& SameVertices) const
{
	SameVertices=false;
	if(PriorFaces.X==INDEX_NONE || Source[0]!=A.Region || Source[1]!=B.Region || !Geometry)return false;
	const auto Origin=A.Bounds.GetCenter();
	const FRegionPose* Side[]={&A,&B};
	FVector3f P[2][3];
	double Error=Tol;
	bool Same=true;
	for(int S=0;S<2;++S)
	{
		const auto& V=Geometry->Face(S ? PriorFaces.Y : PriorFaces.X).Vertices;
		for(int K=0;K<3;++K)
		{
			const FIntPoint Where=VertexMap[V[K]];
			P[S][K]=FVector3f(Side[Where.X]->Points[Where.Y]-Origin);
			Same &= (P[S][K]==PriorTriangle[S][K]);
		}
		// Bound every float-centering error in this surface, as the complete scan measures both maxima.
		const auto Extent=(Side[S]->Bounds.Min-Origin).GetAbs().ComponentMax((Side[S]->Bounds.Max-Origin).GetAbs());
		Error+=Extent.Size()*std::numeric_limits<float>::epsilon()+4.*std::numeric_limits<float>::min();
	}
	SameVertices=Same;
	const double Length=Same && Tol==PriorTolerance ? PriorCrossing : AnimationSurface::FSurface::InteriorCrossing(P,Tol);
	return Length>AcceptedGap+Error;
}
bool FPreparedHandRegion::Prepare(const FRegionPose& Pose, double Tol, TFunctionRef<bool()> Cancelled,double EdgeChange)
{
	if (Revision && Revision==Pose.Revision && Tolerance==Tol && Source==Pose.Region.Get()) return true;
	Revision = 0;
	CenterError = 0.;
	const FVector Origin = Pose.Bounds.GetCenter();
	Positions.SetNumUninitialized(Pose.Points.Num());
	for (int32 V = 0; V < Positions.Num(); ++V)
	{
		if ((V & 255) == 0 && Cancelled()) return false;
		Positions[V] = CenterPoint(Pose.Points[V], Origin, CenterError);
	}
	CenterError=FMath::Sqrt(CenterError);
	if (!(EdgeChange>0. && Faces.PrepareOpen(Pose.Region->Faces,Positions,Tol,Cancelled,Pose.Region->SpatialOrder,EdgeChange)))
	{
		if (Cancelled() || !Faces.Prepare(Pose.Region->Faces,Positions,Tol,Cancelled,Pose.Region->SpatialOrder)) return false;
	}
	Source=Pose.Region.Get();
	Revision = Pose.Revision;
	Tolerance = Tol;
	return true;
}

bool FSurfacePair::ClearHandPair(const FRegionPose& A,const FRegionPose& B,double Tol,
                                 const FPreparedHandRegion& Left,const FPreparedHandRegion& Right,
                                 TFunctionRef<bool()> Cancelled) const
{
	if (!CacheHandScans || !SkipShared || Review || FoldExterior || UseMemo || !Geometry ||
	    !LeftVerticesInOrder || !A.Revision || !B.Revision || !A.Region || !B.Region ||
	    A.Region!=Source[0] || B.Region!=Source[1] || Left.Source!=A.Region.Get() || Right.Source!=B.Region.Get() ||
	    A.Region==B.Region || A.Region->ReferenceFolds || B.Region->ReferenceFolds ||
	    A.Region->Kind!=ESurface::Skin || B.Region->Kind!=ESurface::Skin ||
	    Left.Revision!=A.Revision || Right.Revision!=B.Revision || Left.Tolerance!=Tol || Right.Tolerance!=Tol ||
	    !A.Bounds.IsValid || !B.Bounds.IsValid || Cancelled()) return false;
	// Left is already in the exact pair frame. For each vertex of Right,
	// enclose both its observed region-centering error and the prospective
	// float rounding about the left origin. Aliased IDs are substituted
	// by the actual left positions in OpenCandidates. A failed bound cannot
	// answer the predicate, even when the previous pose was entirely clear.
	const FVector Origin=A.Bounds.GetCenter(),Other=B.Bounds.GetCenter();
	const double Extent=FMath::Max((B.Bounds.Min-Origin).GetAbsMax(),(B.Bounds.Max-Origin).GetAbsMax());
	if (!(Extent<std::numeric_limits<float>::max()*.25) || !FMath::IsFinite(Left.CenterError)) return false;
	const double Error=Right.CenterError+2.*std::numeric_limits<float>::epsilon()*(1.+Extent)+
		32.*std::numeric_limits<double>::epsilon()*
		(1.+Origin.GetAbsMax()+Other.GetAbsMax()+B.Bounds.Min.GetAbsMax()+B.Bounds.Max.GetAbsMax());
	if (!FMath::IsFinite(Error)) return false;
	const AnimationSurface::FSecondRegion Second{Right.Faces,Right.Positions,RightAliases,Other-Origin,Error};
	return Geometry->SeparatedOpenPredicate(Left.Positions,Left.Faces,Second,Tol,Cancelled);
}

static bool SameSurfaceIdentity(const FRegion& A,const FRegion& B)
{
	return A.Id.Asset == B.Id.Asset && A.Id.Instance == B.Id.Instance && A.Id.Shape == B.Id.Shape && A.Id.Lod == B.Id.Lod;
}
static bool SharedFoldIndex(const FRegion& A,const FRegion& B)
{
	return A.ReferenceFolds && A.ReferenceFolds==B.ReferenceFolds && SameSurfaceIdentity(A,B);
}
bool FSurfacePair::Build(const FRegion &A, const FRegion &B, FString &Why, TFunctionRef<bool()> Cancelled)
{
	VertexMap.Reset();
	RightAliases.Reset();
	FaceMap.Reset();
	Geometry.Reset();
	if (Round(A) || Round(B))
		return true;
	TArray<FVector3f> Rest;
	TArray<AnimationSurface::FFace> Faces;
	TArray<int> Topology;
	const bool Same = SameSurfaceIdentity(A,B);
	TMap<FIntPoint, int> Leaders, IdMap;
	TArray<AnimationSurface::FVertexSkin> ReviewSkin;
	TMap<TPair<int, FName>, int> ReviewBones;
	for (int S = 0; S < 2; ++S)
	{
		const auto &R = S ? B : A;
		TArray<int> Local;
		Local.Reserve(R.Vertices.Num());
		for (int V = 0; V < R.Vertices.Num(); ++V)
		{
			if ((V & 255) == 0 && Cancelled()) return false;
			const auto &X = R.Vertices[V];
			const FIntPoint Id(Same ? 0 : S, X.Id), Weld(Same ? 0 : S, X.Weld);
			if (const int *Old = IdMap.Find(Id))
			{
				if (S==1 && &A!=&B) RightAliases.Add({V,*Old});
				Local.Add(*Old);
				continue;
			}
			const int J = Rest.Add(FVector3f(X.Reference));
			Local.Add(J);
			IdMap.Add(Id, J);
			VertexMap.Add({S, V});
			if (Review)
			{
				auto &Weights = ReviewSkin.AddDefaulted_GetRef();
				Weights.Sum = X.SkinSum;
				if (X.Anchors.IsEmpty())
				{
					Weights.Sum = 1;
					Weights.Influences.Add({-1 - S, 1});
				}
				for (const auto &Anchor : X.Anchors)
				{
					TPair<int, FName> IdBone(Same ? 0 : S, Anchor.Bone);
					int *Bone = ReviewBones.Find(IdBone);
					if (!Bone)
					{
						int New = ReviewBones.Num();
						Bone = &ReviewBones.Add(IdBone, New);
					}
					Weights.Influences.Add({*Bone, uint32(FMath::RoundToInt(Anchor.Weight * Weights.Sum))});
				}
			}
			int *First = Leaders.Find(Weld);
			if (!First)
				First = &Leaders.Add(Weld, J);
			Topology.Add(*First);
		}
		if (S == 0) LeftVerticesInOrder = VertexMap.Num() == R.Vertices.Num();
		for (int I = 0; I < R.Faces.Num(); ++I)
		{
			if ((I & 255) == 0 && Cancelled()) return false;
			auto F = R.Faces[I];
			F.Bone = S;
			for (int K = 0; K < 3; ++K)
				F.Vertices[K] = Local[F.Vertices[K]];
			Faces.Add(F);
			FaceMap.Add(I);
		}
	}
	if (Faces.IsEmpty())
	{
		Why = TEXT("No triangles in the selected surface pair.");
		return false;
	}
    const auto Index=SharedFoldIndex(A,B) ? A.ReferenceFolds : nullptr;
    // The inter-request geometry memo has no native skin/PhysicsAsset identity.
    UseMemo=Memo && !Review && !Index && Memo->Bind(MemoPair,Rest,Faces,Topology,SkipShared);
    Geometry.Emplace(MoveTemp(Faces),Rest,MoveTemp(ReviewSkin),MoveTemp(Topology),true,Index);
	return true;
}
const FPairSample* FSurfacePair::Measure(const FRegionPose& A, const FRegionPose& B, FRational At, double Tol,
                                        bool Nearest, FString& Why, TFunctionRef<bool()> Cancelled,
                                        const FPreparedHandRegion* PreparedLeft, const FVector* HandPlane,
                                        const FPreparedHandRegion* PreparedRight,const AnimationSurface::FSelfTime* SharedTime)
{
	if (Cancelled()) return nullptr;
	if (!A.Region || !B.Region || !A.Revision || !B.Revision || Tol <= 0 || !FMath::IsFinite(Tol))
	{
		Why = TEXT("Two observed surface poses and a finite positive geometry precision are required.");
		return nullptr;
	}
	if (Source[0] != A.Region || Source[1] != B.Region)
	{
		Geometry.Reset();
		VertexMap.Reset();
		FaceMap.Reset();
		Source[0] = A.Region;
		Source[1] = B.Region;
		Revision[0] = Revision[1] = 0;
		Previous={};PriorFaces={INDEX_NONE,INDEX_NONE};
		HandScans.Reset();
		HandScanBytes = 0;
		ScanVertices.Reset();
		ScanTolerance = -1.;
	}
	if (Revision[0] != A.Revision || Revision[1] != B.Revision || LastTolerance != Tol || (Nearest && !AskedNearest))
	{
		// Invalidate the old revision before replacing any part of its cached result.
		Revision[0] = Revision[1] = 0;
		Cached = {};
		Cached.Id[0] = A.Region->Id;
		Cached.Id[1] = B.Region->Id;
		Cached.Bounds[0] = A.Bounds;
		Cached.Bounds[1] = B.Bounds;
		Cached.ErrorCm = Tol;
		Cached.DistanceLower = FMath::Max(0., BoxGap(A.Bounds, B.Bounds) - Tol);
		if (Round(*A.Region) && Round(*B.Region))
			RoundPair(A, B, Tol, Cached);
		else if (Nearest || *Cached.DistanceLower == 0.)
		{
			if (Round(*A.Region))
				RoundTriangles(A, B, 0, Tol, Cached);
			else if (Round(*B.Region))
				RoundTriangles(B, A, 1, Tol, Cached);
			else
			{
				if (!Geometry)
				{
					const double Begin=FPlatformTime::Seconds();
					if (!Build(*A.Region, *B.Region, Why, Cancelled))
						return nullptr;
					++Costs.Builds;
					Costs.BuildSeconds+=FPlatformTime::Seconds()-Begin;
				}
				TArray<FVector3f> P;
				P.Reserve(VertexMap.Num());
				const auto Origin = A.Bounds.GetCenter();
				double Error[2] = {};
				const FRegionPose *Side[] = {&A, &B};
				const bool Shared = PreparedLeft && LeftVerticesInOrder && PreparedLeft->Revision == A.Revision &&
				                    PreparedLeft->Tolerance == Tol;
				if (Shared)
				{
					P.Append(PreparedLeft->Positions);
				}
				for (int32 I = P.Num(); I < VertexMap.Num(); ++I)
				{
					if ((I & 255) == 0 && Cancelled()) return nullptr;
					const FIntPoint V = VertexMap[I];
					P.Add(CenterPoint(Side[V.X]->Points[V.Y], Origin, Error[V.X]));
				}
				Error[0]=Shared ? PreparedLeft->CenterError : FMath::Sqrt(Error[0]);
				Error[1]=FMath::Sqrt(Error[1]);
				Cached.ErrorCm += Error[0] + Error[1];
				auto Same=[&](const TArray<FVector3f>& Vertices,double Tolerance,bool FindNearest)
				{
					return Tolerance==Tol && FindNearest==Nearest && P.Num()==Vertices.Num() &&
						FMemory::Memcmp(P.GetData(),Vertices.GetData(),P.Num()*sizeof(FVector3f))==0;
				};
				bool SameInput=Same(ScanVertices,ScanTolerance,ScanFeatures.FindNearest);
				if(!SameInput && Same(Previous.Vertices,Previous.Tolerance,Previous.Features.FindNearest))
				{
					Swap(ScanVertices,Previous.Vertices);Swap(ScanFeatures,Previous.Features);
					Swap(ScanLocalReview,Previous.LocalReview);Swap(ScanTolerance,Previous.Tolerance);
					Swap(ScanMissing,Previous.Missing);SameInput=true;
				}
				if (!SameInput)
				{
					if(ScanTolerance>=0.)
					{
						Previous.Vertices=MoveTemp(ScanVertices);Previous.Features=MoveTemp(ScanFeatures);
						Previous.LocalReview=MoveTemp(ScanLocalReview);Previous.Tolerance=ScanTolerance;Previous.Missing=ScanMissing;
					}
					AnimationSurface::FSample F;
					ScanFeatures = {};
					ScanFeatures.FindNearest = Nearest;
					ScanFeatures.FindOutsideIfFullyExempt = FoldExterior && !Nearest;
					ScanFeatures.SkipSharedVertex = SkipShared;
					ScanFeatures.ReviewLocal = Review;
					const bool Borrowed=UseMemo && !Nearest && Memo->Find(MemoPair,At,P,Tol,ScanFeatures,ScanMissing);
					TOptional<AnimationSurface::FSecondRegion> Second;
					if (Shared && PreparedRight && !Nearest && !Review && !Borrowed && !Geometry->ClosedCount &&
					    A.Region!=B.Region && PreparedRight->Revision==B.Revision && PreparedRight->Tolerance==Tol &&
					    !PreparedLeft->Faces.Nodes.IsEmpty() && !PreparedRight->Faces.Nodes.IsEmpty())
					{
						// Every non-aliased vertex is the same double point rounded
						// about two different origins. Both maximum rounding errors
						// were measured while centering. Also enclose subtraction
						// roundoff in world coordinates, including a distant origin.
						const FVector OtherOrigin=B.Bounds.GetCenter();
						const double WorldError=32.*std::numeric_limits<double>::epsilon()*
							(1.+Origin.GetAbsMax()+OtherOrigin.GetAbsMax()+B.Bounds.Min.GetAbsMax()+B.Bounds.Max.GetAbsMax());
						Second.Emplace(AnimationSurface::FSecondRegion{PreparedRight->Faces,PreparedRight->Positions,
							RightAliases,OtherOrigin-Origin,Error[1]+PreparedRight->CenterError+WorldError});
					}
					// The oriented region objects own topology, weights and adjacency policy.
					const SIZE_T ByteBudget = (4*1024*1024)/HandReaders;
					constexpr int32 EntryLimit = 256;
					const SIZE_T Bytes = SIZE_T(P.Num())*sizeof(FVector3f);
					const bool Remember = CacheHandScans && !Second && Bytes <= ByteBudget && !Nearest && !Review && !Borrowed &&
					                      !A.Region->ReferenceFolds && !B.Region->ReferenceFolds;
					const uint64 Key = Remember ? FXxHash64::HashBuffer(P.GetData(), Bytes).Hash : 0;
					const int Match = Remember ? HandScans.IndexOfByPredicate([&](const FHandScan& Entry) {
						return Entry.Hash == Key && Entry.Tolerance == Tol && Entry.Vertices.Num() == P.Num() &&
						       FMemory::Memcmp(Entry.Vertices.GetData(), P.GetData(), Bytes) == 0;
					}) : INDEX_NONE;
					if (Match != INDEX_NONE)
					{
						auto Entry = MoveTemp(HandScans[Match]);
						HandScans.RemoveAt(Match, 1, EAllowShrinking::No);
						ScanFeatures = Entry.Features;
						HandScans.Add(MoveTemp(Entry));
						++Costs.Earlier;
					}
					const bool NeedsScan = !Borrowed && Match == INDEX_NONE;
					const auto* Prefix = Shared ? &PreparedLeft->Faces : nullptr;
					bool Separated = false;
					if (NeedsScan && !Second && HandPlane && CacheHandScans && !Nearest && !Review && !Geometry->ClosedCount &&
					    !A.Region->ReferenceFolds && !B.Region->ReferenceFolds)
					{
						++Costs.HandPlaneTests;
						const double Start = FPlatformTime::Seconds();
						Separated = Geometry->SeparatedOpenRegionBoxes(P, Tol, *HandPlane, Prefix, Cancelled);
						Costs.HandPlaneSeconds += FPlatformTime::Seconds() - Start;
						Costs.HandPlaneClears += Separated;
					}
					if (NeedsScan && !Separated) ++Costs.Scans;
					if (NeedsScan && !Separated && !Geometry->Scan(P, Tol, 0., 0, Cancelled, F, true, &ScanFeatures, Prefix,
					                                             Second ? &Second.GetValue() : nullptr,
					                                             Shared && &A==&B ? SharedTime : nullptr))
					{
						ScanTolerance = -1.;
						Why = TEXT("Surface traversal interrupted.");
						return nullptr;
					}
					ScanVertices = MoveTemp(P);
					ScanTolerance = Tol;
					if(!Borrowed)ScanMissing = F.DegenerateFaces || F.Volume.SeparatedSeams;
					if (FaceMap.IsValidIndex(F.FirstDegenerate))
						Cached.SingularFace={Geometry->Face(F.FirstDegenerate).Bone,FaceMap[F.FirstDegenerate]};
					if (Remember && NeedsScan && !ScanMissing && !Cancelled())
					{
						FHandScan Entry{Key,Tol,ScanVertices,ScanFeatures};
						const SIZE_T Size = Entry.Bytes();
						if (Size <= ByteBudget)
						{
							while (HandScans.Num() >= EntryLimit || Size + HandScanBytes > ByteBudget)
							{
								HandScanBytes -= HandScans[0].Bytes();
								HandScans.RemoveAt(0, 1, EAllowShrinking::No);
							}
							HandScans.Add(MoveTemp(Entry));
							HandScanBytes += Size;
							Costs.HistoryBytes = FMath::Max<int64>(Costs.HistoryBytes, HandScanBytes);
						}
					}
					if(UseMemo && !Nearest)Memo->Store(MemoPair,At,ScanVertices,Tol,ScanFeatures,ScanMissing);
					ScanLocalReview.Reset();
					for (const auto &Event : F.LocalEvents)
					{
						const auto &Foot = Event.Footprint;
						auto &R = ScanLocalReview.AddDefaulted_GetRef();
						R.Measured = Foot.Measured;
						R.Priority = Foot.Priority;
						for (int K = 0; K < 2; ++K)
						{
							const int S = Geometry->Face(Foot.WitnessFace[K]).Bone;
							R.LowerPercent[S] = Foot.Side[K].LowerPercent;
							R.UpperPercent[S] = Foot.Side[K].UpperPercent;
							R.VolumeUpperPercent[S] = Foot.Side[K].ShellVolumeUpperPercent;
						}
					}
				if (NeedsScan && !Separated && Prefix) Costs.PreparedFacesUsed += Prefix->Boxes.Num();
				Costs.PreparedCoverageFaces += F.PreparedCoverageFaces;
					Costs.RefitSeconds += F.RefitSeconds;
					Costs.TestedPairs += F.CandidatePairs;
					Costs.ReusedSelfLists += F.ReusedSelfLists;
					Costs.ReusedSelfBlocks += F.ReusedSelfBlocks;
					Costs.SharedOpen+=F.SharedOpen;
					Costs.SharedClears+=F.SharedClears;
					Costs.SharedSearchSeconds+=F.SharedSearchSeconds;
					if (NeedsScan && !Separated) Costs.ReusedMaterialBounds+=ScanFeatures.ReusedMaterialBounds;
					if (NeedsScan && !Separated) Costs.PointChordChecks+=ScanFeatures.PointChordChecks;
					Costs.NarrowSeconds += F.TraversalSeconds;
					Costs.NearestSeconds += F.Folds.NearestSeconds;
					Costs.NearestPatches+=F.Folds.NearestPatchPairs;
					Costs.IncompleteNearest+=!F.Folds.NearestComplete;
					if (NeedsScan && !Separated) Costs.ReusedPaths+=ScanFeatures.ReusedPaths;
					Costs.ClassifySeconds += F.FoldSeconds;
					Costs.ExteriorQueries += F.Folds.SearchedBeyondFold;
					Costs.SelfTests += A.Region == B.Region ? F.CandidatePairs : 0;
					Costs.OpenTests += Geometry->ClosedCount ? 0 : F.CandidatePairs;
					Costs.ReusedFaceBounds+=F.ReusedFaceBounds;Costs.ReusedTreeNodes+=F.ReusedTreeNodes;
					Costs.ClosestPairs += ScanFeatures.ClosestPairs;
					if(Borrowed)++Costs.ExactScanReuses;
				}
				else
					++Costs.ExactScanReuses;
				const auto &Detail = ScanFeatures;
				Cached.Folds=Detail.Folds;
				Cached.LocalReview = ScanLocalReview;
				auto Export = [&](const AnimationSurface::FPairFeature &X, EFeature Kind) {
					auto &W = Cached.Witnesses.AddDefaulted_GetRef();
					W.Kind = Kind;
					W.Measure = X.Measure;
					const int S = Geometry->Face(X.A).Bone;
					W.Point[S] = Point(*Side[S], FaceMap[X.A], X.PointA + Origin);
					W.Point[1 - S] = Point(*Side[1 - S], FaceMap[X.B], X.PointB + Origin);
					W.Line[0] = X.End0 + Origin;
					W.Line[1] = X.End1 + Origin;
					if (Kind == EFeature::Containment)
						Cached.OutsideKnown = false;
					if (Kind == EFeature::Nearest)
					{
						const FVector Delta = W.Point[1].World - W.Point[0].World;
						const double D = Delta.Size();
						Cached.DistanceLower = FMath::Max(0., D - Cached.ErrorCm);
						if (D > Cached.ErrorCm)
						{
							W.SeparationNormal = Delta / D;
							W.SignedGap = D;
						}
					}
					else
						Cached.DistanceLower = 0.;
				};
				for (const auto &X : Detail.Hits)
				{
					if ((Cached.Witnesses.Num() & 255) == 0 && Cancelled()) return nullptr;
					Export(X, X.Contained  ? EFeature::Containment
					          : X.Touch    ? EFeature::Touch
					          : X.Coplanar ? EFeature::Coplanar
					                       : EFeature::Crossing);
				}
				if (Detail.Hits.IsEmpty() && Detail.Nearest)
					Export(*Detail.Nearest, EFeature::Nearest);
				// A positive gap on another material feature cannot separate an entire pair
				// with a measured (locally admissible) crossing.
				if (Detail.Folds && Detail.Folds->RawPairs) Cached.DistanceLower=0.;
                if (Detail.Folds && !Detail.Folds->NearestComplete)
                {
                    Cached.Complete=false;
                    Cached.Coverage=TEXT("The nearest feature outside the reference fold is unresolved at geometric precision.");
                }
                if (ScanMissing)
				{
					Cached.Complete = false;
					Cached.Coverage = TEXT("Degenerate posed faces or separated welded shell seams.");
				}
			}
		}
		if (!Nearest && *Cached.DistanceLower > 0 && !Round(*A.Region) && !Round(*B.Region)) ++Costs.BoxClears;
		Revision[0] = A.Revision;
		Revision[1] = B.Revision;
		LastTolerance = Tol;
		AskedNearest = Nearest;
		++Costs.Refits;
	}
	else
		++Costs.Reuses;
	Cached.At = At;
	return &Cached;
}
bool FSurfacePair::CanStageIntersection() const
{
	// Large trees and dense witness histories stay on the serial reader, which needs no second copy.
	return Geometry && !Review && !CacheHandScans && !UseMemo && Geometry->NumFaces() <= 8192 &&
	       Cached.Witnesses.Num() <= 256 && Previous.Features.Hits.Num() <= 256 && ScanFeatures.Hits.Num() <= 256;
}
int64 FSurfacePair::WindowLaneBytes() const
{
	// Only immutable, already bound mesh pairs can be read independently.
	// Reserve for two refits, the directed broad phase, material bounds
	// and both scan slots. No mesh, world object or fold index is cloned.
	if (!Geometry || Review || CacheHandScans || UseMemo || !SkipShared || Geometry->ClosedCount ||
	    Cached.Witnesses.Num()>256 || ScanFeatures.Hits.Num()>256 || Previous.Features.Hits.Num()>256) return 0;
	const int64 Faces=Geometry->NumFaces();
	return (128ll<<10)+Faces*512+int64(VertexMap.Num())*96+FMath::Min<int64>(2048,Faces)*256;
}
AnimationSurface::FSurface* FSurfacePair::SharedSelf(const FRegionPose& Pose)
{
	if (!Geometry || !LeftVerticesInOrder || !SkipShared || Review || UseMemo || CacheHandScans ||
	    Source[0]!=Pose.Region || Source[1]!=Pose.Region || VertexMap.Num()!=Pose.Points.Num()) return nullptr;
	return &Geometry.GetValue();
}
bool FSurfacePair::CanBatchIntersection(const FRegionPose& A, const FRegionPose& B, double Tolerance) const
{
	if (UseMemo || !A.Bounds.ExpandBy(Tolerance).Intersect(B.Bounds)) return false;
	// The common immutable fold index rules out Memo->Bind in Build. A cold
	// worker owns all its topology and scan buffers, just as on a refit.
	if (!Geometry)
		return !Review && !CacheHandScans && SkipShared && A.Region && B.Region && SharedFoldIndex(*A.Region,*B.Region);
	return Source[0] == A.Region && Source[1] == B.Region &&
	       (Revision[0] != A.Revision || Revision[1] != B.Revision || LastTolerance != Tolerance);
}
bool FSurfacePair::Sample(const FRegionPose &A, const FRegionPose &B, FRational At, double Tol, bool Nearest,
                          TConstArrayView<FContactFootprint> Contacts, FPairSample &Out, FString &Why,
                          const FPreparedHandRegion* PreparedLeft)
{
	const FPairSample* Raw = Measure(A, B, At, Tol, Nearest, Why, Input::FNativePhase::Cancelled, PreparedLeft);
	if (!Raw) return false;
	Out = *Raw;
	for (auto &W : Out.Witnesses)
		W.Allowed = Contacts.ContainsByPredicate([&](const auto &C) { return C.Allows(W, Out.Id[0], Out.Id[1]); });
	return true;
}
FHandResult HandPredicate(const FGeometryConstraint &Rule, TConstArrayView<FPairSample> Pairs)
{
	FHandResult R;
	for (const auto &Pair : Pairs)
		for (const auto &W : Pair.Witnesses)
			if (W.Kind == EFeature::Crossing && !W.Allowed)
			{
				R.LongestCm = FMath::Max(R.LongestCm, W.Measure);
				if (W.Measure >= Rule.EachCm)
					++R.Count;
			}
	R.Exceeded = R.LongestCm >= Rule.SingleCm || R.Count >= Rule.Count;
	return R;
}
} // namespace UE::UAI::BoneAuthoring::Collision
