// Copyright Epic Games, Inc. All Rights Reserved.

using UnrealBuildTool;

public class UeAgentAssetAuthoring : ModuleRules
{
	public UeAgentAssetAuthoring(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		PublicDependencyModuleNames.AddRange(new[] { "Core", "Json" });
		PrivateDependencyModuleNames.AddRange(new[] { "AssetRegistry", "CoreUObject" });
	}
}
