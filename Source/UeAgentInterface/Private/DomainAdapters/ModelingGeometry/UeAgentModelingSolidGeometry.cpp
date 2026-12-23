#include "DomainAdapters/ModelingGeometry/UeAgentModelingSolidGeometry.h"
#include "DomainAdapters/ModelingGeometry/UeAgentModelingSolidState.h"
#include "DomainAdapters/ModelingGeometryEffect/UeAgentModelingGeometryEffectBoolean.h"
#include "DomainAdapters/ModelingGeometryEffect/UeAgentModelingProfileGeometry.h"
#include "Components/DynamicMeshComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "DynamicMesh/MeshTransforms.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "GeometryScript/MeshAssetFunctions.h"
#include "GeometryScript/MeshPrimitiveFunctions.h"
#include "MeshQueries.h"
#include "UDynamicMesh.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::UAI::DomainAdapters::ModelingGeometry::Solid
{
	using namespace UE::Geometry;
	namespace
	{
		bool Numbers(const FJsonObject& Obj, const TCHAR* Key, int32 Count, double* Out)
		{
			const TArray<TSharedPtr<FJsonValue>>* Array = nullptr;
			if (!Obj.TryGetArrayField(Key, Array) || Array->Num() != Count) return false;
			for (int32 I = 0; I < Count; ++I)
			{
				if (!(*Array)[I] || (*Array)[I]->Type != EJson::Number ||
					!(*Array)[I]->TryGetNumber(Out[I]) || !FMath::IsFinite(Out[I])) return false;
			}
			return true;
		}
		TSharedPtr<FJsonObject> PoseJson(const FTransform& Transform)
		{
			auto Pose = MakeShared<FJsonObject>();
			auto Set = [&](const TCHAR* Name, std::initializer_list<double> Values)
			{
				TArray<TSharedPtr<FJsonValue>> Array;
				for (double Value : Values) Array.Add(MakeShared<FJsonValueNumber>(Value));
				Pose->SetArrayField(Name, MoveTemp(Array));
			};
			const FVector T = Transform.GetTranslation(), S = Transform.GetScale3D();
			const FQuat Q = Transform.GetRotation();
			Set(TEXT("translation_cm"), {T.X,T.Y,T.Z});
			Set(TEXT("rotation_quaternion_xyzw"), {Q.X,Q.Y,Q.Z,Q.W});
			Set(TEXT("scale"), {S.X,S.Y,S.Z});
			return Pose;
		}
		TSharedPtr<FJsonObject> GeometrySummary(const FDynamicMesh3& Mesh)
		{
			auto Summary = MakeShared<FJsonObject>();
			const FVector2d Measures = TMeshQueries<FDynamicMesh3>::GetVolumeArea(Mesh);
			Summary->SetNumberField(TEXT("volume_cm3"),Measures.X);
			Summary->SetNumberField(TEXT("area_cm2"),Measures.Y);
			Summary->SetNumberField(TEXT("triangles"),Mesh.TriangleCount());
			if (Mesh.VertexCount())
			{
				const auto B = Mesh.GetBounds();
				for (const auto& Pair : {TPair<FString,FVector3d>(TEXT("min_cm"),B.Min),TPair<FString,FVector3d>(TEXT("max_cm"),B.Max)})
				{
					TArray<TSharedPtr<FJsonValue>> Components;
					for (int I = 0; I < 3; ++I) Components.Add(MakeShared<FJsonValueNumber>(Pair.Value[I]));
					Summary->SetArrayField(Pair.Key,MoveTemp(Components));
				}
			}
			return Summary;
		}
	}

	bool ReadPose(const FJsonObject& Object, const TCHAR* Field, FTransform& Out, FString& Error)
	{
		Out = FTransform::Identity;
		if (!Object.HasField(Field)) return true;
		const TSharedPtr<FJsonObject>* Pose = nullptr;
		if (!Object.TryGetObjectField(Field, Pose)) { Error = FString(Field) + TEXT(" must be an object."); return false; }
		double T[] = {0.,0.,0.}, Q[] = {0.,0.,0.,1.}, S[] = {1.,1.,1.};
		if (((*Pose)->HasField(TEXT("translation_cm")) && !Numbers(**Pose, TEXT("translation_cm"), 3, T)) ||
			((*Pose)->HasField(TEXT("rotation_quaternion_xyzw")) && !Numbers(**Pose, TEXT("rotation_quaternion_xyzw"), 4, Q)) ||
			((*Pose)->HasField(TEXT("scale")) && !Numbers(**Pose, TEXT("scale"), 3, S)))
		{ Error = FString(Field) + TEXT(" requires finite translation_cm[3], rotation_quaternion_xyzw[4], scale[3]."); return false; }
		const FQuat Rotation(Q[0],Q[1],Q[2],Q[3]);
		if (!Rotation.IsNormalized() || !S[0] || !S[1] || !S[2])
		{ Error = FString(Field) + TEXT(" requires a unit quaternion and invertible scale."); return false; }
		Out = FTransform(Rotation, FVector(T[0],T[1],T[2]), FVector(S[0],S[1],S[2]));
		return true;
	}

	bool FEvaluation::Capture(FJsonObject& Spec, FDynamicMesh3& Out, FString& Error)
	{
		FString Path;
		if (!Spec.TryGetStringField(TEXT("source_ref"), Path) || !FSoftObjectPath(Path).IsValid())
		{ Error = TEXT("mesh operand requires an exact source_ref path."); return false; }
		UsedSources.Add(Path);
		UDynamicMesh* Saved = Previous ? Previous->SourceMeshes.FindRef(Path).Get() : nullptr;
		if (Saved) Saved->ProcessMesh([&](const FDynamicMesh3& Mesh){ Out = Mesh; });
		else if (const FDynamicMesh3* New = NewSources.Find(Path)) Out = *New;
		else
		{
			UObject* Object = FSoftObjectPath(Path).ResolveObject();
			if (!Object && !FSoftObjectPath(Path).IsSubobject()) Object = LoadObject<UStaticMesh>(nullptr, *Path);
			UPrimitiveComponent* Component = Cast<UPrimitiveComponent>(Object);
			if (AActor* Actor = Cast<AActor>(Object))
			{
				TInlineComponentArray<UPrimitiveComponent*> Components(Actor);
				Components.RemoveAll([](const UPrimitiveComponent* C){return !C->IsA<UDynamicMeshComponent>() && !C->IsA<UStaticMeshComponent>();});
				if (Components.Num() == 1) Component = Components[0];
			}
			if (Component && (Component->GetWorld() != &World || Component->IsA<UInstancedStaticMeshComponent>()))
			{ Error = TEXT("Use a single current-world mesh component or the shared StaticMesh asset with an explicit pose."); return false; }
			if (auto* Dynamic = Cast<UDynamicMeshComponent>(Component))
			{
				UDynamicMesh* Mesh = Dynamic->GetDynamicMesh();
				if (!Mesh || Mesh->GetMeshPtr() != Dynamic->GetRenderMesh())
				{ Error = TEXT("Dynamic source is unavailable or postprocessed."); return false; }
				Mesh->ProcessMesh([&](const FDynamicMesh3& Input){ Out = Input; });
			}
			else
			{
				UStaticMesh* Asset = Cast<UStaticMesh>(Object);
				if (auto* Static = Cast<UStaticMeshComponent>(Component)) Asset = Static->GetStaticMesh();
				if (!Asset) { Error = TEXT("Cannot resolve mesh operand: ") + Path; return false; }
				TStrongObjectPtr<UDynamicMesh> Copy(NewObject<UDynamicMesh>());
				EGeometryScriptOutcomePins Outcome;
				UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshFromStaticMeshV2(Asset, Copy.Get(), {}, {}, Outcome, true, nullptr);
				if (Outcome != EGeometryScriptOutcomePins::Success) { Error = TEXT("Cannot copy StaticMesh LOD0: ") + Path; return false; }
				Copy->ProcessMesh([&](const FDynamicMesh3& Input){ Out = Input; });
			}
			NewSources.Add(Path, Out);
		}
		// Freeze both transforms separately: relative rotated nonuniform scales can carry shear.
		// An explicit operand pose always overrides the captured scene placement.
		if (!Spec.HasField(TEXT("pose")))
		{
			if (!Spec.HasField(TEXT("source_world_pose")))
			{
				UObject* Object = FSoftObjectPath(Path).ResolveObject();
				USceneComponent* C = Cast<USceneComponent>(Object);
				if (AActor* A = Cast<AActor>(Object))
				{
					TInlineComponentArray<UPrimitiveComponent*> Cs(A);
					for (UPrimitiveComponent* Candidate : Cs)
						if (Candidate->IsA<UDynamicMeshComponent>() || Candidate->IsA<UStaticMeshComponent>()) { C = Candidate; break; }
				}
				if (C && C->GetWorld() == &World)
				{
					Spec.SetObjectField(TEXT("source_world_pose"), PoseJson(C->GetComponentTransform()));
					Spec.SetObjectField(TEXT("initial_result_world_pose"), PoseJson(ResultToWorld));
				}
				else if (FSoftObjectPath(Path).IsSubobject())
				{ Error = TEXT("Missing captured component placement; provide pose for ") + Path; return false; }
			}
			if (Spec.HasField(TEXT("source_world_pose")))
			{
				FTransform SourcePose, InitialResult;
				if (!Spec.HasField(TEXT("initial_result_world_pose")) || !ReadPose(Spec,TEXT("source_world_pose"),SourcePose,Error) ||
					!ReadPose(Spec,TEXT("initial_result_world_pose"),InitialResult,Error)) return false;
				MeshTransforms::ApplyTransform(Out, FTransformSRT3d(SourcePose), true);
				MeshTransforms::ApplyTransformInverse(Out, FTransformSRT3d(InitialResult), true);
			}
		}
		return true;
	}

	bool FEvaluation::Operand(FJsonObject& Spec, FDynamicMesh3& Out, FString& Error)
	{
		FString Kind;
		Spec.TryGetStringField(TEXT("kind"), Kind);
		if (Kind == TEXT("box"))
		{
			double Size[3];
			if (!Numbers(Spec,TEXT("size_cm"),3,Size) || Size[0] <= 0 || Size[1] <= 0 || Size[2] <= 0)
			{ Error = TEXT("box requires three positive size_cm values."); return false; }
			TStrongObjectPtr<UDynamicMesh> Box(NewObject<UDynamicMesh>());
			FGeometryScriptPrimitiveOptions Opt;
			Opt.PolygroupMode = EGeometryScriptPrimitivePolygroupMode::PerFace;
			UGeometryScriptLibrary_MeshPrimitiveFunctions::AppendBox(Box.Get(),Opt,FTransform::Identity,
				Size[0],Size[1],Size[2],0,0,0,EGeometryScriptPrimitiveOriginMode::Center);
			Box->ProcessMesh([&](const FDynamicMesh3& Mesh){ Out = Mesh; });
		}
		else if (Kind == TEXT("hemisphere"))
		{
			double Radius = 0.;
			int32 Lon = 32, Lat = 8;
			auto ReadSegments = [&](const TCHAR* Key, int32& Count)
			{
				if (!Spec.HasField(Key)) return true;
				double Value = 0.;
				if (!Spec.HasTypedField<EJson::Number>(Key) || !Spec.TryGetNumberField(Key,Value) ||
					!FMath::IsFinite(Value) || Value < 1 || Value > MAX_int32 || FMath::FloorToDouble(Value) != Value) return false;
				Count = static_cast<int32>(Value);
				return true;
			};
			if (!Spec.HasTypedField<EJson::Number>(TEXT("radius_cm")) || !Spec.TryGetNumberField(TEXT("radius_cm"),Radius) ||
				!ReadSegments(TEXT("longitude_segments"),Lon) || !ReadSegments(TEXT("latitude_segments"),Lat))
			{ Error = TEXT("hemisphere requires radius_cm and optional integer longitude_segments / latitude_segments."); return false; }
			if (!ModelingProfileGeometry::BuildHemisphere(Radius,Lon,Lat,Out,Error)) return false;
		}
		else if (Kind == TEXT("loft"))
		{
			FJsonObject GeometryFacts;
			if (!ModelingProfileGeometry::BuildLoft(Spec,Out,Error,GeometryFacts)) return false;
		}
		else if (Kind == TEXT("mesh"))
		{
			if (!Capture(Spec, Out, Error)) return false;
		}
		else { Error = TEXT("Unknown operand kind; use box, hemisphere, loft or mesh."); return false; }
		FTransform Pose;
		if (!ReadPose(Spec,TEXT("pose"),Pose,Error)) return false;
		if (!Pose.Equals(FTransform::Identity,0.)) MeshTransforms::ApplyTransform(Out,FTransformSRT3d(Pose),true);
		if (!Out.TriangleCount() || !Out.IsClosed() || TMeshQueries<FDynamicMesh3>::GetVolumeArea(Out).X <= 0.)
		{ Error = TEXT("Operand must enclose a nonempty outward-oriented volume."); return false; }
		return true;
	}

	bool FEvaluation::Build(FJsonObject& Recipe, FDynamicMesh3& Out, FJsonObject& Facts, FString& Error)
	{
		FString Kind;
		Recipe.TryGetStringField(TEXT("kind"), Kind);
		if (Kind == TEXT("loft")) return ModelingProfileGeometry::BuildLoft(Recipe,Out,Error,Facts);
		if (Kind != TEXT("boolean")) return Operand(Recipe,Out,Error);
		const TSharedPtr<FJsonObject>* Base = nullptr;
		const TArray<TSharedPtr<FJsonValue>>* Steps = nullptr;
		if (!Recipe.TryGetObjectField(TEXT("base"),Base) || !Recipe.TryGetArrayField(TEXT("steps"),Steps))
		{ Error = TEXT("boolean requires an explicit base operand and ordered steps."); return false; }
		if (!Operand(**Base, Out, Error)) { Error = TEXT("base: ") + Error; return false; }
		Facts.SetObjectField(TEXT("base_geometry"),GeometrySummary(Out));
		TArray<TSharedPtr<FJsonValue>> StepFacts;
		TSet<FString> Ids;
		for (int32 I = 0; I < Steps->Num(); ++I)
		{
			const TSharedPtr<FJsonObject>* Step = nullptr;
			FString Id, Operation;
			const TSharedPtr<FJsonObject>* Tool = nullptr;
			if (!(*Steps)[I] || !(*Steps)[I]->TryGetObject(Step) || !(*Step)->TryGetStringField(TEXT("id"),Id) || Id.IsEmpty() ||
				Ids.Contains(Id) || !(*Step)->TryGetStringField(TEXT("operation"),Operation) || !(*Step)->TryGetObjectField(TEXT("operand"),Tool))
			{ Error = FString::Printf(TEXT("steps[%d] requires a unique id, operation and operand."),I); return false; }
			Ids.Add(Id);
			bool Enabled = true;
			if ((Operation != TEXT("union") && Operation != TEXT("difference") && Operation != TEXT("intersection")) ||
				((*Step)->HasField(TEXT("enabled")) && !(*Step)->TryGetBoolField(TEXT("enabled"),Enabled)))
			{ Error = TEXT("Invalid operation or enabled flag at step ") + Id; return false; }
			FDynamicMesh3 Cutter;
			// Capture even a disabled external input so the recipe remains independent after saving.
			if (!Operand(**Tool,Cutter,Error)) { Error = TEXT("step ") + Id + TEXT(": ") + Error; return false; }
			if (Enabled)
			{
				FDynamicMesh3 Result;
				if (!ModelingGeometryEffect::TryComputeClosedSolidBoolean(Out,Cutter,Operation,Result,Error))
				{ Error = TEXT("step ") + Id + TEXT(": ") + Error; return false; }
				Out = MoveTemp(Result);
			}
			auto Detail = MakeShared<FJsonObject>();
			Detail->SetStringField(TEXT("id"),Id);
			Detail->SetNumberField(TEXT("step_number"),I+1);
			Detail->SetBoolField(TEXT("enabled"),Enabled);
			Detail->SetObjectField(TEXT("operand_geometry"),GeometrySummary(Cutter));
			Detail->SetObjectField(TEXT("result_geometry"),GeometrySummary(Out));
			StepFacts.Add(MakeShared<FJsonValueObject>(Detail));
		}
		Facts.SetArrayField(TEXT("steps"),MoveTemp(StepFacts));
		return true;
	}
}
