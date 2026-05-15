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
				"MaterialEditor",
				"UnrealEd"
			}
		);
	}
}
