#include "DomainAdapters/AssetSimple/UeAgentReflectionAssetHjson.h"
#include "Utilities/UeAgentCascadeTypes.h"

#include "Core/Contract/UeAgentDiagnostic.h"

#include "Composition/HjsonImport/UeAgentReflectionRootPropertyImport.h"
#include "Core/Contract/UeAgentCommandJson.h"
#include "Core/HjsonWorkspace/DomainAuthoring/UeAgentDomainHjsonAuthoringKit.h"
#include "Domains/Reflection/Authoring/UeAgentReflectionAuthoringDescriptors.h"
#include "Domains/Reflection/Authoring/UeAgentReflectionAuthoringRegistration.h"
#include "UObject/Class.h"
#include "UObject/UObjectGlobals.h"

namespace UE::UAI::DomainAdapters::AssetSimple
{
	const TArray<FReflectionAssetHjsonConfig>& ReflectionAssetHjsonConfigs()
	{
		static const TArray<FReflectionAssetHjsonConfig> Configs={
			{TEXT("pcg_data_asset"), TEXT("/Script/PCG.PCGDataAsset"), TEXT("pcg-data-asset"), {}},
			{TEXT("mesh_deformer_collection"), TEXT("/Script/Engine.MeshDeformerCollection"), TEXT("mesh-deformer-collection"), {}},
			{TEXT("deformer_source"), TEXT("/Script/OptimusCore.OptimusSource"), TEXT("deformer-source"), {}},
			{TEXT("ml_deformer"), TEXT("/Script/MLDeformerFramework.MLDeformerAsset"), TEXT("ml-deformer"), {}},
			{TEXT("material_parameter_collection"), TEXT("/Script/Engine.MaterialParameterCollection"), TEXT("material-parameter-collection"), {}},
			{TEXT("material_function_instance"), TEXT("/Script/Engine.MaterialFunctionInstance"), TEXT("material-function-instance"), {}},
			{TEXT("material_layer_instance"), TEXT("/Script/Engine.MaterialFunctionMaterialLayerInstance"), TEXT("material-layer-instance"), {}},
			{TEXT("material_layer_blend_instance"), TEXT("/Script/Engine.MaterialFunctionMaterialLayerBlendInstance"), TEXT("material-layer-blend-instance"), {}},
			{TEXT("physics_asset"), TEXT("/Script/Engine.PhysicsAsset"), TEXT("physics-asset"), {}},
			{TEXT("static_mesh"), TEXT("/Script/Engine.StaticMesh"), TEXT("static-mesh"), {}},
			{TEXT("skeletal_mesh"), TEXT("/Script/Engine.SkeletalMesh"), TEXT("skeletal-mesh"), {}},
			{TEXT("render_target"), TEXT("/Script/Engine.TextureRenderTarget2D"), TEXT("render-target-2d"), {}},
			{TEXT("runtime_virtual_texture"), TEXT("/Script/Engine.RuntimeVirtualTexture"), TEXT("runtime-virtual-texture"), {}},
			{TEXT("sparse_volume_texture"), TEXT("/Script/Engine.StreamableSparseVolumeTexture"), TEXT("sparse-volume-texture"), {}},
			{TEXT("subuv_animation"), UeAgentCascade::SubUVAnimation, TEXT("subuv-animation"), {}},
			{TEXT("texture_collection"), TEXT("/Script/Engine.TextureCollection"), TEXT("texture-collection"), {}},
			{TEXT("texture_2d"), TEXT("/Script/Engine.Texture2D"), TEXT("texture-2d"), {}},
			{TEXT("sound_wave"), TEXT("/Script/Engine.SoundWave"), TEXT("sound-wave"), {}},
			{TEXT("texture_array"), TEXT("/Script/Engine.Texture2DArray"), TEXT("texture-2d-array"), {}},
			{TEXT("texture_cube_array"), TEXT("/Script/Engine.TextureCubeArray"), TEXT("texture-cube-array"), {}},
			{TEXT("texture_cube"), TEXT("/Script/Engine.TextureCube"), TEXT("texture-cube"), {}},
			{TEXT("volume_texture"), TEXT("/Script/Engine.VolumeTexture"), TEXT("volume-texture"), {}},
			{TEXT("data_object"), TEXT("/Script/Engine.DataAsset"), TEXT("data-object"), {}},
			{TEXT("physical_material"), TEXT("/Script/PhysicsCore.PhysicalMaterial"), TEXT("physical-material"), {}},
			{TEXT("input_action"), TEXT("/Script/EnhancedInput.InputAction"), TEXT("input-action"), {TEXT("PlayerMappableKeySettings"), TEXT("Triggers"), TEXT("Modifiers")}},
			{TEXT("input_mapping_context"), TEXT("/Script/EnhancedInput.InputMappingContext"), TEXT("input-mapping-context"), {TEXT("Mappings")}},
			{TEXT("specular_profile"), TEXT("/Script/Engine.SpecularProfile"), TEXT("specular-profile"), {}},
			{TEXT("media_player"), TEXT("/Script/MediaAssets.MediaPlayer"), TEXT("media-player"), {}},
			{TEXT("media_source"), TEXT("/Script/MediaAssets.FileMediaSource"), TEXT("media-source"), {}},
			{TEXT("media_texture"), TEXT("/Script/MediaAssets.MediaTexture"), TEXT("media-texture"), {}},
			{TEXT("paper_flipbook"), TEXT("/Script/Paper2D.PaperFlipbook"), TEXT("paper-flipbook"), {}},
			{TEXT("paper_sprite"), TEXT("/Script/Paper2D.PaperSprite"), TEXT("paper-sprite"), {}},
			{TEXT("paper_sprite_atlas"), TEXT("/Script/Paper2D.PaperSpriteAtlas"), TEXT("paper-sprite-atlas"), {}},
			{TEXT("paper_tileset"), TEXT("/Script/Paper2D.PaperTileSet"), TEXT("paper-tileset"), {}},
			{TEXT("sound_attenuation"), TEXT("/Script/Engine.SoundAttenuation"), TEXT("sound-attenuation"), {}},
			{TEXT("sound_concurrency"), TEXT("/Script/Engine.SoundConcurrency"), TEXT("sound-concurrency"), {}},
			{TEXT("sound_class"), TEXT("/Script/Engine.SoundClass"), TEXT("sound-class"), {}},
			{TEXT("sound_submix"), TEXT("/Script/Engine.SoundSubmix"), TEXT("sound-submix"), {}},
			{TEXT("sound_mix"), TEXT("/Script/Engine.SoundMix"), TEXT("sound-mix"), {}},
			{TEXT("audio_effect_preset"), TEXT("/Script/AudioMixer.SubmixEffectSubmixEQPreset"), TEXT("submix-eq-preset"), {}},
			{TEXT("curve_vector"), TEXT("/Script/Engine.CurveVector"), TEXT("curve-vector"), {}},
			{TEXT("curve_float"), TEXT("/Script/Engine.CurveFloat"), TEXT("curve-float"), {}},
			{TEXT("curve_linear_color"), TEXT("/Script/Engine.CurveLinearColor"), TEXT("curve-linear-color"), {}}};
		return Configs;
	}
	using namespace HjsonWorkspace;
	using namespace HjsonWorkspace::DomainAuthoring;
	namespace
	{
		class FProvider final : public IImportInitializationDomainProvider
		{
		public:
			explicit FProvider(FReflectionAssetHjsonConfig InConfig) : Config(MoveTemp(InConfig)), ProviderId(Config.ProviderName + TEXT("-domain-provider")), RootType(Config.RootType), ContractId(TEXT("uai.init.") + Config.ProfileId + TEXT(".root/1")) {}
			const FString& GetProviderId() const override { return ProviderId; }
			bool IsFallbackProvider() const override
			{
				const auto* Profile = UeAgentReflectionAuthoring::FindProfileByTypeId(Config.ProfileId);
				return Profile && Profile->bFallbackDomain;
			}
			bool SupportsNativeOwnedCreationContext(const FString& OwnerType, const FString& PropertyPath) const override
			{
				return OwnerType == RootType && Config.OwnedProperties.Contains(PropertyPath);
			}
			bool Matches(const FImportInitializationDomainRequest& Request) const override
			{
				if (Request.GetRole() != EInitializationNodeRole::RootTarget) return false;
				const auto* Profile = UeAgentReflectionAuthoring::FindProfileByTypeId(Config.ProfileId);
				if (Profile && Profile->AcceptsConcreteClass)
					return Profile->AcceptsConcreteClass(FindObject<UClass>(nullptr, *Request.GetRootTypeIdentity()));
				return Request.GetRootTypeIdentity() == RootType;
			}
			bool TryResolveInitializationContract(const FImportInitializationDomainRequest& Request,
				FString& OutId, FWorkspaceError& Error) const override
			{
				OutId.Reset(); Error.Reset();
				if (!Matches(Request)) return false;
				OutId = ContractId; return true;
			}
			bool TryExecute(const FImportInitializationDomainRequest& Request,
				const FString& SelectedContract, FImportInitializationDomainResponse& Response,
				FWorkspaceError& Error) const override
			{
				Response = {}; Error.Reset();
				if (!Matches(Request) || SelectedContract != ContractId)
				{
					auto Detail = UE::UAI::Contract::FDiagnostic::Failure(Config.ProfileId + TEXT("_hjson_contract_not_executable"),
						!Matches(Request) ? TEXT("The request target type or initialization role is not supported by this reflection asset provider.")
							: TEXT("The selected initialization contract does not match this reflection asset provider."), TEXT("domain_execute"));
					Detail.TargetPath = Request.GetTargetIdentity();
					Detail.InternalContext = SelectedContract;
					Detail.SourceKind = TEXT("native_result");
					Error.SetFailure(MoveTemp(Detail));
					return false;
				}
				const FString& Target = Request.GetTargetIdentity();
				UE::UAI::Contract::FDiagnostic RegistrationError;
				if (!UeAgentReflectionAuthoring::RegisterAuthoring(RegistrationError))
				{
					Error.SetFailure(MoveTemp(RegistrationError), Target);
					return false;
				}
				const auto* Profile = UeAgentReflectionAuthoring::FindProfileByTypeId(Config.ProfileId);
				if (!Profile)
				{
					auto Detail = UE::UAI::Contract::FDiagnostic::Failure(Config.ProfileId + TEXT("_profile_missing"),
						TEXT("The reflection asset authoring profile is not registered."), TEXT("domain_execute"));
					Detail.TargetPath = Target;
					Detail.InternalContext = Config.ProfileId;
					Detail.SourceKind = TEXT("native_result");
					Error.SetFailure(MoveTemp(Detail));
					return false;
				}
				FString Payload;
				if (Request.GetCommandId() == TEXT("content_graph.export_workspace"))
				{
					TSharedPtr<FJsonObject> Params; UE::UAI::Contract::FDiagnostic ParseError; FString Path;
					if (!CommandContract::Json::TryParseObject(Request.GetCanonicalParamsJson(), Params, ParseError)
						|| !Params || !Params->TryGetStringField(TEXT("workspace_path"), Path) || Path.IsEmpty())
					{ Error.SetFailure(ParseError.IsValid() ? MoveTemp(ParseError) : UE::UAI::Contract::FDiagnostic::Failure(Config.ProfileId + TEXT("_export_path_required"), TEXT("workspace_path must be a non-empty string."), TEXT("workspace_export")), Target); return false; }
					if (!Composition::HjsonImport::TryExportReflectionRootWorkspace(*Profile, Target, Path, Payload, Error,
						Request.GetWorkspaceExportPreparation().Get())) return false;
					Response = FImportInitializationDomainResponse(MoveTemp(Payload), true);
					return Response.IsValid();
				}
				if (Request.GetCommandId() != TEXT("content_graph.import_workspace"))
				{
					auto Detail = UE::UAI::Contract::FDiagnostic::Failure(Config.ProfileId + TEXT("_hjson_command_not_supported"),
						TEXT("This reflection asset provider supports only workspace export and import."), TEXT("domain_execute"));
					Detail.CandidateName = Request.GetCommandId();
					Detail.TargetPath = Target;
					Error.SetFailure(MoveTemp(Detail));
					return false;
				}
				FResolvedDomainHjsonDocument Document;
				if (!TryDecodeResolvedDocument(Target, Request.GetCanonicalParamsJson(),
					FDomainHjsonDocumentContract(Config.ProfileId, TEXT("uai.") + Config.ProfileId + TEXT(".edit/1"), Request.GetRootTypeIdentity()),
					Document, Error)) return false;
				FScopedDomainHjsonDiagnosticSource DiagnosticSource(Document, Error);
				if (!Document.bSemanticWorkspaceDirectory || !Document.SemanticWorkspace.IsValid())
				{
					auto Detail = UE::UAI::Contract::FDiagnostic::Failure(Config.ProfileId + TEXT("_semantic_workspace_required"),
						TEXT("Reflection asset import requires a resolved exported semantic workspace directory."), TEXT("document_restore"));
					Detail.TargetPath = Target;
					Detail.SourceKind = TEXT("command_input");
					Detail.Source.JsonPath = TEXT("/source");
					Error.SetFailure(MoveTemp(Detail));
					return false;
				}
				if (!Composition::HjsonImport::TryImportReflectionWorkspace(*Profile,
					Document.SemanticWorkspace.ToSharedRef(),
					{ProviderId, Target, ObjectPathFromPackageIdentity(Target), Config.ProviderName + TEXT("-semantic"),
					 (Config.ProfileId + TEXT("_prepare_failed")), (Config.ProfileId + TEXT("_apply_failed")), (Config.ProfileId + TEXT("_readback_invalid")),
					 (Config.ProfileId + TEXT("_compile_not_settled"))},
					[](TArray<TSharedPtr<FJsonValue>>&) {}, Payload, Error)) return false;
				Response = FImportInitializationDomainResponse(MoveTemp(Payload), false);
				return Response.IsValid();
			}
		private:
			FReflectionAssetHjsonConfig Config;
			FString ProviderId, RootType, ContractId;
		};
	}
	TSharedRef<IImportInitializationDomainProvider> CreateReflectionAssetHjsonProvider(FReflectionAssetHjsonConfig Config)
	{
		return MakeShared<FProvider>(MoveTemp(Config));
	}
}
