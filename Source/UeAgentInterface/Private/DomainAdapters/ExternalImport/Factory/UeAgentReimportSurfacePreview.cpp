#include "UeAgentReimportSurfacePreview.h"

#include "DomainAdapters/WorldRead/SceneAnalysis/UeAgentSceneAnalysis.h"
#include "Dom/JsonObject.h"
#include "Editor.h"
#include "Engine/StaticMesh.h"
#include "Factories/FbxStaticMeshImportData.h"
#include "InterchangeAssetImportData.h"
#include "InterchangeCommonPipelineDataFactoryNode.h"
#include "InterchangeGenericAssetsPipeline.h"
#include "InterchangeManager.h"
#include "InterchangeMeshNode.h"
#include "InterchangeSceneNode.h"
#include "InterchangeSourceData.h"
#include "InterchangeStaticMeshFactoryNode.h"
#include "InterchangeStaticMeshLodDataNode.h"
#include "InterchangeTranslatorBase.h"
#include "Mesh/InterchangeMeshHelper.h"
#include "Mesh/InterchangeMeshPayloadInterface.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Nodes/InterchangeBaseNodeContainer.h"
#include "InterchangeResultsContainer.h"
#include "StaticMeshOperations.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectHash.h"

namespace UE::UAI::DomainAdapters::ExternalImport::Factory
{
	TSharedPtr<FJsonObject> PreviewReimportSurfaces(UStaticMesh& Target, const FString& Source,
		const FString& Mode, int32 TriangleBudget)
	{
		const double Started=FPlatformTime::Seconds();
		auto Unavailable=[&](const TCHAR* Reason) {
			auto Report=MakeShared<FJsonObject>();
			Report->SetStringField(TEXT("state"),TEXT("proposed"));
			Report->SetStringField(TEXT("presence"),TEXT("undetermined"));
			Report->SetStringField(TEXT("reason"),Reason);
			Report->SetBoolField(TEXT("region_coverage_complete"),false);
			Report->SetNumberField(TEXT("preflight_ms"),(FPlatformTime::Seconds()-Started)*1000);
			return Report;
		};
		if ((Mode!=TEXT("exists") && Mode!=TEXT("fragments")) || TriangleBudget<1) return Unavailable(TEXT("invalid_surface_overlap_options"));
		UWorld* World=GEditor?GEditor->GetEditorWorldContext().World():nullptr;
		if (!World || Target.IsCompiling()) return Unavailable(TEXT("editor_world_or_ready_mesh_unavailable"));
		if (!UInterchangeManager::IsInterchangeImportEnabled() || !FPaths::GetExtension(Source).Equals(TEXT("fbx"),ESearchCase::IgnoreCase))
			return Unavailable(TEXT("source_is_not_an_interchange_fbx_asset_reimport"));
		const auto* Data=Cast<UInterchangeAssetImportData>(Target.GetAssetImportData());
		TStrongObjectPtr<UInterchangeResultsContainer> Messages(NewObject<UInterchangeResultsContainer>());
		TStrongObjectPtr<UStaticMesh> Migration;
		if (!Data)
		{
			auto* Legacy=Cast<UFbxStaticMeshImportData>(Target.GetAssetImportData());
			if (!Legacy || Legacy->GetClass()!=UFbxStaticMeshImportData::StaticClass() || Legacy->bImportAsScene)
				return Unavailable(TEXT("unsupported_static_mesh_reimport_metadata"));
			// The data-only converter uses the import-UI path, which omits mesh-specific
			// options such as CombineMeshes. Run the actual migration on detached metadata
			// owned by an empty, same-named transient object. No asset geometry is copied.
			Migration.Reset(NewObject<UStaticMesh>(Messages.Get(),Target.GetFName(),RF_Transient));
			Migration->bAutoComputeLODScreenSize=Target.bAutoComputeLODScreenSize;
			Migration->SetAssetImportData(DuplicateObject(Legacy,Migration.Get()));
			UInterchangeManager::GetInterchangeManager().ConvertImportData(Migration.Get(),TEXT("fbx"));
			Data=Cast<UInterchangeAssetImportData>(Migration->GetAssetImportData());
		}
		if (!Data || !Data->SceneImportAsset.IsNull()) return Unavailable(TEXT("unsupported_static_mesh_reimport_metadata"));
		// Only native geometry-producing pipelines audited for side-effect-free graph
		// preparation may run here. Asset factories, persistence and user scripts never run.
		UInterchangeGenericAssetsPipeline* SavedPipeline=nullptr;
		for (UObject* Item:Data->GetPipelines())
		{
			if (!Item || Item->GetClass()!=UInterchangeGenericAssetsPipeline::StaticClass() || SavedPipeline)
				return Unavailable(TEXT("custom_reimport_pipeline_unpredicted"));
			SavedPipeline=CastChecked<UInterchangeGenericAssetsPipeline>(Item);
		}
		if (!SavedPipeline) return Unavailable(TEXT("saved_reimport_pipeline_unavailable"));
		TArray<UObject*> Subobjects;
		GetObjectsWithOuter(SavedPipeline,Subobjects,true);
		for (const UObject* Object:Subobjects)
			if (Object->IsA<UInterchangePipelineBase>() && Object->GetClass()->GetOutermost()->GetName()!=TEXT("/Script/InterchangePipelines"))
				return Unavailable(TEXT("custom_reimport_subpipeline_unpredicted"));
		using namespace UE::Interchange;
		FScopedSourceData SourceData(Source);
		TStrongObjectPtr<UInterchangeTranslatorBase> Translator(
			UInterchangeManager::GetInterchangeManager().GetTranslatorForSourceData(SourceData.GetSourceData()));
		auto* Payloads=Cast<IInterchangeMeshPayloadInterface>(Translator.Get());
		if (!Payloads || Translator->GetClass()->GetPathName()!=TEXT("/Script/InterchangeImport.InterchangeFbxTranslator"))
			return Unavailable(TEXT("native_fbx_payload_unavailable"));
		ON_SCOPE_EXIT { Translator->ReleaseSource(); Translator->ImportFinish(); };
		Translator->SetResultsContainer(Messages.Get());
		if (const auto* Settings=Data->GetTranslatorSettings()) Translator->SetSettings(Settings);
		FScopedBaseNodeContainer Container;
		auto* Graph=Container.GetBaseNodeContainer();
		if (!Translator->Translate(*Graph)) return Unavailable(TEXT("candidate_translation_failed"));
		const double Translated=FPlatformTime::Seconds();
		TStrongObjectPtr<UInterchangeGenericAssetsPipeline> Pipeline(DuplicateObject(SavedPipeline,GetTransientPackage()));
		FInterchangePipelineContextParams Context;
		Context.ContextType=EInterchangePipelineContext::AssetReimport;
		Context.ReimportAsset=&Target;
		Context.BaseNodeContainer=Graph;
		Pipeline->SetResultsContainer(Messages.Get());
		Pipeline->ContentImportPath=FPackageName::GetLongPackagePath(Target.GetOutermost()->GetName());
		Pipeline->AdjustSettingsForContext(Context);
		Pipeline->ScriptedExecutePipeline(Graph,{SourceData.GetSourceData()},Pipeline->ContentImportPath);
		auto* Factory=Cast<UInterchangeStaticMeshFactoryNode>(Graph->GetNode(Data->NodeUniqueID));
		if (!Factory)
		{
			TArray<FString> MeshFactories;
			Graph->GetNodeUIDsOfType<UInterchangeStaticMeshFactoryNode>(MeshFactories);
			// Native ShouldReimportFactoryNode matches a sole class-compatible factory
			// independently of its UID, including newly migrated legacy FBX assets.
			if (MeshFactories.Num()==1) Factory=Cast<UInterchangeStaticMeshFactoryNode>(Graph->GetNode(MeshFactories[0]));
		}
		if (!Factory || !Factory->IsEnabled()) return Unavailable(TEXT("candidate_target_factory_node_unresolved"));
		TArray<FString> Lods;
		Factory->GetLodDataUniqueIds(Lods);
		const auto* Lod=Lods.IsEmpty()?nullptr:Cast<UInterchangeStaticMeshLodDataNode>(Graph->GetNode(Lods[0]));
		if (!Lod) return Unavailable(TEXT("candidate_source_lod0_unavailable"));
		TArray<FString> Parts;
		Lod->GetMeshUids(Parts);
		bool Bake=false, Pivot=false;
		FTransform Offset;
		if (auto* Common=UInterchangeCommonPipelineDataFactoryNode::GetUniqueInstance(Graph))
		{
			Common->GetCustomGlobalOffsetTransform(Offset);
			Common->GetBakeMeshes(Bake);
			if (!Bake) Common->GetBakePivotMeshes(Pivot);
		}
		FMeshDescription Combined;
		bool KeepSectionsSeparate=false;
		Factory->GetCustomKeepSectionsSeparate(KeepSectionsSeparate);
		TSet<FString> Seen;
		FAttributeStorage Attributes;
		UInterchangeMeshFactoryNode::CopyPayloadKeyStorageAttributes(Factory,Attributes);
		for (const FString& Id:Parts)
		{
			const UInterchangeBaseNode* Node=Graph->GetNode(Id);
			const auto* Mesh=Cast<UInterchangeMeshNode>(Node);
			FTransform Transform=Bake?Offset:FTransform::Identity;
			if (const auto* Scene=Cast<UInterchangeSceneNode>(Node))
			{
				FString Dependency;
				Scene->GetCustomAssetInstanceUid(Dependency);
				Mesh=Cast<UInterchangeMeshNode>(Graph->GetNode(Dependency));
				if (Bake && !Scene->GetCustomGlobalTransform(Graph,Offset,Transform))
					return Unavailable(TEXT("candidate_scene_node_transform_unresolved"));
				UE::Interchange::Private::MeshHelper::AddSceneNodeGeometricAndPivotToGlobalTransform(Transform,Scene,Bake,Pivot);
			}
			if (!Mesh || !Mesh->GetPayLoadKey().IsSet()) return Unavailable(TEXT("candidate_mesh_payload_key_missing"));
			const auto Key=Mesh->GetPayLoadKey().GetValue();
			const FString Instance=Key.UniqueId+FInterchangeMeshPayLoadKey::GetTransformString(Transform);
			if (Seen.Contains(Instance)) continue;
			Seen.Add(Instance);
			Attributes.RegisterAttribute(FAttributeKey{MeshPayload::Attributes::MeshGlobalTransform},Transform);
			auto Payload=Payloads->GetMeshPayloadData(Key,Attributes);
			if (!Payload.IsSet() || Payload->MeshDescription.IsEmpty()) return Unavailable(TEXT("candidate_mesh_payload_unavailable"));
			if (Combined.IsEmpty()) Combined=MoveTemp(Payload->MeshDescription);
			else
			{
				FStaticMeshOperations::FAppendSettings Append;
				if (KeepSectionsSeparate)
					Append.PolygonGroupsDelegate=FAppendPolygonGroupsDelegate::CreateStatic(&UE::Interchange::Private::MeshHelper::RemapPolygonGroups);
				FStaticMeshOperations::AppendMeshDescription(Payload->MeshDescription,Combined,Append);
			}
		}
		if (Combined.IsEmpty()) return Unavailable(TEXT("candidate_source_lod0_empty"));
		const double Ready=FPlatformTime::Seconds();
		auto Report=SceneAnalysis::InspectStaticMeshReplacement(*World,Target,Combined,Mode,TriangleBudget);
		Report->SetStringField(TEXT("state"),TEXT("proposed"));
		Report->SetStringField(TEXT("candidate_representation"),TEXT("native_interchange_fbx_source_lod0"));
		Report->SetNumberField(TEXT("source_translate_ms"),(Translated-Started)*1000);
		Report->SetNumberField(TEXT("pipeline_payload_ms"),(Ready-Translated)*1000);
		Report->SetNumberField(TEXT("preflight_ms"),(FPlatformTime::Seconds()-Started)*1000);
		return Report;
	}
}
