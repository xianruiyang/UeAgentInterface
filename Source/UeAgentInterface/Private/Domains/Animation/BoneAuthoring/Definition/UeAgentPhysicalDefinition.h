#pragma once
namespace UE::UAI::BoneAuthoring::Collision { struct FMeshLOD; }

#include "Domains/Animation/BoneAuthoring/Pose/UeAgentJointPose.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentSurfaceLayers.h"

class USkeletalMesh;
class FJsonObject;
namespace UE::UAI::AssetEdit { struct FIssue; }
namespace UE::UAI::BoneAuthoring { struct FCompiledSkeletonDefinition; }

namespace UE::UAI::BoneAuthoring::Dynamics
{
/** Local axes, about the centre of mass. Actual products in the upper triangle, SI throughout. */
struct FTensor
{
	FVector Diagonal = FVector::ZeroVector;
	FVector Products = FVector::ZeroVector;
	FVector Apply(const FVector& X) const
	{
		return Diagonal * X + FVector(Products.X*X.Y + Products.Y*X.Z,
			Products.X*X.X + Products.Z*X.Z, Products.Y*X.X + Products.Z*X.Y);
	}
	bool IsPhysical() const;
};

enum class EShape : uint8 { Sphere, Box, Capsule, Convex, Plane };

struct FShape
{
	FString Id;
	EShape Kind = EShape::Sphere;
	FTransform Pose = FTransform::Identity;
	FVector Half = FVector::ZeroVector;
	double Radius = 0., HalfLength = 0.;
	TArray<FVector> Points;
	TArray<int32> Faces;
	bool ContributesMass = true;
};

struct FCompression
{
	double Depth=0.,Pressure=0.,Exponent=1.,Dissipation=0.,Area=0.;
	// A zero depth represents a rigid surface. No coefficients are taken
	// from a mesh name, density or actuator setting.
	bool Active() const { return Depth>0.; }
	bool operator==(const FCompression&) const = default;
};
struct FMaterial
{
	double Static = 0., Dynamic = 0., Restitution = 0.;
	FString Source;
	// Native pair modes follow UE precedence. An explicitly authored
	// coefficient retains the physical draft's own mixing convention.
	static constexpr uint8 Authored=MAX_uint8;
	uint8 FrictionMode=Authored,RestitutionMode=Authored;
	double ImpactSpeed=-1.; // m/s, negative only for inherited legacy data
	FCompression Compression;
	double Threshold(const FMaterial& Other,double Legacy) const
	{
		const double Speed=FMath::Max(ImpactSpeed,Other.ImpactSpeed);
		return Speed<0.?Legacy:Speed;
	}
};

// Physical surface selection is independent of the optional trajectory search.
bool UsesSkin(const FJsonObject& Body);
struct FBody
{
	bool MeshSurface=false;
	bool MaterialNode=false;
	FString Id, Source;
	int32 Bone = INDEX_NONE;
	double Mass = 0.;
	FVector Center = FVector::ZeroVector;
	FTensor Inertia;
	TArray<FShape> Shapes;
	FMaterial Material;
	bool Estimated = false;
	bool VolumeMass = false;
	void ScaleMass(const FVector& S);
};

struct FStaticSample
{
	struct FPayload { int Bone; double Kilograms; FVector CenterM; };
	FString Id;
	FVector Down=FVector(0.,0.,-1.);
	TMap<int32,double> Coordinates;
	TArray<FPayload> Payloads;
};
struct FStaticAxis
{
	double Required=0.,Bound=0.,Inertia=0.,Mass=0.;
};

/** One independent scalar. Bone is an index in the exact compiled skeleton, never a mesh/track index. */
struct FCoordinate
{
	FString Id, Group;
	int32 Bone = INDEX_NONE;
	EJointComponent Component = EJointComponent::Angle;
	int32 Dimension = 0;
	double Spring = 0., Damping = 0., Rest = 0.;
	double Natural=0., Span=0.;
	bool NaturalAuthored=false,RestAuthored=false,SpanFromLimits=false;
	FString NaturalSource=TEXT("reference");
	bool IsLinear() const { return Component >= EJointComponent::SlideX && Component <= EJointComponent::SlideZ; }
	double ToSI() const { return IsLinear() ? .01 : UE_DOUBLE_PI / 180.; }
};

struct FAutomaticResponse
{
	double Settle=0.,Damping=1.,Blend=-1.;
	bool Enabled=false;
	bool operator==(const FAutomaticResponse&) const=default;
};

struct FCapacity
{
	bool Linear = false, Sized = false;
	double ResponseRadius=0.;
	double Negative = 0., Positive = 0., Usage = 1.;
	double K = 0., D = 0.;
	double HoldK = 0., HoldD = 0., MarginK = 0.;
	double LoadFraction=0.;
	FAutomaticResponse Automatic;
	bool ExplicitHold=false;
};

struct FGear { int32 Coordinate = INDEX_NONE; double Ratio = 0.; };
struct FElasticTerm
{
	FString Id;
	TArray<FGear> Gears;
	double K=0.,D=0.,Rest=0.;
};
struct FActuator
{
	FString Id, Group;
	FCapacity Profile;
	TArray<FGear> Gears;
};

struct FRegionSurface
{
	struct FInfluence {int Bone; FVector PointM; double Weight;};
	struct FCorner {TArray<FInfluence,TInlineAllocator<4>> Weights; FVector ReferenceCM;};
	struct FPatch {int SurfaceFace; FIntVector Index; FVector Bary[3]; int8 Outside=0;};
	TArray<FCorner> Corners;
	TArray<FPatch> Pieces;
	FString Version,Problem;
	FVector Center=FVector::ZeroVector,Normal=FVector::ZeroVector,Seed=FVector::ZeroVector;
	double Area=0.,Distance=0.;
	int Nearest=INDEX_NONE,Alternatives=0;
	bool Analytic=false;
};
struct FNamedRegion
{
	FString Id,Body,Shape,Seed,Section;
	int32 Bone=INDEX_NONE,Lod=INDEX_NONE;
	bool Mesh=false;
	double Radius=0.,NormalCos=-1.;
	TArray<FPlane> Planes;
	TSharedPtr<const FRegionSurface> Surface;
};

// Engineering estimates are independent of stiffness, target error and pose cost.
// They are never persisted as a measurement on the source definition.
struct FSizing
{
	double Density=1000., SupportG=2., Frequency=2., Damping=1.;
};
// Lengths in authored data are centimetres. SI internally, including
// transform translations. Binding scale belongs to the resolved owner.
struct FNamedSite
{
	FString Id,Body;
	int32 Bone=INDEX_NONE;
	FTransform Local=FTransform::Identity;
};
struct FPhysicalMember
{
	struct FAxisMap {FString Name; double Sign=1.;};
	FString Id,Site,Region;
	int32 Bone=INDEX_NONE;
	TMap<FString,FAxisMap> Axes;
};
struct FMemberSet
{
	struct FMirror {FString A,B; FVector Row[3]; double Determinant=1.;};
	TArray<FPhysicalMember> Members;
	TArray<FMirror> Mirrors;
};
struct FPostureTerm
{
	FString Id;
	struct FTerm { FString Id; double Coefficient; };
	TArray<FTerm> Terms;
	double Rest=0.,K=0.,D=0.;
};
// A spatial command represents one measured displacement. Its gain
// converts error to a wrench before distributing through the Jacobian.
struct FTaskResponse
{
	struct FGains { double K=0.,D=0.; FAutomaticResponse Automatic; };
	TOptional<FGains> Linear,Angular;
	const FGains* Find(bool Rotate) const
	{
		const auto& Value=Rotate?Angular:Linear;
		return Value.IsSet()?&Value.GetValue():nullptr;
	}
};
struct FDefinition
{
	FTaskResponse TaskResponse;
	TOptional<FSizing> Sizing;
	TSharedPtr<const FJsonObject> Projection;
	TArray<FBody> Bodies;
	TArray<FCoordinate> Coordinates;
	TArray<FActuator> Actuators;
	TArray<FElasticTerm> Elements;
	TMap<FString, int32> Index;
	TArray<TArray<int32>> ByBone;
	TArray<TArray<int32>> BodiesByBone, DrivesByCoordinate;
	TMap<FString,FNamedRegion> Regions;
	TArray<FSurfaceLayer> Layers;
	TSharedPtr<const FSurfaceLayers> LayerMap;
	TMap<FString,TArray<int32>> DriveGroups;
	TMap<FString,FNamedSite> Sites;
	TMap<FString,FMemberSet> Sets;
	TArray<FPostureTerm> Posture;
	TArray<FStaticSample> Samples;
	TSharedPtr<const FJsonObject> Provenance;
};

bool ReadLayers(const FJsonObject& Block,FDefinition& Def,AssetEdit::FIssue& Issue);
bool DescribeLayer(const FCompiledSkeletonDefinition& Tree,USkeletalMesh* Mesh,const FSurfaceLayer& Layer,FJsonObject& Out,AssetEdit::FIssue& Issue);
bool DescribeRegion(const FCompiledSkeletonDefinition& Tree, USkeletalMesh* Mesh, const FString& Name,
	FJsonObject& Out, AssetEdit::FIssue& Issue);
bool ProjectRegions(FDefinition& Def,const FCompiledSkeletonDefinition& Tree,USkeletalMesh* Mesh,
	const Collision::FMeshLOD* Surface,AssetEdit::FIssue& Issue);
bool CompileDefinition(const FJsonObject& Fields, const USkeletalMesh* Mesh,
	FCompiledSkeletonDefinition& Skeleton, AssetEdit::FIssue& Issue);
}
