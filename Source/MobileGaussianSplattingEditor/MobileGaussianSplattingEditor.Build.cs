using UnrealBuildTool;

public class MobileGaussianSplattingEditor : ModuleRules
{
	public MobileGaussianSplattingEditor(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
				"CoreUObject",
				"Engine",
				"MobileGaussianSplattingRuntime"
			}
		);

		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				"AssetTools",
				"EditorFramework",
				"ImageWrapper",
				"Json",
				"MaterialEditor",
				"UnrealEd"
			}
		);

		AddEngineThirdPartyPrivateStaticDependencies(Target, "zlib");

		if (Target.Platform == UnrealTargetPlatform.Win64)
		{
			PublicSystemLibraries.Add("windowscodecs.lib");
		}
	}
}
