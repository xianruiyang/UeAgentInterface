// Copyright Epic Games, Inc. All Rights Reserved.

using UnrealBuildTool;

public class UeAgentInterface : ModuleRules
{
	public UeAgentInterface(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		bUseUnity = false;
		PrivateIncludePathModuleNames.Add("UeAgentInterfaceMVVM");
		DynamicallyLoadedModuleNames.Add("UeAgentInterfaceMVVM");

		PrivateIncludePaths.AddRange(
			new string[]
			{
				System.IO.Path.Combine(EngineDirectory, "Source/Editor/MaterialEditor/Private"),
			}
		);

		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
				"CoreUObject",
				"Engine",
			}
		);

		// Cascade became a separate plugin in UE 5.9.
		if (System.IO.File.Exists(System.IO.Path.Combine(EngineDirectory, "Plugins/FX/Cascade/Source/CascadeRuntime/CascadeRuntime.Build.cs")))
		{
			PrivateDependencyModuleNames.Add("CascadeRuntime");
		}

		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				"UeAgentAssetAuthoring",
				"UnrealEd",
				"EditorFramework",
				"TypedElementFramework",
				"TypedElementRuntime",
				"ClassViewer",
				"StructViewer",
				"SubobjectDataInterface",
				"PlacementMode",
				"MainFrame",
				"GraphEditor",
				"LevelEditor",
				"ApplicationCore",
				"Slate",
				"SlateCore",
				"ToolMenus",
				"Projects",
				"Settings",
				"DeveloperSettings",
				"EngineSettings",
				"HTTP",
				"WebBrowser",
				"BuildPatchServices",
				"libzip",
				"zlib",
				"Sockets",
				"Json",
				"JsonUtilities",
				"SQLiteCore",
				"Localization",
				"ImageCore",
				"AIModule",
				"AIGraph",
				"BehaviorTreeEditor",
				"EnvironmentQueryEditor",
				"GameplayTasks",
				"RenderCore",
				"Renderer",
				"CommonMenuExtensions",
				"RHI",
				"Landscape",
				"Foliage",
				"NavigationSystem",
				"AssetRegistry",
				"Kismet",
				"KismetCompiler",
				"BlueprintEditorLibrary",
				"BlueprintGraph",
				"AnimationBlueprintLibrary",
				"AnimationCore",
				"AnimationEditor",
				"AnimationBlueprintEditor",
				"AnimGraph",
				"AdvancedPreviewScene",
				"AssetTools",
				"InterchangeCore",
				"InterchangeEngine",
				"InterchangeNodes",
				"InterchangeFactoryNodes",
				"InterchangeImport",
				"InterchangePipelines",
				"Persona",
				"StaticMeshEditor",
				"TextureEditor",
				"SkeletalMeshEditor",
				"SkeletonEditor",
				"UMG",
				"UMGEditor",
				"EnhancedInput",
				"InputBlueprintNodes",
				"InputCore",
				"PropertyEditor",
				"GameplayTags",
				"StateTreeModule",
				"StateTreeEditorModule",
				"GameplayStateTreeModule",
				"GameplayInteractionsModule",
				"SmartObjectsModule",
				"SmartObjectsEditorModule",
				"WorldConditions",
				"PropertyBindingUtils",
				"PropertyBindingUtilsEditor",
				"PhysicsCore",
				"Chaos",
				"PhysicsAssetEditor",
				"PhysicsUtilities",
				"HairStrandsCore",
				"HairStrandsEditor",
				"MaterialEditor",
				"LevelSequence",
				"LevelSequenceEditor",
				"MovieScene",
				"UniversalObjectLocator",
				"MovieSceneTools",
				"MovieSceneTracks",
				"Sequencer",
				"SequencerScriptingEditor",
				"ControlRig",
				"ControlRigDeveloper",
				"ControlRigEditor",
				"IKRig",
				"IKRigEditor",
				"FullBodyIK",
				"RigVM",
				"RigVMDeveloper",
				"RigVMEditor",
				"Niagara",
				"NiagaraEditor",
				"PCG",
				"PCGEditor",
				"AlembicImporter",
				"AlembicLibrary",
				"GeometryCache",
				"SparseVolumeTexture",
				"ComputeFramework",
				"OptimusCore",
				"MLDeformerFramework",
				"InteractiveToolsFramework",
				"EditorInteractiveToolsFramework",
				"ModelingToolsEditorMode",
				"MeshModelingTools",
				"ModelingComponents",
				"GeometryFramework",
				"GeometryCore",
				"Eigen",
				"GeometryAlgorithms",
				"DynamicMesh",
				"GeometryScriptingCore",
				"MeshConversion",
				"MeshDescription",
				"ModelingOperators",
				"ModelingOperatorsEditorOnly",
				"StaticMeshDescription",
				"MediaAssets",
				"Paper2D",
				"TextureGraph",
				"TextureGraphEngine",
				"AudioEditor",
				"AudioMixer",
				"NonRealtimeAudioRenderer",
				"SignalProcessing",
				"MetasoundEngine",
				"MetasoundEditor",
				"MetasoundFrontend",
				"DataLayerEditor",
				"WorldPartitionEditor",
				"TargetPlatform",
			}
		);

		AddEngineThirdPartyPrivateStaticDependencies(Target, "OpenSSL");
		AddEngineThirdPartyPrivateStaticDependencies(Target, "ICU");
	}
}
