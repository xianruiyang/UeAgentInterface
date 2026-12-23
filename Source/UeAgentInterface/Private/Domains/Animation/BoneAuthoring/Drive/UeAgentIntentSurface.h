#pragma once
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentContactGeometry.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneInputSnapshot.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// A feature only observes the current bodies. It never enters the contact
// table, extends a collision radius or transfers an impulse to a reference.
struct FIntentArea
{
	const FNamedRegion* Region=nullptr;
	int Base=INDEX_NONE;
	int Owner=INDEX_NONE;
	int Node=INDEX_NONE;
	const FShape* Shape=nullptr;
	bool Whole=false;
};
struct FIntentPort
{
	FIntentArea From,To;
	int Axis=INDEX_NONE,Motor=INDEX_NONE;
	int Pool=INDEX_NONE;
	const FContactGeometry* Geometry=nullptr;
};
struct FSensedPoint
{
	struct FTerm {int Axis; FVector J;};
	FVector Position=FVector::ZeroVector,Velocity=FVector::ZeroVector;
	TArray<FTerm,TInlineAllocator<24>> Columns;
	// Retain a material witness only in the opt-in derivative audit.
	struct FSample {int Node; FVector Local; double Weight;};
	TArray<FSample,TInlineAllocator<4>> Sample;
	bool Capture=false;
	const FIntentArea* Centroid=nullptr;
	FVector AtPose(TConstArrayView<FTransform> World) const;
	void Add(const FScene& Scene,int Node,FVector Point,double Weight);
	void Add(const FScene& Scene,int Base,const FRegionSurface::FCorner& Corner,double Weight);
	void Add(int Axis,const FVector& Column);
	bool Center(const FScene& Scene,const FIntentArea& Area,bool Material);
};
struct FSurfaceReading
{
	FSensedPoint P,Q;
	FVector Normal=FVector::ZeroVector;
	double Gap=0.;
	bool Signed=false;
	bool Measure(const FScene& Scene,const FIntentPort& Port,const FTransform& Site);
	static double Area(const FScene& Scene,const FIntentArea& Region);
};
// Shared exact finite-shape support and metric projection.
FTouchPoint ShapePoint(const FShape& Shape,const FTransform& World,FVector P);
FTouchPoint ShapeFace(const FShape& Shape,const FTransform& World,const FVector (&Triangle)[3]);
FTouchPoint ShapePair(const FShape& A,const FTransform& X,const FShape& B,const FTransform& Y);
} // namespace UE::UAI::BoneAuthoring::Dynamics
