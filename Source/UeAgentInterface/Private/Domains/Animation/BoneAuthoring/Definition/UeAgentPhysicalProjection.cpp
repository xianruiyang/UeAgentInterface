#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalProjection.h"

#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalBody.h"
#include "Domains/Animation/BoneAuthoring/Definition/UeAgentMassPartition.h"
#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMultibodyStep.h"
#include "Domains/Animation/BoneAuthoring/Collision/UeAgentCollisionGeometry.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Components/SkeletalMeshComponent.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "PhysicsEngine/SkeletalBodySetup.h"
#include "Engine/SkeletalMesh.h"
#include "Dom/JsonObject.h"
#include "UeAgentAssetEdit.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
bool NeedsProjection(const FJsonObject& Fields)
{
	const TSharedPtr<FJsonObject>* Block=nullptr;
	return !Fields.TryGetObjectField(TEXT("physics"),Block) || (*Block)->HasField(TEXT("sizing")) || (*Block)->HasField(TEXT("regions"));
}
namespace Projection
{
// Surface quadrature in the reference pose. Split each vertex's share by
// its actual (normalized) skin weights. Section seams with coincident
// vertices therefore do not create additional area.
struct FCell
{
	double Area=0.;
	FVector First=FVector::ZeroVector, Second=FVector::ZeroVector, Mixed=FVector::ZeroVector;
	void Add(const FVector& P,double A)
	{
		Area+=A;
		First+=P*A;
		Second+=P*P*A;
		Mixed+=FVector(P.X*P.Y,P.X*P.Z,P.Y*P.Z)*A;
	}
	double VolumeEstimate() const
	{
		// Effective isotropic solid with r^2 = area / 4pi. For thin,
		// partial or disconnected shells this is only a sizing estimate.
		return Area*FMath::Sqrt(Area/(4.*UE_DOUBLE_PI))/3.;
	}
	void Apply(FBody& Body) const
	{
		const auto C=Body.Center=First/Area;
		const FVector V=Second/Area-C*C;
		const FVector U=Mixed/Area-FVector(C.X*C.Y,C.X*C.Z,C.Y*C.Z);
		// Leave a small isotropic thickness for line/plane-like regions.
		// A uniform solid sphere's variance is r^2 / 5 per axis.
		const double Floor=Area/(4.*UE_DOUBLE_PI)*.002;
		Body.Inertia.Diagonal=Body.Mass*(FVector(V.Y+V.Z,V.X+V.Z,V.X+V.Y)+FVector(2.*Floor));
		Body.Inertia.Products=-Body.Mass*U;
		Body.Estimated=true;
		Body.MeshSurface=true;
	}
};

static void Accumulate(const Collision::FMeshLOD& M,const FCompiledSkeletonDefinition& Tree,TArray<FCell>& Cells)
{
	TArray<int> Bones;
	for (const auto& Name:M.Names)
	{
		const auto* Id=Tree.IndexByName.Find(Name);
		Bones.Add(Id?*Id:INDEX_NONE);
	}
	TArray<double> Areas;
	Areas.Init(0.,M.Reference.Num());
	for (const auto& F:M.Faces)
	{
		const auto& V=F.Vertices;
		const FVector P(M.Reference[V.X]);
		const double OneThird=((FVector(M.Reference[V.Y])-P)^(FVector(M.Reference[V.Z])-P)).Size()*(.0001/6.);
		for (int K=0;K<3;++K) Areas[V[K]]+=OneThird;
	}
	for (int I=0;I<M.Skin.Num();++I)
	{
		const auto& Skin=M.Skin[I];
		if (!Skin.Sum || !Areas.IsValidIndex(I) || Areas[I]<=0.) continue;
		for (const auto& W:Skin.Influences)
		{
			if (!W.Weight || !Bones.IsValidIndex(W.Bone) || Bones[W.Bone]<0 || !M.InverseBind.IsValidIndex(W.Bone)) continue;
			const FVector3f Local(M.InverseBind[W.Bone].TransformPosition(M.Reference[I]));
			Cells[Bones[W.Bone]].Add(FVector(Local)*.01,Areas[I]*double(W.Weight)/double(Skin.Sum));
		}
	}
}

static bool FreeAxis(const FConstraintProgram& P,int B,EJointComponent C)
{
	const auto& F=P.Skeleton.Bones[B].Frame;
	const bool Tangent=F.Rotation==EJointRotation::Orientation && C>=EJointComponent::RotX && C<=EJointComponent::RotZ;
	if (C==EJointComponent::Orientation || (!F.IsOpen(C) && !Tangent)) return false;
	const FRuleScalar Q{B,Tangent ? EJointComponent::Orientation : C};
	if (P.Derived.ContainsByPredicate([&](const auto& D){return D.Target==Q;})) return false;
	return !IsPermanentZero(P,Q);
}
}

bool IsPermanentZero(const FConstraintProgram& P,FRuleScalar Q)
{
	// Finite and time-dependent bounds remain inside the step. Only an
	// identically fixed default coordinate can be eliminated here.
	if (const auto* Users=P.IntervalRules.Find(Q))
		for (int R:*Users)
		{
			const auto& Row=P.Rules[R];
			if (Row.Group>=0 || Row.Lower<0 || Row.Upper<0) continue;
			const auto& L=P.Expressions[Row.Lower];
			const auto& H=P.Expressions[Row.Upper];
			if (L.Op==ERuleOp::Constant && H.Op==ERuleOp::Constant && L.Number==0. && H.Number==0.) return true;
		}
	return false;
}

// Convert only *permanent*, coordinate-valued, finite ranges to SI.
// A temporary clamp or a procedural coupling is not an actuator rating.
static void CompileResponseSpans(const FConstraintProgram& P,FDefinition& Definition)
{
	for (FCoordinate& Axis:Definition.Coordinates)
	{
		if (Axis.Span>0.) continue;
		const FRuleScalar Q{Axis.Bone,Axis.Component};
		double Lo=-DBL_MAX,Hi=DBL_MAX;
		auto Constant=[&](int K)
		{
			return P.Expressions.IsValidIndex(K) && P.Expressions[K].Op==ERuleOp::Constant;
		};
		auto SameAxis=[&](int K)
		{
			return P.Expressions.IsValidIndex(K) && P.Expressions[K].Op==ERuleOp::Scalar && P.Expressions[K].Scalar==Q;
		};
		if (const auto* Owners=P.IntervalRules.Find(Q))
			for (const int Id:*Owners)
			{
				const auto& Row=P.Rules[Id];
				if (Row.Group>=0 || !SameAxis(Row.Measured)) continue;
				if (Constant(Row.Lower)) Lo=FMath::Max(Lo,P.Expressions[Row.Lower].Number);
				if (Constant(Row.Upper)) Hi=FMath::Min(Hi,P.Expressions[Row.Upper].Number);
			}
		for (const auto& Row:P.Rules)
		{
			if (Row.Group>=0 || Row.Kind!=EConstraintKind::Region) continue;
			for (int K=0; K<Row.Axes.Num();++K)
			{
				if (!SameAxis(Row.Axes[K]) || !Constant(Row.Center[K]) ||
					!Constant(Row.Negative[K]) || !Constant(Row.Positive[K])) continue;
				double Origin=P.Expressions[Row.Center[K]].Number;
				Lo=FMath::Max(Lo,Origin-P.Expressions[Row.Negative[K]].Number);
				Hi=FMath::Min(Hi,Origin+P.Expressions[Row.Positive[K]].Number);
			}
		}
		if (Lo>-DBL_MAX && Hi<DBL_MAX && Hi>Lo && FMath::IsFinite(Hi-Lo))
		{
			Axis.Span=(Hi-Lo)*Axis.ToSI();
			Axis.SpanFromLimits=true;
		}
	}
}

// Resolve a missing definition without inferring forces from target values.
// Explicit physics without "sizing" is complete by declaration: in particular
// an unpowered joint in such a map must never acquire a motor here.
void SampleStaticLoad(const FCompiledSkeletonDefinition& Tree,const FDefinition& Def,
	const FStaticSample& Sample,TArray<FStaticAxis>& Out)
{
	// Evaluate the same joint chart, ancestor path and nonuniform scale as
	// a dynamic step. A load case is never an extra body in the animation.
	FModel Model;
	FState State;
	State.Reset(Def.Coordinates.Num());
	TArray<int32> Joint;
	for (int B=0;B<Tree.Bones.Num();++B)
	{
		const auto& Bone=Tree.Bones[B];
		auto Rest=Def.ByBone[B].IsEmpty()?Bone.Frame.ReferenceLocal:Bone.Frame.ZeroLocal;
		Rest.SetTranslation(.01*Rest.GetTranslation());
		const int N=Model.AddLink(Bone.Parent,Rest);
		if (Def.ByBone[B].IsEmpty()) continue;
		auto& Link=Model.Links[N];
		Link.Basis=Bone.Frame.Basis;
		Link.Rotation=Bone.Frame.Rotation;
		FJointCoordinates Ref;
		FPoseResidual Residual;
		FString Why;
		const bool Measured=ReadLocalPose(Bone.Frame,Bone.Frame.ReferenceLocal,Ref,Residual,Why);
		for (const int I:Def.ByBone[B])
		{
			const auto& C=Def.Coordinates[I];
			const int A=Model.AddAxis(N,C.IsLinear(),C.Dimension);
			Joint.Add(I);
			if (const auto* V=Sample.Coordinates.Find(I)) State.Q[A]=*V;
			else if (Measured) State.Q[A]=C.IsLinear()?Ref.Slide[C.Dimension]*.01:
				Link.Rotation==EJointRotation::Orientation?Ref.Orientation.ToRotationVector()[C.Dimension]:
					FMath::DegreesToRadians(Ref.Rotation[C.Dimension]);
		}
	}
	Model.Finalize();
	FStep Step;
	Step.Kinematics(Model,State);
	Out.Init({},Joint.Num());
	auto Add=[&](int B,FVector Local,double Mass,const FTensor& Inertia)
	{
		const auto& X=Step.World[B];
		const FVector Center=X.TransformPosition(Local);
		for (const int K:Model.Links[B].Path)
		{
			const auto& Column=Step.Columns[K];
			const FVector V=Column.At(Center);
			const FVector W=X.GetRotation().UnrotateVector(Column.Angular);
			auto& L=Out[Joint[K]];
			L.Mass+=Mass;
			L.Required-=9.80665*Mass*(Sample.Down|V);
			L.Bound+=9.80665*Mass*V.Size();
			L.Inertia+=Mass*V.SizeSquared()+(W|Inertia.Apply(W));
		}
	};
	for (const auto& Raw:Def.Bodies)
	{
		FBody Body;
		Body.Inertia=Raw.Inertia;
		Body.Mass=Raw.Mass;
		Body.VolumeMass=Raw.VolumeMass;
		Body.ScaleMass(Step.World[Raw.Bone].GetScale3D());
		Add(Raw.Bone,Raw.Center,Body.Mass,Body.Inertia);
	}
	for (const auto& Load:Sample.Payloads) Add(Load.Bone,Load.CenterM,Load.Kilograms,FTensor{});
}

bool ProjectDefinition(FConstraintProgram& P,const FJsonObject& Fields,
	const USkeletalMeshComponent* Component,USkeletalMesh* Mesh,const Collision::FMeshLOD* Surface,
	AssetEdit::FIssue& Issue)
{
	auto& Tree=P.Skeleton;
	if (Tree.Physical && !Tree.Physical->Sizing)
	{
		auto Explicit=MakeShared<FDefinition>(*Tree.Physical);
		CompileResponseSpans(P,*Explicit);
		if (!ProjectRegions(*Explicit,Tree,Mesh,Surface,Issue)) return false;
		Tree.Physical=MoveTemp(Explicit);
		return true;
	}
	const bool Legacy=!Fields.HasField(TEXT("physics"));
	auto Def=Tree.Physical?MakeShared<FDefinition>(*Tree.Physical):MakeShared<FDefinition>();
	const FSizing Options=Def->Sizing.Get(FSizing{});
	const int Count=Tree.Bones.Num();
	Def->ByBone.SetNum(Count);
	Def->BodiesByBone.SetNum(Count);
	TArray<Projection::FCell> Cells;
	Cells.SetNum(Count);
	if (Surface) Projection::Accumulate(*Surface,Tree,Cells);
	TArray<FBody> Native;
	Native.SetNum(Count);
	TArray<int> Section;
	Section.Init(INDEX_NONE,Count);
	auto Details=MakeShared<FJsonObject>();
	int Original=0,Distributed=0,Estimated=0,Unknown=0;
	const auto* Asset=Component ? Component->GetPhysicsAsset() : Mesh ? Mesh->GetPhysicsAsset() : nullptr;
	if (Asset)
		for (const auto& Setup:Asset->SkeletalBodySetups)
		{
			if (!Setup) continue;
			const auto* Bone=Tree.IndexByName.Find(Setup->BoneName);
			if (!Bone || !Def->BodiesByBone[*Bone].IsEmpty()) continue;
			FString Why;
			auto& B=Native[*Bone];
			if (ReadNativeBody(*Setup,B,Why) && B.Mass>0. && EstimateInertia(B,0.,false,false,Why))
			{
				Section[*Bone]=*Bone;
				++Original;
			}
			else { ++Unknown;B=FBody(); }
		}
	// Allocate each measured mass only once, including to the small
	// articulated regions sharing that body. An explicit body replaces
	// its own part, it is not duplicated in the fallback partition.
	TArray<double> Totals;
	Totals.Init(0.,Count);
	for (int I=0;I<Count;++I)
	{
		const int Parent=Tree.Bones[I].Parent;
		if (Section[I]<0 && Parent>=0) Section[I]=Section[Parent];
		if (Section[I]>=0) Totals[Section[I]]+=Cells[I].VolumeEstimate();
	}
	auto Failure=[&](const FString& Why)
	{
		Issue={TEXT("animation_physics_source"),Why,{TEXT("physics"),TEXT("bodies")}};
		Issue.File=TEXT("skeleton-definition.hjson");
		return false;
	};
	// Reconcile estimated shapes with the measured body's moments in
	// reference component space. A poor fit stays an explicit estimate.
	TArray<double> Split;
	Split.Init(-1.,Count);
	TArray<FTransform> Local,Reference;
	for (const auto& B:Tree.Bones) Local.Add(B.Frame.ReferenceLocal);
	FString BasisError;
	if (!Tree.BuildComponentPose(Local,Reference,BasisError)) return Failure(BasisError);
	for (auto& T:Reference) T.ScaleTranslation(.01);
	TArray<TArray<int32>> Groups;Groups.SetNum(Count);
	for (int I=0;I<Count;++I) if (Section[I]>=0 && Cells[I].Area>0.)
		Groups[Section[I]].Add(I);
	TArray<TSharedPtr<FJsonValue>> Reports;
	for (int S=0;S<Count;++S)
	{
		const auto& Group=Groups[S];
		if (Group.IsEmpty() || (Group.Num()==1 && S==Group[0])) continue;
		Partition::FIntegral TotalMoment;
		TotalMoment.Add(Native[S],Reference[S]);
		TArray<Partition::FIntegral> Samples;
		for (int I:Group)
		{
			FBody Piece;
			Piece.Mass=Cells[I].VolumeEstimate();
			Cells[I].Apply(Piece);
			Samples.AddDefaulted_GetRef().Add(Piece,Reference[I]);
		}
		const auto Fit=Partition::Fit(TotalMoment,Samples);
		const bool Partial=Group.ContainsByPredicate([&](int I){return !Def->BodiesByBone[I].IsEmpty();});
		const bool UseFit=!Partial && Fit.Resolved;
		if (UseFit)
			for (int K=0;K<Group.Num();++K) Split[Group[K]]=Fit.Fraction[K];
		auto V=MakeShared<FJsonObject>();
		V->SetStringField(TEXT("source"),Tree.Bones[S].Frame.Name.ToString());
		V->SetStringField(TEXT("basis"),TEXT("skin_area_estimate"));
		V->SetNumberField(TEXT("regions"),Group.Num());
		V->SetNumberField(TEXT("prior_error"),Fit.Original);
		V->SetNumberField(TEXT("fit_error"),Fit.Residual);
		V->SetNumberField(TEXT("kkt_error"),Fit.KKTErr);
		V->SetBoolField(TEXT("measured_moments_matched"),UseFit);
		if (Partial) V->SetBoolField(TEXT("explicit_region_replaced"),true);
		Reports.Add(MakeShared<FJsonValueObject>(V));
	}
	if (!Reports.IsEmpty()) Details->SetArrayField(TEXT("mass_distribution"),MoveTemp(Reports));
	for (int I=0;I<Count;++I)
	{
		const auto& Bone=Tree.Bones[I];
		if (!Def->BodiesByBone[I].IsEmpty()) continue;
		const auto& C=Cells[I];
		const int Source=Section[I];
		const bool HaveSource=Source>=0;
		if (C.Area<=0. && !(HaveSource && I==Source && Totals[I]<=0.)) continue;
		FBody B;
		if (HaveSource && I==Source && C.VolumeEstimate()==Totals[I])
		{
			B=MoveTemp(Native[I]);
			// The native body supplies inertia even on a bone with no dominant
			// faces in this LOD. Its ragdoll shape only substitutes for geometry
			// if the selected skin cannot cover the binding.
			B.MeshSurface=Surface!=nullptr;
		}
		else
		{
			if (HaveSource)
			{
				const auto& Orig=Native[Source];
				B.Material=Orig.Material;
				B.Source=Orig.Source+(Split[I]>0.?TEXT(":fitted_skin_partition"):TEXT(":skin_partition"));
				B.Mass=Orig.Mass*(Split[I]>0.?Split[I]:C.VolumeEstimate()/Totals[Source]);
				++Distributed;
			}
			else
			{
				B.Source=TEXT("estimated:reference_area");
				B.Material.Source=TEXT("unknown_frictionless");
				B.Mass=Options.Density*C.VolumeEstimate();
				B.VolumeMass=true;
				++Estimated;
			}
			C.Apply(B);
		}
		if (!FMath::IsFinite(B.Mass) || !B.Inertia.IsPhysical())
			return Failure(TEXT("Insufficient mass or inertia precision for ")+Bone.Frame.Name.ToString()+TEXT(". Supply measured values on that body."));
		B.Id=TEXT("skin.")+Bone.Frame.Name.ToString();
		B.Bone=I;
		Def->BodiesByBone[I].Add(Def->Bodies.Add(MoveTemp(B)));
	}
	if (Def->Bodies.IsEmpty()) return Failure(TEXT("No observed body or weighted surface for this mesh. Supply mass, centre and inertia in physics.bodies."));
	TArray<double> Mass;
	Mass.Init(0.,Count);
	double Total=0.;
	for (const auto& Body:Def->Bodies)
	{
		Total+=Body.Mass;
		for (int I=Body.Bone;I>=0;I=Tree.Bones[I].Parent) Mass[I]+=Body.Mass;
	}
	const int FirstInferred=Def->Coordinates.Num();
	const TSharedPtr<FJsonObject>* Mapping=nullptr;
	Fields.TryGetObjectField(TEXT("bones"),Mapping);
	const int Prior=Def->Actuators.Num();
	int Unsupported=0;
	auto Unmapped=MakeShared<FJsonObject>();
	for (int B=0;B<Count;++B)
	{
		const auto& Bone=Tree.Bones[B];
		const auto& F=Bone.Frame;
		const TSharedPtr<FJsonObject>* Row=nullptr;
		// An unspecified reference quaternion, virtual marker, and a
		// whole-tree root frame are not three new actuators.
		if (!Mapping || !(*Mapping)->TryGetObjectField(F.Name.ToString(),Row)) continue;
		const bool Independent=Mass[B]>0. && Bone.Parent>=0 && Mass[B]<Total*(1.-1.e-12);
		for (int K=0;K<int(EJointComponent::ScaleX);++K)
		{
			const auto Kind=EJointComponent(K);
			if (Kind<EJointComponent::SlideX && !(*Row)->HasField(TEXT("rotation"))) continue;
			if (!Projection::FreeAxis(P,B,Kind)) continue;
			if (Def->ByBone[B].ContainsByPredicate([&](int I){return Def->Coordinates[I].Component==Kind;})) continue;
			if (!Independent)
			{
				++Unsupported;
				// Zero subtree inertia and an unsupported floating base are
				// different modelling decisions. Neither is a missing motor
				// that can be supplied by a force at the observation point.
				const FString Key=F.Name.ToString()+TEXT(".")+ComponentName(Kind).ToString();
				Unmapped->SetStringField(Key,Mass[B]>0.?TEXT("no_reaction_body"):TEXT("massless_branch"));
				continue;
			}
			FCoordinate C;
			C.Id=F.Name.ToString()+TEXT(".")+ComponentName(Kind).ToString();
			C.Bone=B;
			C.Component=Kind;
			if (C.IsLinear()) C.Dimension=K-int(EJointComponent::SlideX);
			else if (Kind>=EJointComponent::RotX) C.Dimension=K-int(EJointComponent::RotX);
			else if (Kind>=EJointComponent::Twist) C.Dimension=K-int(EJointComponent::Twist);
			FJointCoordinates Ref;
			FPoseResidual Residual;
			FString Why;
			if (ReadLocalPose(F,F.ReferenceLocal,Ref,Residual,Why))
				C.Natural=C.IsLinear()?Ref.Slide[C.Dimension]*.01:
					F.Rotation==EJointRotation::Orientation?Ref.Orientation.ToRotationVector()[C.Dimension]:
					FMath::DegreesToRadians(Ref.Rotation[C.Dimension]);
			else C.NaturalSource=TEXT("unknown");
			const int J=Def->Coordinates.Add(C);
			Def->Index.Add(C.Id,J);
			Def->ByBone[B].Add(J);
			Def->DrivesByCoordinate.AddDefaulted();
		}
	}
	if (Options.SupportG>0. && FirstInferred<Def->Coordinates.Num())
	{
		TArray<FStaticAxis> Sample,Peak;
		SampleStaticLoad(Tree,*Def,FStaticSample{},Peak);
		for (const auto& Entry:Def->Samples)
		{
			SampleStaticLoad(Tree,*Def,Entry,Sample);
			for (int I=FirstInferred;I<Peak.Num();++I)
			{
				auto& A=Peak[I];
				const auto& X=Sample[I];
				A.Bound=FMath::Max(A.Bound,X.Bound);
				A.Inertia=FMath::Max(A.Inertia,X.Inertia);
				A.Mass=FMath::Max(A.Mass,X.Mass);
			}
		}
		const double W=2.*UE_DOUBLE_PI*Options.Frequency;
		for (int J=FirstInferred;J<Def->Coordinates.Num();++J)
		{
			const auto& C=Def->Coordinates[J];
			const auto& Load=Peak[J];
			if (!(Load.Bound>0. && Load.Inertia>0. && Load.Mass>0.))
			{
				++Unsupported;
				Unmapped->SetStringField(C.Id,TEXT("static_load_undetermined"));
				continue;
			}
			FActuator A;
			A.Id=C.Id;
			A.Gears.Add({J,1.});
			auto& D=A.Profile;
			D.Linear=C.IsLinear();
			D.Positive=D.Negative=Options.SupportG*Load.Bound;
			D.K=Load.Inertia*W*W;
			D.D=Load.Inertia*2.*Options.Damping*W;
			D.HoldK=D.MarginK=D.K;
			D.HoldD=D.D;
			D.Sized=true;
			D.ResponseRadius=D.Linear?0.:FMath::Sqrt(Load.Inertia/Load.Mass);
			if (!FMath::IsFinite(D.Positive+D.K+D.D)) return Failure(TEXT("Projected capacity exceeds finite SI range at ")+C.Id);
			Def->DrivesByCoordinate[J].Add(Def->Actuators.Add(MoveTemp(A)));
		}
		Details->SetStringField(TEXT("sizing_method"),TEXT("sampled_static_bound"));
		Details->SetNumberField(TEXT("reference_and_cases"),Def->Samples.Num()+1);
	}
	Details->SetStringField(TEXT("source"),Legacy?TEXT("legacy_unmeasured_estimate"):TEXT("sizing"));
	Details->SetNumberField(TEXT("native_bodies"),Original);
	Details->SetNumberField(TEXT("partitioned_regions"),Distributed);
	Details->SetNumberField(TEXT("estimated_regions"),Estimated);
	Details->SetNumberField(TEXT("unresolved_native"),Unknown);
	Details->SetNumberField(TEXT("unmapped_axes"),Unsupported);
	if (Unsupported) Details->SetObjectField(TEXT("unmapped"),Unmapped);
	Details->SetNumberField(TEXT("mass_kg"),Total);
	Details->SetNumberField(TEXT("density_kg_m3"),Options.Density);
	Details->SetNumberField(TEXT("support_g"),Options.SupportG);
	Details->SetNumberField(TEXT("frequency_hz"),Options.Frequency);
	Details->SetNumberField(TEXT("damping_ratio"),Options.Damping);
	Details->SetNumberField(TEXT("estimated_motors"),Def->Actuators.Num()-Prior);
	Def->Projection=Details;
	CompileResponseSpans(P,*Def);
	if (!ProjectRegions(*Def,Tree,Mesh,Surface,Issue)) return false;
	Tree.Physical=Def;
	return true;
}
}
