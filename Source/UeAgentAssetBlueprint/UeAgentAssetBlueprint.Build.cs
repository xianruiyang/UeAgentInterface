using System.IO;
using UnrealBuildTool;

public class UeAgentAssetBlueprint : ModuleRules
{
    public UeAgentAssetBlueprint(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        PrivateDependencyModuleNames.AddRange(new[] {
            "Core", "CoreUObject", "Engine", "Json", "BlueprintGraph", "EnhancedInput", "InputBlueprintNodes", "UnrealEd", "Kismet",
            "UeAgentAssetAuthoring", "UeAgentInterface", "UMG", "UMGEditor", "MovieScene"
        });
        PrivateIncludePaths.Add(Path.Combine(ModuleDirectory, "../UeAgentInterface/Private"));
    }
}
