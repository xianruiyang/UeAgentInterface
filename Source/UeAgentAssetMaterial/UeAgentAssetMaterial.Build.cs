using System.IO;
using UnrealBuildTool;

public class UeAgentAssetMaterial : ModuleRules
{
    public UeAgentAssetMaterial(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        PrivateDependencyModuleNames.AddRange(new[] {
            "Core", "CoreUObject", "Engine", "Json", "UnrealEd",
            "UeAgentAssetAuthoring", "UeAgentInterface"
        });
        PrivateIncludePaths.Add(Path.Combine(ModuleDirectory, "../UeAgentInterface/Private"));
    }
}
