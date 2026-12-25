#include "Domains/Animation/BoneAuthoring/Definition/UeAgentPhysicalBody.h"
#include "UeAgentJsonFields.h"

#include "PhysicsEngine/BodySetup.h"
#include "Dom/JsonObject.h"
#include "PhysicalMaterials/PhysicalMaterial.h"
#include "PhysicsSettingsCore.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
void ReadMaterial(const UPhysicalMaterial& Native,FMaterial& Out)
{
	Out.Dynamic=FMath::Max(0.,double(Native.Friction));
	Out.Static=FMath::Max(Out.Dynamic,double(Native.StaticFriction));
	Out.Restitution=FMath::Clamp(double(Native.Restitution),0.,1.);
	const auto* Settings=UPhysicsSettingsCore::Get();
	Out.FrictionMode=(Native.bOverrideFrictionCombineMode?Native.FrictionCombineMode:Settings->FrictionCombineMode).GetValue();
	Out.RestitutionMode=(Native.bOverrideRestitutionCombineMode?Native.RestitutionCombineMode:Settings->RestitutionCombineMode).GetValue();
	Out.Source=Native.GetPathName();
}

bool ReadNativeBody(const UBodySetup& Setup,FBody& Out,FString& Why)
{
	const auto& G=Setup.AggGeom;
	auto Add=[&](const auto& Native,EShape Type)
	{
		FShape S;
		S.ContributesMass=Native.GetContributeToMass();
		S.Id=FString::FromInt(Out.Shapes.Num());
		S.Pose=Native.GetTransform();
		S.Pose.SetTranslation(S.Pose.GetTranslation()*.01);
		S.Kind=Type;
		return S;
	};
	for (const auto& E:G.SphereElems)
	{
		auto S=Add(E,EShape::Sphere);
		S.Radius=.01*E.Radius;
		Out.Shapes.Add(MoveTemp(S));
	}
	for (const auto& E:G.BoxElems)
	{
		auto S=Add(E,EShape::Box);
		S.Half=.005*FVector(E.X,E.Y,E.Z);
		Out.Shapes.Add(MoveTemp(S));
	}
	for (const auto& E:G.SphylElems)
	{
		auto S=Add(E,EShape::Capsule);
		S.Radius=.01*E.Radius;
		S.HalfLength=.005*E.Length;
		Out.Shapes.Add(MoveTemp(S));
	}
	for (const auto& E:G.ConvexElems)
	{
		auto S=Add(E,EShape::Convex);
		for (auto P:E.VertexData) S.Points.Add(P*S.Pose.GetScale3D()*.01);
		S.Pose.SetScale3D(FVector::OneVector);
		S.Faces=E.IndexData;
		Out.Shapes.Add(MoveTemp(S));
	}
	if (Out.Shapes.Num()!=G.GetElementCount())
	{
		Why=TEXT("The native body includes an unsupported shape. Select explicit calibrated shapes for this participant.");
		return false;
	}
	Out.Mass=Setup.CalculateMass();
	Out.Source=Setup.GetPathName();
	if (auto* Material=Setup.GetPhysMaterial()) ReadMaterial(*Material,Out.Material);
	return true;
}

namespace BodyIntegral
{
// Integrate volume, first moment and second moments. Translation uses parallel axes.
// All shapes on a compound are additive, matching the calibration model (no hidden subtraction).
struct FMoments
{
	double Volume=0.;
	FVector MeanSum=FVector::ZeroVector, Diagonal=FVector::ZeroVector, Products=FVector::ZeroVector;
	void Outer(const FVector& P,double M)
	{
		Diagonal+=P*P*M;
		Products+=FVector(P.X*P.Y,P.X*P.Z,P.Y*P.Z)*M;
	}
	void Primitive(const FTransform& T,double V,FVector MeanSquare)
	{
		Volume+=V;
		MeanSum+=T.GetTranslation()*V;
		Outer(T.GetTranslation(),V);
		for (int I=0; I<3; ++I)
		{
			FVector E=FVector::ZeroVector;
			E[I]=1.;
			Outer(T.GetRotation().RotateVector(E),V*MeanSquare[I]);
		}
	}
	bool Accumulate(const FShape& S)
	{
		if (!S.ContributesMass) return true;
		const double R=S.Radius, R2=R*R, L=S.HalfLength;
		if (S.Kind==EShape::Box)
		{
			if (S.Half.GetMin()<=0.) return false;
			Primitive(S.Pose,8.*S.Half.X*S.Half.Y*S.Half.Z,S.Half*S.Half/3.);
		}
		else if (S.Kind==EShape::Sphere || S.Kind==EShape::Capsule)
		{
			if (R<=0. || L<0.) return false;
			Primitive(S.Pose,4.*UE_DOUBLE_PI*R2*R/3.,FVector(R2/5.,R2/5.,R2/5.+.75*L*R+L*L));
			if (L>0.) Primitive(S.Pose,2.*UE_DOUBLE_PI*R2*L,FVector(R2/4.,R2/4.,L*L/3.));
		}
		else if (S.Kind==EShape::Convex)
		{
			if (S.Points.Num()<4 || S.Faces.Num()<12 || S.Faces.Num()%3) return false;
			FVector Mean(0.);
			for (auto P:S.Points) Mean+=P;
			const FVector O=S.Pose.TransformPosition(Mean/double(S.Points.Num()));
			for (int I=0; I<S.Faces.Num(); I+=3)
			{
				FVector V[3];
				for (int K=0; K<3; ++K)
				{
					if (!S.Points.IsValidIndex(S.Faces[I+K])) return false;
					V[K]=S.Pose.TransformPosition(S.Points[S.Faces[I+K]]);
				}
				const double Weight=FMath::Abs((V[0]-O)|((V[1]-O)^(V[2]-O)))/6.;
				const FVector Sum=V[0]+V[1]+V[2]+O;
				Volume+=Weight;
				MeanSum+=Sum*(Weight*.25);
				for (auto P : {O,V[0],V[1],V[2],Sum}) Outer(P,Weight*.05);
			}
		}
		else return false;
		return true;
	}
};
}
bool EstimateInertia(FBody& B,double Density,bool GivenCenter,bool GivenInertia,FString& Why)
{
	if (B.Mass>0. && GivenCenter && GivenInertia) return true;
	BodyIntegral::FMoments A;
	for (const auto& S:B.Shapes)
		if (!A.Accumulate(S))
		{
			Why=TEXT("Incomplete shape data for mass integration. Provide the measured COM and inertia or a closed solid.");
			return false;
		}
	if (!(A.Volume>0.))
	{
		Why=TEXT("No volume to estimate inertia. Supply mass_kg, com_cm and inertia_kg_m2 or a measured solid.");
		return false;
	}
	if (!(B.Mass>0.) && Density>0.) B.Mass=Density*A.Volume;
	if (!(B.Mass>0.) || !FMath::IsFinite(B.Mass))
	{
		Why=TEXT("No mass source. Supply calibrated mass_kg or density_kg_m3.");
		return false;
	}
	const FVector Center=A.MeanSum/A.Volume;
	if (!GivenCenter) B.Center=Center;
	if (!GivenInertia)
	{
		A.Outer(Center,-A.Volume);
		A.Outer(B.Center-Center,A.Volume);
		const double Scale=B.Mass/A.Volume;
		B.Inertia.Diagonal=(FVector(A.Diagonal.X+A.Diagonal.Y+A.Diagonal.Z)-A.Diagonal)*Scale;
		B.Inertia.Products=-A.Products*Scale;
	}
	B.Estimated=true;
	return B.Inertia.IsPhysical();
}

namespace BodyInput
{
static bool ReadNumbers(const FJsonValue& Value,double* Out,int Count)
{
	const TArray<TSharedPtr<FJsonValue>>* Items=nullptr;
	if (!Value.TryGetArray(Items) || Items->Num()!=Count) return false;
	for (int I=0;I<Count;++I)
		if ((*Items)[I]->Type!=EJson::Number || !(*Items)[I]->TryGetNumber(Out[I]) || !FMath::IsFinite(Out[I])) return false;
	return true;
}
static bool Vector(const FJsonObject& O,const TCHAR* Key,FVector& V,bool Optional=false)
{
	auto Value=O.TryGetField(Key);
	if (!Value) return Optional;
	double A[3];
	if (!ReadNumbers(*Value,A,3)) return false;
	V=FVector(A[0],A[1],A[2]);
	return true;
}
static bool Positive(const FJsonObject& O,const TCHAR* Key,double& Value,bool Zero=false)
{
	return O.HasTypedField<EJson::Number>(Key) && O.TryGetNumberField(Key,Value) && FMath::IsFinite(Value) && (Zero ? Value>=0. : Value>0.);
}
static bool ReadShape(const FJsonObject& O,FShape& S)
{
	FVector Center(0.);
	FQuat Rotation=FQuat::Identity;
	if (!Vector(O,TEXT("center_cm"),Center,true)) return false;
	if (auto Q=O.TryGetField(TEXT("rotation")))
	{
		double A[4];
		if (!ReadNumbers(*Q,A,4)) return false;
		Rotation=FQuat(A[0],A[1],A[2],A[3]);
		if (!(Rotation.SizeSquared()>1.e-16)) return false;
		Rotation.Normalize();
	}
	S.Pose=FTransform(Rotation,Center*.01);
	if (O.HasField(TEXT("mass")) && !O.TryGetBoolField(TEXT("mass"),S.ContributesMass)) return false;
	FString Kind;
	if (!O.TryGetStringField(TEXT("kind"),Kind)) return false;
	if (Kind==TEXT("sphere") || Kind==TEXT("capsule"))
	{
		if (!Positive(O,TEXT("radius_cm"),S.Radius)) return false;
		S.Radius*=.01;
		if (Kind==TEXT("capsule"))
		{
			S.Kind=EShape::Capsule;
			if (!Positive(O,TEXT("half_length_cm"),S.HalfLength,true)) return false;
			S.HalfLength*=.01;
		}
	}
	else if (Kind==TEXT("box"))
	{
		S.Kind=EShape::Box;
		if (!Vector(O,TEXT("half_cm"),S.Half) || S.Half.GetMin()<=0.) return false;
		S.Half*=.01;
	}
	else if (Kind==TEXT("plane"))
	{
		S.Kind=EShape::Plane;
		S.ContributesMass=false;
	}
	else if (Kind==TEXT("convex"))
	{
		S.Kind=EShape::Convex;
		const TArray<TSharedPtr<FJsonValue>>* Points=nullptr;
		if (!O.TryGetArrayField(TEXT("points_cm"),Points) || Points->Num()<4) return false;
		for (const auto& P:*Points)
		{
			double A[3];
			if (!ReadNumbers(*P,A,3)) return false;
			S.Points.Add(FVector(A[0],A[1],A[2])*.01);
		}
		if (O.HasField(TEXT("indices")))
		{
			const TArray<TSharedPtr<FJsonValue>>* Faces=nullptr;
			if (!O.TryGetArrayField(TEXT("indices"),Faces) || Faces->Num()<12 || Faces->Num()%3) return false;
			for (const auto& V:*Faces)
			{
				int32 I;
				if (V->Type!=EJson::Number || !V->TryGetNumber(I) || !S.Points.IsValidIndex(I) || V->AsNumber()!=I) return false;
				S.Faces.Add(I);
			}
		}
	}
	else return false;
	for (const auto& KV:O.Values)
	{
		const auto& K=UaiJson::Name(KV.Key);
		if (K==TEXT("kind") || K==TEXT("center_cm") || K==TEXT("rotation") || K==TEXT("mass")) continue;
		if ((S.Kind==EShape::Sphere || S.Kind==EShape::Capsule) && K==TEXT("radius_cm")) continue;
		if (S.Kind==EShape::Capsule && K==TEXT("half_length_cm")) continue;
		if (S.Kind==EShape::Convex && (K==TEXT("points_cm") || K==TEXT("indices"))) continue;
		if (S.Kind==EShape::Box && K==TEXT("half_cm")) continue;
		return false;
	}
	return true;
}
}

TSharedPtr<FJsonObject> MaterialValues(const FMaterial& M)
{
	auto Values=MakeShared<FJsonObject>();
	Values->SetNumberField(TEXT("static_friction"),M.Static);
	Values->SetNumberField(TEXT("friction"),M.Dynamic);
	Values->SetNumberField(TEXT("restitution"),M.Restitution);
	if (M.ImpactSpeed>=0.) Values->SetNumberField(TEXT("impact_speed_cm_s"),100.*M.ImpactSpeed);
	if (M.Compression.Active())
	{
		const auto& C=M.Compression;
		auto V=MakeShared<FJsonObject>();
		V->SetNumberField(TEXT("depth_mm"),1000.*C.Depth);
		V->SetNumberField(TEXT("pressure_pa"),C.Pressure);
		V->SetNumberField(TEXT("exponent"),C.Exponent);
		V->SetNumberField(TEXT("dissipation_s_m"),C.Dissipation);
		if (C.Area>0.) V->SetNumberField(TEXT("area_mm2"),C.Area*1.e6);
		Values->SetObjectField(TEXT("compression"),V);
	}
	return Values;
}

bool ApplyMaterialFields(const FJsonObject& O,FMaterial& M,FString& Why)
{
	if (!O.HasField(TEXT("material"))) return true;
	const TSharedPtr<FJsonObject>* Map=nullptr;
	if (!O.TryGetObjectField(TEXT("material"),Map)) { Why=TEXT("Expected physical material coefficients."); return false; }
	for (const auto& KV:(*Map)->Values)
	{
		if (KV.Key==TEXT("compression"))
		{
			const TSharedPtr<FJsonObject>* Object=nullptr;
			if (!KV.Value->TryGetObject(Object)) { Why=TEXT("compression expects depth_mm and pressure_pa.");return false; }
			const auto& C=**Object;
			for (const auto& Entry:C.Values)
				if (Entry.Key!=TEXT("area_mm2") && Entry.Key!=TEXT("depth_mm") && Entry.Key!=TEXT("pressure_pa") && Entry.Key!=TEXT("exponent") && Entry.Key!=TEXT("dissipation_s_m"))
				{ Why=TEXT("Unknown compression field: ")+UaiJson::Name(Entry.Key);return false; }
			FCompression Layer;
			if (!BodyInput::Positive(C,TEXT("depth_mm"),Layer.Depth,false) ||
				!BodyInput::Positive(C,TEXT("pressure_pa"),Layer.Pressure,false) ||
				(C.HasField(TEXT("exponent")) && (!BodyInput::Positive(C,TEXT("exponent"),Layer.Exponent,false) || Layer.Exponent<1.)) ||
				(C.HasField(TEXT("area_mm2")) && !BodyInput::Positive(C,TEXT("area_mm2"),Layer.Area,false)) ||
				(C.HasField(TEXT("dissipation_s_m")) && !BodyInput::Positive(C,TEXT("dissipation_s_m"),Layer.Dissipation,true)))
			{ Why=TEXT("Use positive depth_mm and pressure_pa, exponent >= 1, positive optional area_mm2 and nonnegative dissipation_s_m.");return false; }
			Layer.Depth*=.001;
			Layer.Area*=1.e-6;
			M.Compression=Layer;
			continue;
		}
		if (KV.Key==TEXT("impact_speed_cm_s"))
		{
			if (!BodyInput::Positive(**Map,*KV.Key,M.ImpactSpeed,true))
			{ Why=TEXT("Use a nonnegative impact_speed_cm_s.");return false; }
			M.ImpactSpeed*=.01;
			continue;
		}
		double* P=KV.Key==TEXT("static_friction") ? &M.Static : KV.Key==TEXT("friction") ? &M.Dynamic :
			KV.Key==TEXT("restitution") ? &M.Restitution : nullptr;
		if (!P || !BodyInput::Positive(**Map,*KV.Key,*P,true))
		{ Why=TEXT("Use nonnegative static_friction, friction and restitution."); return false; }
	}
	if (!(*Map)->HasField(TEXT("static_friction"))) M.Static=FMath::Max(M.Static,M.Dynamic);
	if (M.Static<M.Dynamic || M.Restitution>1.)
	{ Why=TEXT("Require static_friction >= friction and restitution <= 1."); return false; }
	if ((*Map)->Values.Num())
	{
		if ((*Map)->HasField(TEXT("friction")) || (*Map)->HasField(TEXT("static_friction"))) M.FrictionMode=FMaterial::Authored;
		if ((*Map)->HasField(TEXT("restitution"))) M.RestitutionMode=FMaterial::Authored;
		if (((*Map)->HasField(TEXT("friction")) && (*Map)->HasField(TEXT("static_friction")) && (*Map)->HasField(TEXT("restitution"))) || M.Source.IsEmpty()) M.Source=TEXT("authored");
		else if (M.Source!=TEXT("authored") && !M.Source.EndsWith(TEXT("+authored"))) M.Source+=TEXT("+authored");
	}
	return true;
}

bool ReadBodyParameters(const FJsonObject& O,const UBodySetup* Native,bool Dynamic,FBody& B,FString& Field,FString& Why,const UPhysicalMaterial* Instance)
{
	using namespace BodyInput;
	auto Bad=[&](const TCHAR* Key,const TCHAR* Error) { Field=Key; Why=Error; return false; };
	if (O.HasField(TEXT("source")) && (!O.TryGetStringField(TEXT("source"),B.Source) || B.Source.IsEmpty()))
		return Bad(TEXT("source"),TEXT("Expected a provenance string."));
	if (B.Source==TEXT("native") && !Native)
		return Bad(TEXT("source"),TEXT("No matching native body exists on this binding. Choose a measured body or a solid with a density."));
	if (Native && (B.Source.IsEmpty() || B.Source==TEXT("native")))
	{
		if (!ReadNativeBody(*Native,B,Why))
		{
			if (!O.HasField(TEXT("shapes"))) { Field=TEXT("source"); return false; }
			Why.Reset();
			B.Source=Native->GetPathName();
			B.Mass=Native->CalculateMass();
			if (auto* M=Native->GetPhysMaterial()) ReadMaterial(*M,B.Material);
		}
	}
	if (B.Source.IsEmpty()) B.Source=TEXT("authored");
	const TSharedPtr<FJsonObject>* Map=nullptr;
	if (O.HasField(TEXT("shapes")))
	{
		if (!O.TryGetObjectField(TEXT("shapes"),Map)) return Bad(TEXT("shapes"),TEXT("Expected a named shape map."));
		B.Shapes.Reset();
		TArray<FString> Names;
		UaiJson::GetKeys((*Map)->Values, Names);
		Names.Sort();
		for (const FString& Key:Names)
		{
			const TSharedPtr<FJsonObject>* Row=nullptr;
			FShape S;
			S.Id=Key;
			if (Key.IsEmpty() || !(*Map)->TryGetObjectField(Key,Row) || !ReadShape(**Row,S))
			{
				Field=TEXT("shapes");
				Why=FString::Printf(TEXT("Check shape '%s', its dimensions in cm, local pose and supported fields."),*Key);
				return false;
			}
			B.Shapes.Add(MoveTemp(S));
		}
	}
	if (Dynamic && B.Shapes.ContainsByPredicate([](const FShape& S){return S.Kind==EShape::Plane;}))
		return Bad(TEXT("shapes"),TEXT("An infinite plane cannot be a moving mass."));
	// The component can override the setup. Select its material before
	// applying individual authored coefficients, even for an empty map.
	if (Instance) ReadMaterial(*Instance,B.Material);
	if (!ApplyMaterialFields(O,B.Material,Why)) { Field=TEXT("material"); return false; }
	double Density=0.;
	const bool GivenCenter=O.HasField(TEXT("com_cm")),GivenInertia=O.HasField(TEXT("inertia_kg_m2"));
	if (O.HasField(TEXT("density_kg_m3")))
	{
		if (!Positive(O,TEXT("density_kg_m3"),Density)) return Bad(TEXT("density_kg_m3"),TEXT("Expected positive kg/m^3."));
		B.Mass=0.;
	}
	if (O.HasField(TEXT("mass_kg")) && !Positive(O,TEXT("mass_kg"),B.Mass)) return Bad(TEXT("mass_kg"),TEXT("Expected a positive mass in kg."));
	B.VolumeMass=!O.HasField(TEXT("mass_kg")) && (Density>0. || (Native && (!O.HasField(TEXT("source")) || O.GetStringField(TEXT("source"))==TEXT("native"))));
	if (GivenCenter)
	{
		if (!Vector(O,TEXT("com_cm"),B.Center)) return Bad(TEXT("com_cm"),TEXT("Expected a local centre of mass in cm."));
		B.Center*=.01;
	}
	if (GivenInertia)
	{
		double I[6];
		if (!ReadNumbers(*O.TryGetField(TEXT("inertia_kg_m2")),I,6)) return Bad(TEXT("inertia_kg_m2"),TEXT("Expected [xx,yy,zz,xy,xz,yz] in kg m^2."));
		B.Inertia.Diagonal=FVector(I[0],I[1],I[2]);
		B.Inertia.Products=FVector(I[3],I[4],I[5]);
		if (!B.Inertia.IsPhysical()) return Bad(TEXT("inertia_kg_m2"),TEXT("Expected a realizable positive-definite COM inertia."));
	}
	if (Dynamic && !EstimateInertia(B,Density,GivenCenter,GivenInertia,Why))
	{
		Field=TEXT("inertia_kg_m2");
		if (Why.IsEmpty()) Why=TEXT("The estimated mass tensor is not physical.");
		return false;
	}
	return true;
}
}
