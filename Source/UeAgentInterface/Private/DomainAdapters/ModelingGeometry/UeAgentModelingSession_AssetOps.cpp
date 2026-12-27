#include "DomainAdapters/ModelingGeometry/UeAgentModelingSession.h"

#include "Core/AssetDurable/UeAgentPackageSave.h"
#include "Core/Contract/UeAgentDiagnostic.h"

#include "DomainAdapters/ModelingGeometry/UeAgentModelingMechanics.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Engine/World.h"
#include "Core/Contract/UeAgentMechanicsRequestContext.h"
#include "Module/UeAgentInterfaceLogger.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Components/DynamicMeshComponent.h"
#include "DynamicMesh/DynamicMesh3.h"
#include "Engine/StaticMesh.h"
#include "GameFramework/Actor.h"
#include "GeometryScript/MeshAssetFunctions.h"
#include "Materials/MaterialInterface.h"
#include "MeshDescription.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "PhysicsEngine/BodySetup.h"
#include "StaticMeshCompiler.h"
#include "UDynamicMesh.h"
#include "UObject/SavePackage.h"

namespace UE::UAI::DomainAdapters::ModelingGeometry
{
	bool FModelingSession::CreateStaticMeshAsset(const FModelingSessionRequest& Request,
		TSharedPtr<FJsonObject>& OutData, Contract::FDiagnostic& OutError)
	{
		check(IsInGameThread());
		UWorld* World = ResolveEditorWorld(OutError);
		if (!World) return false;
		auto Fail = [&](const TCHAR* Code, const TCHAR* Reason, const TCHAR* Field,
			const FString& Actual, const TCHAR* Expected)
		{
			OutError = UeAgentModelingOps::ModelingFact(Code, Reason, Field,
				MakeShared<FJsonValueString>(Actual), MakeShared<FJsonValueString>(Expected));
			return false;
		};

		FString SourceRef, Destination;
		Request.Params->TryGetStringField(TEXT("actor_id"), SourceRef);
		Request.Params->TryGetStringField(TEXT("destination_ref"), Destination);
		const FString PackageName = FPackageName::ObjectPathToPackageName(Destination);
		const FString AssetName = FPackageName::GetLongPackageAssetName(PackageName);
		const FString ObjectPath = PackageName + TEXT(".") + AssetName;
		if (!PackageName.StartsWith(TEXT("/Game/")) || !FPackageName::IsValidLongPackageName(PackageName)
			|| (Destination != PackageName && Destination != ObjectPath))
			return Fail(TEXT("modeling_asset_path_invalid"), TEXT("Supply a new /Game package or its matching object path."),
				TEXT("/destination_ref"), Destination, TEXT("/Game/Folder/Name"));

		UObject* Target = FSoftObjectPath(SourceRef).ResolveObject();
		UDynamicMeshComponent* Component = Cast<UDynamicMeshComponent>(Target);
		if (auto* Actor = Cast<AActor>(Target))
		{
			TInlineComponentArray<UDynamicMeshComponent*> Components(Actor);
			if (Components.Num() == 1) Component = Components[0];
		}
		if (!Component || !Component->GetOwner() || Component->GetWorld() != World)
			return Fail(TEXT("modeling_dynamic_component_required"), TEXT("Select an exact loaded DynamicMeshComponent or an Actor with one such component."),
				TEXT("/actor_id"), SourceRef, TEXT("current-world DynamicMesh source"));
		UDynamicMesh* Source = Component->GetDynamicMesh();
		if (!Source || !Source->GetMeshPtr() || !Source->GetMeshPtr()->TriangleCount() || Component->GetRenderMesh() != Source->GetMeshPtr())
			return Fail(TEXT("modeling_dynamic_source_unavailable"), TEXT("A nonempty source matching the component render mesh is required."),
				TEXT("/actor_id"), SourceRef, TEXT("available DynamicMesh source"));
		if (FindPackage(nullptr, *PackageName) || FPackageName::DoesPackageExist(PackageName))
			return Fail(TEXT("modeling_asset_destination_exists"), TEXT("The destination package is already loaded or exists on disk."),
				TEXT("/destination_ref"), PackageName, TEXT("unused asset package"));

		FGeometryScriptCopyMeshToAssetOptions Options;
		Options.bReplaceMaterials = true;
		Options.bUseBuildScale = false;
		Options.bEmitTransaction = false;
		Options.bDeferMeshPostEditChange = true;
		for (int32 Slot=0; Slot<FMath::Max(1,Component->GetNumMaterials()); ++Slot)
		{
			UMaterialInterface* Material = Component->GetMaterial(Slot);
			if (Material && (Material->HasAnyFlags(RF_Transient) || Material->GetOutermost() == GetTransientPackage()))
				return Fail(TEXT("modeling_material_not_persistent"), TEXT("A transient material cannot be stored on an independent mesh asset."),
					TEXT("/actor_id"), Material->GetPathName(), TEXT("persistent material"));
			Options.NewMaterials.Add(Material);
		}
		const int32 SourceTriangles = Source->GetMeshPtr()->TriangleCount();
		const int32 SourceVertices = Source->GetMeshPtr()->VertexCount();
		UPackage* Package = CreatePackage(*PackageName);
		if (!Package)
			return Fail(TEXT("modeling_asset_package_unavailable"), TEXT("Could not create the output package."), TEXT("/destination_ref"), PackageName, TEXT("writable package"));
		UStaticMesh* Mesh = NewObject<UStaticMesh>(Package, *AssetName, RF_Public | RF_Standalone | RF_Transactional);
		bool bRegistered = false;
		bool bPublished = false;
		ON_SCOPE_EXIT
		{
			if (!bPublished && !FPackageName::DoesPackageExist(PackageName))
			{
				if (bRegistered) FAssetRegistryModule::AssetDeleted(Mesh);
				Mesh->ClearFlags(RF_Public | RF_Standalone);
				Mesh->MarkAsGarbage();
				Package->SetDirtyFlag(false);
				Package->MarkAsGarbage();
			}
		};
		EGeometryScriptOutcomePins Outcome;
		UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshToStaticMesh(Source, Mesh, Options, {}, Outcome, false, nullptr);
		const FMeshDescription* Description = Mesh->GetMeshDescription(0);
		if (Outcome != EGeometryScriptOutcomePins::Success || !Description || Description->Triangles().Num() != SourceTriangles)
			return Fail(TEXT("modeling_asset_geometry_copy_failed"), TEXT("UE could not reproduce the local source triangles as LOD0."),
				TEXT("/actor_id"), SourceRef, TEXT("matching source triangle count"));

		Mesh->CreateBodySetup();
		UBodySetup* Body = Mesh->GetBodySetup();
		if (const UBodySetup* SourceBody = static_cast<const UDynamicMeshComponent*>(Component)->GetBodySetup())
			Body->CopyBodySetupProperty(SourceBody);
		Body->CollisionTraceFlag = Component->CollisionType;
		Body->AggGeom = Component->GetSimpleCollisionShapes();
		Body->DefaultInstance.SetCollisionProfileName(Component->GetCollisionProfileName());
		Body->DefaultInstance.SetObjectType(Component->GetCollisionObjectType());
		Body->DefaultInstance.SetResponseToChannels(Component->GetCollisionResponseToChannels());
		Body->DefaultInstance.SetCollisionEnabled(Component->GetCollisionEnabled(), false);
		const int32 Sections = Description->PolygonGroups().Num();
		for (int32 Index=0; Index<Sections; ++Index)
		{
			auto Info = Mesh->GetSectionInfoMap().Get(0, Index);
			Info.bEnableCollision = Component->bEnableComplexCollision;
			Mesh->GetSectionInfoMap().Set(0, Index, Info);
			Mesh->GetOriginalSectionInfoMap().Set(0, Index, Info);
		}
		Mesh->PostEditChange();
		FStaticMeshCompilingManager::Get().FinishCompilation({Mesh});
		const FString Filename = FPackageName::LongPackageNameToFilename(PackageName, FPackageName::GetAssetPackageExtension());
		FSavePackageArgs SaveArgs;
		SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
		// AssetCreated sets PKG_NewlyCreated. The first real save must follow it
		// so UE can reload the mesh during the next edit in this session.
		FAssetRegistryModule::AssetCreated(Mesh);
		bRegistered = true;
		if (!AssetDurable::TrySaveLoadedPackage(*Package, Mesh, Filename, SaveArgs, OutError)) return false;
		bPublished = true;
		OutData = MakeShared<FJsonObject>();
		OutData->SetStringField(TEXT("created_asset_path"), Mesh->GetPathName());
		OutData->SetStringField(TEXT("saved_package_path"), PackageName);
		OutData->SetStringField(TEXT("source_actor_ref"), Component->GetOwner()->GetPathName());
		OutData->SetStringField(TEXT("source_component_ref"), Component->GetPathName());
		OutData->SetNumberField(TEXT("source_vertices"), SourceVertices);
		OutData->SetNumberField(TEXT("source_triangles"), SourceTriangles);
		OutData->SetNumberField(TEXT("lod0_vertices"), Mesh->GetMeshDescription(0)->Vertices().Num());
		OutData->SetNumberField(TEXT("lod0_triangles"), Mesh->GetMeshDescription(0)->Triangles().Num());
		OutData->SetStringField(TEXT("geometry_space"), TEXT("source_component_local"));
		OutData->SetStringField(TEXT("collision_trace_flag"), StaticEnum<ECollisionTraceFlag>()->GetNameStringByValue(Body->CollisionTraceFlag));
		OutData->SetStringField(TEXT("collision_profile"), Component->GetCollisionProfileName().ToString());
		OutData->SetBoolField(TEXT("complex_collision_enabled"), Component->bEnableComplexCollision);
		OutData->SetNumberField(TEXT("simple_collision_shapes"), Body->AggGeom.GetElementCount());
		return true;
	}

	bool FModelingSession::SaveMeshAsset(
		const FModelingSessionRequest& Request,
		TSharedPtr<FJsonObject>& OutData,
		UE::UAI::Contract::FDiagnostic& OutError)
	{
		using namespace UeAgentModelingOps;
		OutData = MakeShared<FJsonObject>();

		UWorld* World = ResolveEditorWorld(OutError);
		if (!World)
		{
			return false;
		}

		FUeAgentRequestContext Context;
		Context.RequestId = Request.RequestId;
		Context.Command = Request.CommandId;
		Context.Params = Request.Params;

		TArray<AActor*> Actors;
		if (!ResolveSelectionActorsFromContext(Context, World, Actors, OutError))
		{
			return false;
		}

		TArray<FString> SavedPackagePaths;
		if (!SaveActorStaticMeshes(Actors, SavedPackagePaths, OutError))
		{
			OutError = UE::UAI::Contract::FDiagnostic::WrapFailure(TEXT("no_static_mesh_packages_saved"), OutError, TEXT("save"));
			return false;
		}

		TArray<TSharedPtr<FJsonValue>> SavedPackageValues;
		SavedPackageValues.Reserve(SavedPackagePaths.Num());
		for (const FString& PackagePath : SavedPackagePaths)
		{
			SavedPackageValues.Add(MakeShared<FJsonValueString>(PackagePath));
		}
		OutData->SetNumberField(TEXT("saved_package_count"), SavedPackagePaths.Num());
		OutData->SetArrayField(TEXT("saved_package_paths"), SavedPackageValues);
		FUeAgentInterfaceLogger::Log(
			TEXT("ModelingSaveMeshAsset req=%s saved_packages=%d"),
			*Request.RequestId,
			SavedPackagePaths.Num());
		return true;
	}
}
