#include "Domains/Animation/BoneAuthoring/Physics/UeAgentMaterialMotion.h"
#include "UeAgentJsonFields.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentPhysicalScene.h"
#include "Domains/Animation/BoneAuthoring/Input/UeAgentBoneNativePhase.h"
#include "Algo/BinarySearch.h"
#include "Dom/JsonObject.h"

namespace UE::UAI::BoneAuthoring::Dynamics
{
// Frozen world-space vertices define the exact piecewise-linear path.
// Velocity changes are compulsory clock cuts, even in the absence of forces.
// No evaluation of a render component or sampling of stale LBS in a worker.
bool FMaterialMotion::Read(FScene& Scene,const FJsonObject& Source)
{
	auto Missing=[&](const TCHAR* Why){Problem=Why;Times.Reset();Samples.Reset();return false;};
	FString Version;
	if (!Source.TryGetStringField(TEXT("render_version"),Version) || Version!=Mesh.Version || Version.IsEmpty())
		return Missing(TEXT("different_surface_version"));
	const TArray<TSharedPtr<FJsonValue>>* Frames=nullptr;
	if (!Source.TryGetArrayField(TEXT("samples"),Frames) || Frames->Num()<2 ||
		int64(Frames->Num())*Mesh.Nodes.Num()>MAX_int32) return Missing(TEXT("missing_material_motion"));
	Times.Reset(Frames->Num());
	Samples.Reset();
	for (const auto& Frame:*Frames)
	{
		if (Input::FNativePhase::Cancelled()) return Missing(TEXT("interrupted"));
		const TSharedPtr<FJsonObject>* Record=nullptr;
		const TArray<TSharedPtr<FJsonValue>>* Vertices=nullptr;
		if (!Frame->TryGetObject(Record) || !(*Record)->TryGetArrayField(TEXT("world_cm"),Vertices) ||
			Vertices->Num()!=Mesh.Nodes.Num()) return Missing(TEXT("expected_all_material_nodes"));
		FTime T;
		const auto* At=UaiJson::Find((*Record)->Values, TEXT("at"));
		if (!At || !Scene.ReadTime(*At,T) || (Times.Num() && T<=Times.Last()))
			return Missing(TEXT("invalid_material_time"));
		const double H=Times.IsEmpty()?0.:T.AsDouble()-Times.Last().AsDouble();
		if (Times.Num() && !(H>0.)) return Missing(TEXT("unresolved_material_time"));
		Times.Add(T);
		for (const auto& V:*Vertices)
		{
			const TArray<TSharedPtr<FJsonValue>>* Values=nullptr;
			if (!V->TryGetArray(Values) || Values->Num()!=3) return Missing(TEXT("expected_world_triple_cm"));
			FVector P;
			for (int K=0;K<3;++K)
				if ((*Values)[K]->Type!=EJson::Number || !(*Values)[K]->TryGetNumber(P[K]) || !FMath::IsFinite(P[K]))
					return Missing(TEXT("invalid_material_point"));
			P*=.01;
			if (H>0.)
			{
				const double VMax=(P-Samples[Samples.Num()-Mesh.Nodes.Num()]).Size()/H;
				if (!FMath::IsFinite(VMax)) return Missing(TEXT("invalid_material_speed"));
				MaxSpeed=FMath::Max(MaxSpeed,VMax);
			}
			Samples.Add(P);
		}
	}
	if (Times[0]>Scene.Clock[0] || Times.Last()<Scene.Clock.Last()) return Missing(TEXT("partial_material_time_range"));
	return true;
}

void FMaterialMotion::Sample(FModel& Model,FTime At) const
{
	if (Times.IsEmpty() || !Provided()) return;
	const int J=FMath::Clamp(Algo::UpperBound(Times,At)-1,0,Times.Num()-2);
	const double H=Times[J+1].AsDouble()-Times[J].AsDouble();
	const double Alpha=FMath::Clamp((At.AsDouble()-Times[J].AsDouble())/H,0.,1.);
	const int N=Mesh.Nodes.Num();
	for (int I=0;I<N;++I)
	{
		auto& Link=Model.Links[First+I];
		const FVector A=Samples[J*N+I],B=Samples[(J+1)*N+I];
		Link.Rest.SetTranslation(FMath::Lerp(A,B,Alpha));
		Link.Velocity.Linear=(B-A)/H;
	}
}
}
