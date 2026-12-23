#include "DomainAdapters/ModelingGeometry/UeAgentModelingSolid.h"

#include "DomainAdapters/ModelingGeometry/UeAgentModelingMechanics.h"
#include "DomainAdapters/ModelingGeometry/UeAgentModelingMetricMaterial.h"
#include "DomainAdapters/ModelingGeometry/UeAgentModelingSolidGeometry.h"
#include "DomainAdapters/ModelingGeometry/UeAgentModelingSolidPatch.h"
#include "DomainAdapters/ModelingGeometry/UeAgentModelingSolidState.h"
#include "DomainAdapters/WorldSpatial/UeAgentLevelDraftProvider.h"
#include "Components/DynamicMeshComponent.h"
#include "CompGeom/ConvexHull3.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "DynamicMeshActor.h"
#include "Engine/CollisionProfile.h"
#include "Engine/Level.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GeometryScript/CollisionFunctions.h"
#include "Materials/MaterialInterface.h"
#include "MeshQueries.h"
#include "PhysicsEngine/BodySetup.h"
#include "ScopedTransaction.h"
#include "Serialization/JsonSerializer.h"
#include "UDynamicMesh.h"
#include "UObject/StrongObjectPtr.h"

namespace UE::UAI::DomainAdapters::ModelingGeometry::Solid
{
	using namespace UE::Geometry;
	namespace
	{
		FString JsonText(const TSharedPtr<FJsonObject>& Obj)
		{
			FString S;
			FJsonSerializer::Serialize(Obj.ToSharedRef(), TJsonWriterFactory<TCHAR,TCondensedJsonPrintPolicy<TCHAR>>::Create(&S));
			return S;
		}
		TSharedPtr<FJsonObject> Parse(const FString& Text)
		{
			TSharedPtr<FJsonObject> O;
			FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text),O);
			return O;
		}
		TSharedPtr<FJsonValue> Vec(const FVector3d& P)
		{
			return MakeShared<FJsonValueArray>(TArray<TSharedPtr<FJsonValue>>{
				MakeShared<FJsonValueNumber>(P.X),MakeShared<FJsonValueNumber>(P.Y),MakeShared<FJsonValueNumber>(P.Z)});
		}

		bool PrepareCollision(const FString& Mode, const FDynamicMesh3& Mesh, FKAggregateGeom& Simple, FString& Error)
		{
			if (Mode == TEXT("preview") || Mode == TEXT("walkable")) return true;
			if (Mode != TEXT("convex") && Mode != TEXT("movable"))
			{ Error = TEXT("collision must be preview, walkable, convex or movable."); return false; }
			if (!Mesh.TriangleCount()) return true;
			if (Mode == TEXT("convex"))
			{
				TArray<FVector3d> Points;
				Points.Reserve(Mesh.VertexCount());
				for (int32 Vid : Mesh.VertexIndicesItr()) Points.Add(Mesh.GetVertex(Vid));
				const double HullVolume = TConvexHull3<double>::ComputeVolume(Points);
				const double MeshVolume = TMeshQueries<FDynamicMesh3>::GetVolumeArea(Mesh).X;
				if (HullVolume <= 0. || FMath::Abs(HullVolume-MeshVolume) > 1.e-7 * FMath::Max(HullVolume,MeshVolume))
				{ Error = TEXT("A single convex hull would change this volume. Use walkable for its exact surface or movable for a decomposition."); return false; }
			}
			TStrongObjectPtr<UDynamicMesh> Temp(NewObject<UDynamicMesh>());
			Temp->SetMesh(Mesh);
			FGeometryScriptCollisionFromMeshOptions Options;
			Options.Method = EGeometryScriptCollisionGenerationMethod::ConvexHulls;
			Options.bEmitTransaction = false;
			Options.MaxConvexHullsPerMesh = Mode == TEXT("movable") ? 8 : 1;
			Options.bSimplifyHulls = false;
			Simple = UGeometryScriptLibrary_CollisionFunctions::GenerateCollisionFromMesh(Temp.Get(),Options).AggGeom;
			if (!Simple.GetElementCount()) { Error = TEXT("UE did not generate simple collision shapes."); return false; }
			return true;
		}

		void Observe(ADynamicMeshActor& Actor, TSharedPtr<FJsonObject>& Out)
		{
			Out = MakeShared<FJsonObject>();
			auto* State = Actor.FindComponentByClass<UUeAgentModelingSolidState>();
			UDynamicMeshComponent* C = Actor.GetDynamicMeshComponent();
			Out->SetStringField(TEXT("actor_ref"),Actor.GetPathName());
			Out->SetStringField(TEXT("component_ref"),C->GetPathName());
			Out->SetBoolField(TEXT("editable_recipe"),State != nullptr);
			if (State)
			{
				Out->SetNumberField(TEXT("recipe_version"),1);
				Out->SetNumberField(TEXT("recipe_revision"),State->Revision);
				if (auto R = Parse(State->RecipeJson)) Out->SetObjectField(TEXT("recipe"),R);
				if (auto F = Parse(State->FactsJson)) Out->SetObjectField(TEXT("construction"),F);
				Out->SetNumberField(TEXT("captured_mesh_sources"),State->SourceMeshes.Num());
			}
			auto Geometry = MakeShared<FJsonObject>();
			C->GetDynamicMesh()->ProcessMesh([&](const FDynamicMesh3& M)
			{
				Geometry->SetNumberField(TEXT("vertices"),M.VertexCount());
				Geometry->SetNumberField(TEXT("triangles"),M.TriangleCount());
				Geometry->SetBoolField(TEXT("empty"),M.TriangleCount() == 0);
				Geometry->SetBoolField(TEXT("closed"),M.TriangleCount() > 0 && M.IsClosed());
				const FVector2d Measures = TMeshQueries<FDynamicMesh3>::GetVolumeArea(M);
				Geometry->SetNumberField(TEXT("volume_cm3"),Measures.X);
				Geometry->SetNumberField(TEXT("area_cm2"),Measures.Y);
				if (M.VertexCount())
				{
					const auto Box = M.GetBounds();
					Geometry->SetField(TEXT("local_min_cm"),Vec(Box.Min));
					Geometry->SetField(TEXT("local_max_cm"),Vec(Box.Max));
				}
			});
			Out->SetObjectField(TEXT("geometry"),Geometry);
			auto Collision = MakeShared<FJsonObject>();
			Collision->SetStringField(TEXT("profile"),C->GetCollisionProfileName().ToString());
			Collision->SetStringField(TEXT("trace_flag"),StaticEnum<ECollisionTraceFlag>()->GetNameStringByValue(C->CollisionType));
			Collision->SetBoolField(TEXT("enabled"),C->GetCollisionEnabled() != ECollisionEnabled::NoCollision);
			Collision->SetBoolField(TEXT("complex"),C->bEnableComplexCollision);
			Collision->SetNumberField(TEXT("simple_shapes"),C->GetSimpleCollisionShapes().GetElementCount());
			Out->SetObjectField(TEXT("collision"),Collision);
		}
	}

	TSharedPtr<FJsonObject> DescribeComponent(UActorComponent& Component)
	{
		auto* Mesh=Cast<UDynamicMeshComponent>(&Component);
		if (!Mesh || !Mesh->GetDynamicMesh()) return nullptr;
		auto Geometry=MakeShared<FJsonObject>();
		Mesh->GetDynamicMesh()->ProcessMesh([&](const FDynamicMesh3& M){
			Geometry->SetNumberField(TEXT("vertices"),M.VertexCount());
			Geometry->SetNumberField(TEXT("triangles"),M.TriangleCount());
		});
		if (const auto* S=Component.GetOwner()->FindComponentByClass<UUeAgentModelingSolidState>())
		{
			Geometry->SetNumberField(TEXT("recipe_revision"),S->Revision);
			if (auto Recipe=Parse(S->RecipeJson)) Geometry->SetObjectField(TEXT("recipe"),Recipe);
		}
		return Geometry;
	}

	bool IsAction(const FString& Action)
	{
		return Action == TEXT("create_solid") || Action == TEXT("read_solid") ||
			Action == TEXT("edit_solid") || Action == TEXT("bake_solid");
	}

static bool Run(UWorld& World, const FString& Action, const TSharedPtr<FJsonObject>& Params,
	TSharedPtr<FJsonObject>& Observation, Contract::FDiagnostic& Error,const TSharedPtr<const FJsonObject>& CompleteRecipe={},bool bCheck=false)
	{
		check(IsInGameThread());
		FString Target;
		Params->TryGetStringField(TEXT("actor_id"),Target);
		auto Fail = [&](const TCHAR* Code, const FString& Reason, const TCHAR* Field)
		{
			Error = UeAgentModelingOps::ModelingFact(Code,Reason,Field,MakeShared<FJsonValueString>(Target),
				MakeShared<FJsonValueString>(Reason),Target);
			return false;
		};
		const bool Creating = Action == TEXT("create_solid");
		ADynamicMeshActor* Actor = nullptr;
		UUeAgentModelingSolidState* State = nullptr;
		FTransform Placement = FTransform::Identity;
		TOptional<FLinearColor> MetricColor;
		FString Reason;
		if (Creating)
		{
			if (Target.IsEmpty()) return Fail(TEXT("solid_label_missing"),TEXT("Supply a new actor label."),TEXT("/actor_id"));
			for (TActorIterator<AActor> It(&World); It; ++It)
				if (It->GetActorLabel() == Target) return Fail(TEXT("solid_label_exists"),TEXT("Actor label already exists in this world."),TEXT("/actor_id"));
			if (!ReadPose(*Params,TEXT("placement"),Placement,Reason)) return Fail(TEXT("solid_placement_invalid"),Reason,TEXT("/placement"));
			if (!ModelingMetricMaterial::TryReadColor(Params, MetricColor))
			{
				Error = UeAgentModelingOps::ModelingInputFailure(TEXT("modeling_color_invalid"),
					TEXT("color must contain three finite linear RGB numbers in [0,1]."), Params, TEXT("color"),
					MakeShared<FJsonValueString>(TEXT("linear RGB [r,g,b]")));
				Error.TargetPath = Target;
				return false;
			}
		}
		else
		{
			Actor = Cast<ADynamicMeshActor>(FSoftObjectPath(Target).ResolveObject());
			if (!Actor || Actor->GetWorld() != &World || !Actor->GetDynamicMeshComponent() || !Actor->GetDynamicMeshComponent()->GetDynamicMesh())
				return Fail(TEXT("solid_actor_required"),TEXT("Supply the returned actor_ref from the current editor world."),TEXT("/actor_id"));
			State = Actor->FindComponentByClass<UUeAgentModelingSolidState>();
			if (Action == TEXT("read_solid")) { Observe(*Actor,Observation); return true; }
			if (!State) return Fail(TEXT("solid_recipe_missing"),TEXT("This actor has no editable solid recipe."),TEXT("/actor_id"));
			int32 Expected = 0;
			if (Params->HasField(TEXT("expected_revision")) &&
				(!Params->TryGetNumberField(TEXT("expected_revision"),Expected) || Expected != State->Revision))
				return Fail(TEXT("solid_revision_mismatch"),TEXT("Read the current recipe revision before editing."),TEXT("/expected_revision"));
			if (Action == TEXT("bake_solid"))
			{
				const FScopedTransaction Transaction(NSLOCTEXT("UAI","BakeSolid","Bake editable solid"));
				Actor->Modify();
				State->Modify();
				Actor->RemoveInstanceComponent(State);
				State->DestroyComponent();
				Actor->MarkPackageDirty();
				Observe(*Actor,Observation);
				WorldSpatial::PublishActorImpact(*Actor,TEXT("recipe_removed"),Observation);
				return true;
			}
		if (!CompleteRecipe && !WorldSpatial::CheckModelingPlacement(*Actor,*Params,Error)) return false;
		Placement = Actor->GetDynamicMeshComponent()->GetComponentTransform();
		}
		TSharedPtr<FJsonObject> Recipe;
	if (CompleteRecipe) Recipe=MakeShared<FJsonObject>(*CompleteRecipe);
	else if (Creating)
		{
			const TSharedPtr<FJsonObject>* InputRecipe = nullptr;
			if (!Params->TryGetObjectField(TEXT("recipe"),InputRecipe))
				return Fail(TEXT("solid_recipe_missing"),TEXT("Supply the solid recipe object."),TEXT("/recipe"));
			Recipe = Parse(JsonText(*InputRecipe));
		}
		else
		{
			Recipe = Parse(State->RecipeJson);
			const TArray<TSharedPtr<FJsonValue>>* Changes = nullptr;
			if (!Recipe) return Fail(TEXT("solid_recipe_unreadable"),TEXT("Cannot read stored recipe."),TEXT("/actor_id"));
			if (!Params->TryGetArrayField(TEXT("changes"),Changes))
				return Fail(TEXT("solid_changes_required"),TEXT("Supply changes, or an empty array to recompute."),TEXT("/changes"));
			if (!ApplyRecipeEdits(Recipe,*Changes,Reason)) return Fail(TEXT("solid_patch_invalid"),Reason,TEXT("/changes"));
		}
		FString Mode = TEXT("preview");
		if (Recipe->HasField(TEXT("collision")) && !Recipe->TryGetStringField(TEXT("collision"),Mode))
			return Fail(TEXT("solid_collision_invalid"),TEXT("collision must be a usage name."),TEXT("/recipe/collision"));
		FEvaluation Evaluation{World,Placement,State};
		FDynamicMesh3 NewMesh;
		auto Facts = MakeShared<FJsonObject>();
		if (!Evaluation.Build(*Recipe,NewMesh,*Facts,Reason))
			return Fail(TEXT("solid_geometry_invalid"),Reason,TEXT("/recipe"));
		FKAggregateGeom Simple;
		if (!PrepareCollision(Mode,NewMesh,Simple,Reason))
			return Fail(TEXT("solid_collision_invalid"),Reason,TEXT("/recipe/collision"));
	if (bCheck) return true;
		UMaterialInterface* Material = nullptr;
		if (Creating)
		{
			FString MaterialRef;
			if (Params->TryGetStringField(TEXT("material_ref"),MaterialRef))
				Material = LoadObject<UMaterialInterface>(nullptr,*MaterialRef);
			else Material = ModelingMetricMaterial::Load();
			if (!Material) return Fail(TEXT("solid_material_missing"),TEXT("Cannot resolve material."),TEXT("/material_ref"));
			if (MetricColor.IsSet() && !ModelingMetricMaterial::IsMetric(Material))
			{
				Error = UeAgentModelingOps::ModelingInputFailure(TEXT("modeling_color_requires_metric_material"),
					TEXT("color applies to the built-in metric material. Set a custom material's tint through its own parameters."),
					Params, TEXT("material_ref"), MakeShared<FJsonValueString>(ModelingMetricMaterial::AssetPath()));
				Error.TargetPath = Target;
				return false;
			}
		}
		const FScopedTransaction Transaction(NSLOCTEXT("UAI","AuthorSolid","Author editable solid"));
		if (Creating)
		{
			FActorSpawnParameters Spawn;
			Spawn.ObjectFlags |= RF_Transactional;
			Spawn.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
			Spawn.OverrideLevel = World.GetCurrentLevel();
			Actor = World.SpawnActor<ADynamicMeshActor>(ADynamicMeshActor::StaticClass(),Placement,Spawn);
			if (!Actor) return Fail(TEXT("solid_actor_spawn_failed"),TEXT("Editor could not create the result actor."),TEXT("/actor_id"));
			Actor->SetActorLabel(Target);
			State = NewObject<UUeAgentModelingSolidState>(Actor,NAME_None,RF_Transactional);
			Actor->AddInstanceComponent(State);
			State->OnComponentCreated();
			State->RegisterComponent();
		}
		Actor->Modify();
		State->Modify();
		for (auto It = State->SourceMeshes.CreateIterator(); It; ++It)
			if (!Evaluation.UsedSources.Contains(It.Key())) It.RemoveCurrent();
		for (auto& Entry : Evaluation.NewSources)
		{
			UDynamicMesh* Snapshot = NewObject<UDynamicMesh>(State,NAME_None,RF_Transactional);
			Snapshot->SetMesh(MoveTemp(Entry.Value));
			State->SourceMeshes.Add(Entry.Key,Snapshot);
		}
		State->RecipeJson = JsonText(Recipe);
		State->FactsJson = JsonText(Facts);
		++State->Revision;
		UDynamicMeshComponent* Component = Actor->GetDynamicMeshComponent();
		Component->Modify();
		Component->GetDynamicMesh()->Modify();
		Component->SetDeferredCollisionUpdatesEnabled(true,false);
		const bool HasCollision = NewMesh.TriangleCount() && Mode != TEXT("preview");
		Component->SetComplexAsSimpleCollisionEnabled(HasCollision && Mode == TEXT("walkable"),false);
		Component->SetSimpleCollisionShapes(Simple,false);
		if (Creating)
		{
			Component->SetMaterial(0,Material);
			if (NewMesh.VertexCount())
			{
				const auto Bounds = NewMesh.GetBounds();
				ModelingMetricMaterial::Initialize(*Component, FBox(Bounds.Min, Bounds.Max), MetricColor);
			}
			else if (MetricColor.IsSet())
			{
				ModelingMetricMaterial::Initialize(*Component, FBox(FVector::ZeroVector, FVector::ZeroVector), MetricColor);
			}
		}
		Component->GetDynamicMesh()->SetMesh(MoveTemp(NewMesh));
		const bool Movable = Mode == TEXT("movable") || Mode == TEXT("preview");
		Component->SetMobility(Movable ? EComponentMobility::Movable : EComponentMobility::Static);
		Component->SetCollisionProfileName(HasCollision ? (Movable ? TEXT("BlockAllDynamic") : TEXT("BlockAll")) : TEXT("NoCollision"));
		Component->SetDeferredCollisionUpdatesEnabled(false,false);
		Component->UpdateCollision(false);
		Actor->MarkPackageDirty();
	if (!CompleteRecipe)
	{
		Observe(*Actor,Observation);
		WorldSpatial::PublishActorImpact(*Actor,Creating ? TEXT("actor_added") : TEXT("geometry_changed"),Observation);
	}
		return true;
	}
bool Execute(UWorld& World,const FString& Action,const TSharedPtr<FJsonObject>& Params,TSharedPtr<FJsonObject>& Observation,Contract::FDiagnostic& Error)
{ return Run(World,Action,Params,Observation,Error); }

bool ApplyRecipe(UActorComponent& Component,const TSharedPtr<const FJsonObject>& Recipe,bool bCheck,Contract::FDiagnostic& Error)
{
	auto* Actor=Cast<ADynamicMeshActor>(Component.GetOwner());
	if (!Actor || Actor->GetDynamicMeshComponent()!=&Component || !Recipe)
	{
		Error=Contract::FDiagnostic::Failure(TEXT("solid_component_required"),TEXT("Select the dynamic mesh component that owns this solid recipe."));
		return false;
	}
	auto Params=MakeShared<FJsonObject>(); Params->SetStringField(TEXT("actor_id"),Actor->GetPathName());
	TSharedPtr<FJsonObject> Observation;
	return Run(*Actor->GetWorld(),TEXT("edit_solid"),Params,Observation,Error,Recipe,bCheck);
}
}
