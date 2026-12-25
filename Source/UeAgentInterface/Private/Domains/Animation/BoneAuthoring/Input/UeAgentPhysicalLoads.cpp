#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalLoads.h"
#include "UeAgentJsonFields.h"
#include "Algo/BinarySearch.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
using Input::FRational;
namespace Loads
{
using FValue=TSharedPtr<FJsonValue>;
static bool ReadVector(const FValue& X,FVector& Result)
{
	const TArray<FValue>* Values=nullptr;
	if (!X || !X->TryGetArray(Values) || Values->Num()!=3) return false;
	for (int I=0;I<3;++I)
		if ((*Values)[I]->Type!=EJson::Number || !(*Values)[I]->TryGetNumber(Result[I]) || !FMath::IsFinite(Result[I])) return false;
	return true;
}
static void Vector(FJsonObject& Obj,const TCHAR* Key,const FVector& Value)
{
	TArray<FValue> V;
	for (int I=0;I<3;++I) V.Add(MakeShared<FJsonValueNumber>(Value[I]));
	Obj.SetArrayField(Key,V);
}
static bool ParseSource(FScene& Scene,FSourceLoad& Field,const FJsonObject& Obj)
{
	auto Bad=[&](const FString& Why){return Scene.Bad(Field.Name,TEXT("fields"),Why);};
	FString Kind,Space,Binding,Distribution=TEXT("uniform");
	if (!Obj.TryGetStringField(TEXT("kind"),Kind)) return Bad(TEXT("Provide a field kind."));
	if (Kind==TEXT("force_n")) Field.Kind=ELoadType::Force;
	else if (Kind==TEXT("torque_nm")) Field.Kind=ELoadType::Torque;
	else if (Kind==TEXT("impulse_ns")) Field.Kind=ELoadType::Impulse;
	else if (Kind==TEXT("gravity_replace_m_s2")) Field.Kind=ELoadType::Gravity;
	else if (Kind==TEXT("acceleration_add_m_s2")) Field.Kind=ELoadType::Acceleration;
	else return Bad(TEXT("Use force_n, torque_nm, impulse_ns, gravity_replace_m_s2 or acceleration_add_m_s2."));
	if (Field.Kind==ELoadType::Gravity && Obj.HasField(TEXT("priority")))
	{
		const auto Value=Obj.TryGetField(TEXT("priority"));
		double Number=0.;
		if (!Value || Value->Type!=EJson::Number || !Value->TryGetNumber(Number) ||
			!FMath::IsFinite(Number) || Number<MIN_int32 || Number>MAX_int32 || double(int32(Number))!=Number)
			return Bad(TEXT("Use a signed 32-bit integer for gravity field priority (default 0)."));
		Field.Priority=int32(Number);
	}
	const bool Impulse=Field.Kind==ELoadType::Impulse;
	if (Impulse)
	{
		if (Obj.HasField(TEXT("range")) || !Scene.ReadTime(Obj.TryGetField(TEXT("at")),Field.Begin))
			return Bad(TEXT("An impulse has one at event, not a duration."));
	}
	else
	{
		const TArray<FValue>* Times=nullptr;
		if (Obj.HasField(TEXT("at")) || !Obj.TryGetArrayField(TEXT("range"),Times) || Times->Num()!=2 ||
			!Scene.ReadTime((*Times)[0],Field.Begin) || !Scene.ReadTime((*Times)[1],Field.End) ||
			Field.End<=Field.Begin) return Bad(TEXT("Use a positive [start,end) time range."));
	}
	auto Value=Obj.TryGetField(TEXT("value"));
	FVector V;
	if (ReadVector(Value,V)) Field.Values.Emplace(Field.Begin,V);
	else
	{
		const TSharedPtr<FJsonObject>* Track=nullptr;
		const TArray<FValue>* Keys=nullptr;
		if (Impulse || !Value || (!Value->TryGetArray(Keys) &&
			(!Value->TryGetObject(Track) || !(*Track)->TryGetArrayField(TEXT("keys"),Keys))) || Keys->IsEmpty())
			return Bad(TEXT("Use a finite three-vector or a time-ordered vector key track."));
		for (const auto& Row:*Keys)
		{
			const TSharedPtr<FJsonObject>* Key=nullptr;
			FRational At;
			if (!Row->TryGetObject(Key) || !Scene.ReadTime((*Key)->TryGetField(TEXT("at")),At) ||
				!ReadVector((*Key)->TryGetField(TEXT("value")),V) || (!Field.Values.IsEmpty() && At<=Field.Values.Last().Key))
				return Bad(TEXT("Each vector key requires an increasing at time and a finite value."));
			Field.Values.Emplace(At,V);
		}
	}
	if (!Obj.TryGetStringField(TEXT("space"),Space) || !(Space==TEXT("world") || Space==TEXT("binding") || Space==TEXT("bone")))
		return Bad(TEXT("Choose world, binding or bone axes for value. point_cm is always on the local part."));
	if (Obj.HasField(TEXT("distribution")) && (!Obj.TryGetStringField(TEXT("distribution"),Distribution) ||
		(Distribution!=TEXT("mass") && Distribution!=TEXT("uniform") && Distribution!=TEXT("weighted"))))
		return Bad(TEXT("Choose uniform, mass or weighted distribution."));
	const TSharedPtr<FJsonObject>* On=nullptr;
	if (!Obj.TryGetStringField(TEXT("on"),Binding) && (!Obj.TryGetObjectField(TEXT("on"),On) || !(*On)->TryGetStringField(TEXT("binding"),Binding)))
		return Bad(TEXT("Provide on: {binding,part?} or a binding name."));
	const int* Owner=Scene.Index.Find(Binding);
	if (!Owner) return Bad(TEXT("A load can act only on a physical participant."));
	const auto& Site=Scene.Sites[*Owner];
	auto Row=[&](const FJsonObject* Where)
	{
		auto Get=[&](const TCHAR* Key)->FValue
		{
			if (Where && Where->HasField(Key)) return Where->TryGetField(Key);
			if (On && (*On)->HasField(Key)) return (*On)->TryGetField(Key);
			return Obj.TryGetField(Key);
		};
		TArray<int,TInlineAllocator<4>> Ids;
		if (auto Part=Get(TEXT("part")))
		{
			FString Id;
			if (!Part->TryGetString(Id) || !Site.BodyIds.Contains(Id)) return Bad(TEXT("Unknown physical part on this binding."));
			Ids.Add(Site.BodyIds.FindChecked(Id));
		}
		else if (auto Key=Get(TEXT("bone")))
		{
			FString Bone;
			if (!Key->TryGetString(Bone) || !Site.Nodes.Contains(FName(*Bone))) return Bad(TEXT("Unknown local bone for load."));
			for (const auto& P:Site.BodyIds) if (Scene.Model.Bodies[P.Value].Bone==Site.Nodes.FindChecked(FName(*Bone))) Ids.Add(P.Value);
		}
		else for (const auto& P:Site.BodyIds) Ids.Add(P.Value);
		if (!Ids.Num()) return Bad(TEXT("The requested region has no physical mass or geometry."));
		if (Ids.Num()>1 && Get(TEXT("point_cm"))) return Bad(TEXT("Select a part for a local point or specify region samples."));
		for (int I:Ids)
		{
			auto& Out=Field.Sites.AddDefaulted_GetRef();
			const auto& Body=Scene.Model.Bodies[I];
			Out.Part=I;
			Out.PointFrame=Body.Bone;
			Out.DirectionFrame=Space==TEXT("world") ? INDEX_NONE : Space==TEXT("binding") ? Site.Base : Body.Bone;
			if (auto Point=Get(TEXT("point_cm")))
			{
				if (!ReadVector(Point,V)) return Bad(TEXT("point_cm is a local material point in centimetres."));
				Out.Point=V*.01;
			}
			if (auto W=Get(TEXT("weight")))
			{
				if (W->Type!=EJson::Number || !W->TryGetNumber(Out.Weight) || !(Out.Weight>=0.) || !FMath::IsFinite(Out.Weight))
					return Bad(TEXT("Sample weights must be finite and nonnegative."));
			}
			else if (Distribution==TEXT("weighted")) return Bad(TEXT("Weighted samples require weight."));
			if (auto K=Get(TEXT("coverage")))
				if (K->Type!=EJson::Number || !K->TryGetNumber(Out.Coverage) || !(Out.Coverage>=0. && Out.Coverage<=1.))
					return Bad(TEXT("coverage is the covered fraction of this part's mass, between 0 and 1."));
			if (Distribution==TEXT("mass")) Out.Weight*=Body.Mass;
		}
		return true;
	};
	if (!Obj.HasField(TEXT("region")))
	{
		if (!Row(nullptr)) return false;
	}
	else
	{
		const TArray<FValue>* Region=nullptr;
		if (!Obj.TryGetArrayField(TEXT("region"),Region) || Region->IsEmpty()) return Bad(TEXT("Use a nonempty array of local material samples."));
		for (const auto& Item:*Region)
		{
			const TSharedPtr<FJsonObject>* Sample=nullptr;
			if (!Item->TryGetObject(Sample)) return Bad(TEXT("Each region sample is {part?, point_cm?, weight?, coverage?}."));
			if (!Row(Sample->Get())) return false;
		}
	}
	const bool PerMass=Field.Kind==ELoadType::Gravity || Field.Kind==ELoadType::Acceleration;
	Field.Sites.StableSort([](const FLoadSite& A,const FLoadSite& B){return A.Part<B.Part;});
	for (int I=0;I<Field.Sites.Num();)
	{
		int J=I;
		double Total=0.;
		while (J<Field.Sites.Num() && (!PerMass || Field.Sites[J].Part==Field.Sites[I].Part))
		{
			if (PerMass && Field.Sites[J].Coverage!=Field.Sites[I].Coverage)
				return Bad(TEXT("All samples of one part use the same coverage in a gravity or acceleration source."));
			Total+=Field.Sites[J++].Weight;
		}
		if (!(Total>0.) || !FMath::IsFinite(Total)) return Bad(TEXT("The active region needs positive total weight."));
		while (I<J) Field.Sites[I++].Weight/=Total;
	}
	return true;
}
}

bool FLoadProgram::Bind(FScene& Scene)
{
	if (!Scene.Settings || !Scene.Settings->HasField(TEXT("fields"))) return true;
	const TSharedPtr<FJsonObject>* Fields=nullptr;
	if (!Scene.Settings->TryGetObjectField(TEXT("fields"),Fields))
		return Scene.Bad({},TEXT("fields"),TEXT("Use named force fields."));
	TSet<FRational> Edges;
	const auto Begin=Scene.Clock[0],End=Scene.Clock.Last();
	auto Edge=[&](FRational T) { if (T>Begin && T<End) Edges.Add(T); };
	for (const auto& K:(*Fields)->Values)
	{
		const FString& KFieldName = UaiJson::Name(K.Key);
		const TSharedPtr<FJsonObject>* Spec=nullptr;
		if (!K.Value->TryGetObject(Spec)) return Scene.Bad(KFieldName,TEXT("fields"),TEXT("Expected a source definition."));
		auto& S=Sources.AddDefaulted_GetRef();
		S.Name=KFieldName;
		if (!Loads::ParseSource(Scene,S,**Spec)) return false;
		Edge(S.Begin);
		if (S.Kind!=ELoadType::Impulse) Edge(S.End);
		for (const auto& P:S.Values) Edge(P.Key);
	}
	// Do this after binding. A physical breakpoint never forces a new UE seek.
	if (!Edges.IsEmpty())
	{
		for (auto T:Scene.Clock) Edges.Add(T);
		Scene.Clock=Edges.Array();
		Scene.Clock.Sort();
	}
	// Canonical accumulation and source slots, independent of HJSON key order.
	Sources.Sort([](const FSourceLoad& A,const FSourceLoad& B)
	{
		return A.Name.Compare(B.Name,ESearchCase::CaseSensitive)<0;
	});
	for (int32 I=0;I<Sources.Num();++I)
	{
		const auto& S=Sources[I];
		if (S.Kind!=ELoadType::Gravity) continue;
		// ParseSource has grouped the material samples of each mass part
		// and normalized their weights. Count each field once per part.
		for (int32 K=0;K<S.Sites.Num();)
		{
			const auto& First=S.Sites[K];
			int32 J=K+1;
			while (J<S.Sites.Num() && S.Sites[J].Part==First.Part) ++J;
			Regions.Add(FGravityRegion{First.Part,I,K,J,First.Coverage});
			K=J;
		}
	}
	Regions.Sort([this](const FGravityRegion& A,const FGravityRegion& B)
	{
		if (A.Part!=B.Part) return A.Part<B.Part;
		const int32 X=Sources[A.Source].Priority,Y=Sources[B.Source].Priority;
		if (X!=Y) return X>Y;
		if (A.Coverage!=B.Coverage) return A.Coverage<B.Coverage;
		return A.Source<B.Source;
	});
	return true;
}

FVector FSourceLoad::Sample(double Time) const
{
	const int K=Algo::UpperBoundBy(Values,Time,[](const auto& X){return X.Key.AsDouble();});
	if (!K) return Values[0].Value;
	if (K==Values.Num()) return Values.Last().Value;
	const double Left=Values[K-1].Key.AsDouble();
	return FMath::Lerp(Values[K-1].Value,Values[K].Value,(Time-Left)/(Values[K].Key.AsDouble()-Left));
}
// A coverage f denotes [0,f] of this mass part. A higher priority
// consumes that interval first. At one priority visit the endpoints in
// ascending order. Every newly exposed slice belongs equally to all
// remaining active sources. Each receives the prefix sum up to its end.
void FLoadProgram::ResolveGravity()
{
	int32 Part=INDEX_NONE;
	double Covered=0.;
	for (int32 I=0;I<Regions.Num();)
	{
		const auto& First=Regions[I];
		if (First.Part!=Part) { Part=First.Part; Covered=0.; }
		const int32 Priority=Sources[First.Source].Priority;
		int32 J=I,Count=0;
		while (J<Regions.Num() && Regions[J].Part==Part && Sources[Regions[J].Source].Priority==Priority)
		{
			if (Sources[Regions[J].Source].Pending) ++Count;
			++J;
		}
		double Share=0.;
		while (I<J)
		{
			const auto& Group=Regions[I++];
			auto& S=Sources[Group.Source];
			if (!S.Pending) continue;
			if (Group.Coverage>Covered)
			{
				Share+=(Group.Coverage-Covered)/Count;
				Covered=Group.Coverage;
			}
			--Count;
			for (int32 K=Group.First;K<Group.End;++K) S.Sites[K].EffectiveCoverage=Share;
		}
	}
}

void FLoadProgram::Sample(FScene& Scene,FRational At,double H)
{
	// Restore the unassisted load for each trial, including retries and
	// intervals with no author fields. A downstream controller can add
	// loads even when Sources is empty.
	for (int I=0;I<Scene.Loads.Num();++I)
	{
		Scene.Loads[I]={};
		Scene.Loads[I].Force=Scene.Gravity*Scene.Model.Bodies[I].Mass;
	}
	bool CoverageChanged=false;
	for (auto& S:Sources)
	{
		S.Pending=S.Kind==ELoadType::Impulse ? At==S.Begin : At>=S.Begin && At<S.End;
		if (S.Kind==ELoadType::Gravity && S.GravityActive!=S.Pending)
		{
			S.GravityActive=S.Pending;
			CoverageChanged=true;
		}
	}
	if (CoverageChanged) ResolveGravity();
	for (auto& S:Sources)
	{
		if (!S.Pending) continue;
		const bool Pulse=S.Kind==ELoadType::Impulse;
		S.PendingP=S.PendingL=FVector::ZeroVector;
		const FVector Value=S.Sample(At.AsDouble()+H*.5);
		for (int K=0;K<S.Sites.Num();++K)
		{
			const auto& Site=S.Sites[K];
			const int P=Site.Part;
			const FVector Center=Scene.Step.Centers[P].P;
			auto& L=Scene.Loads[P];
			const FVector X=Site.Point ? Scene.Step.World[Site.PointFrame].TransformPosition(*Site.Point) : Center;
			FVector F=Site.DirectionFrame<0 ? Value : Scene.Step.World[Site.DirectionFrame].TransformVectorNoScale(Value);
			if (S.Kind==ELoadType::Gravity)
				F=(F-Scene.Gravity)*(Scene.Model.Bodies[P].Mass*Site.EffectiveCoverage);
			if (S.Kind==ELoadType::Acceleration) F*=Scene.Model.Bodies[P].Mass*Site.Coverage;
			F*=Site.Weight;
			if (S.Kind==ELoadType::Torque)
			{
				L.Moment+=F;
				S.PendingL+=H*F;
				continue;
			}
			const FVector Spin=(X-Center)^F;
			if (S.Kind==ELoadType::Gravity) { L.GravityForce+=F;L.GravityMoment+=Spin; }
			if (Pulse) { L.Impulse+=F; L.Spin+=Spin; }
			else { L.Force+=F; L.Moment+=Spin; }
			S.PendingP+=F*(Pulse ? 1. : H);
			S.PendingL+=(X^F)*(Pulse ? 1. : H);
		}
	}
}
void FLoadProgram::Commit()
{
	for (auto& S:Sources) if (S.Pending)
	{
		S.TotalP+=S.PendingP;
		S.TotalL+=S.PendingL;
		++S.Applied;
		S.Pending=false;
	}
}
TSharedPtr<FJsonObject> FLoadProgram::Describe() const
{
	auto Out=MakeShared<FJsonObject>();
	for (const auto& S:Sources)
	{
		auto Item=MakeShared<FJsonObject>();
		Item->SetNumberField(TEXT("applied_steps"),S.Applied);
		Item->SetNumberField(TEXT("material_samples"),S.Sites.Num());
		if (S.Kind==ELoadType::Gravity) Item->SetNumberField(TEXT("priority"),S.Priority);
		Loads::Vector(*Item,TEXT("delta_p_ns"),S.TotalP);
		Loads::Vector(*Item,TEXT("delta_l_world_nms"),S.TotalL);
		Out->SetObjectField(S.Name,Item);
	}
	return Out;
}
}
