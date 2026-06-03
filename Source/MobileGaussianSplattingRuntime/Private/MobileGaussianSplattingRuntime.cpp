#include "MobileGaussianSplattingRuntime.h"

#include "HAL/IConsoleManager.h"
#include "Interfaces/IPluginManager.h"
#include "MobileGaussianSplattingGpuRenderer.h"
#include "Misc/App.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "RenderCore.h"
#include "RendererInterface.h"
#include "ShaderCore.h"

#if PLATFORM_ANDROID
#include <android/log.h>
#endif

DEFINE_LOG_CATEGORY(LogMobileGS);
DEFINE_LOG_CATEGORY(LogMobileGSAsset);
DEFINE_LOG_CATEGORY(LogMobileGSRender);
DEFINE_LOG_CATEGORY(LogMobileGSAndroid);
DEFINE_LOG_CATEGORY(LogMobileGSObs);

namespace MobileGS
{
	enum class EQualityProfile : int32
	{
		Low = 0,
		Balanced = 1,
		Quality = 2,
		DebugMax = 3,
		Adaptive60 = 4
	};

	enum class ESortPolicy : int32
	{
		ChunkOrder = 0,
		ViewThreshold = 1,
		EveryFrameHighQuality = 2
	};

	struct FEffectivePolicy
	{
		int32 QualityProfile = 4;
		int32 DeviceTier = 0;
		int32 VisibleSplats = 500000;
		int64 ResidentBytes = 32ll * 1024ll * 1024ll;
		float MaxProjectedRadius = 32.0f;
		float MinAlpha = 4.0f / 255.0f;
		float MinContribution = 2.0f;
		float MinPixelRadius = 0.5f;
		float SplatScale = 1.0f;
		float MaxOverdrawProxy = 9000000.0f;
		int32 SortPolicy = 1;
		float SortMinIntervalMs = 250.0f;
		float SortViewAngleThresholdDeg = 2.0f;
		float SortViewDistanceThreshold = 20.0f;
		float SortActorTransformThreshold = 1.0f;
		int32 CameraChunkMode = 0;
		float CameraChunkRadius = 1500.0f;
		float CameraChunkMoveThreshold = 400.0f;
		float CameraChunkTickInterval = 0.25f;
		int32 ReferenceParityMode = 0;
	};

	static int32 GEnable = 1;
	static int32 GDeviceTier = 0;
	static int32 GDiagnosticsLevel = 1;
	static int32 GQualityProfile = 4;
	static int32 GMaxVisibleSplats = 0;
	static int32 GMaxResidentBytes = 0;
	static float GMaxProjectedRadius = 0.0f;
	static float GMinAlpha = -1.0f;
	static float GMinContribution = -1.0f;
	static float GMinPixelRadius = -1.0f;
	static float GSplatScale = 0.0f;
	static float GMaxOverdrawProxy = 0.0f;
	static int32 GSortMode = 0;
	static int32 GSortPolicy = 1;
	static float GSortMinIntervalMs = 250.0f;
	static float GSortViewAngleThresholdDeg = 2.0f;
	static float GSortViewDistanceThreshold = 20.0f;
	static float GSortActorTransformThreshold = 1.0f;
	static int32 GCameraChunkMode = 0;
	static float GCameraChunkRadius = 1500.0f;
	static float GCameraChunkMoveThreshold = 400.0f;
	static float GCameraChunkTickInterval = 0.25f;
	static int32 GRenderBackend = 1;
	static int32 GGpuDebugMode = 0;
	static int32 GReferenceParityMode = 0;
	static FString GTestAssetPath;
	static int32 GTransformPath = 0;
	static float GScreenErrorScale = 640.0f;
	static int32 GDepthBucketSize = 256;

	static FAutoConsoleVariableRef CVarEnable(
		TEXT("r.MobileGS.Enable"),
		GEnable,
		TEXT("Enables the Mobile Gaussian Splatting runtime. 0=disabled, 1=enabled."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarDeviceTier(
		TEXT("r.MobileGS.DeviceTier"),
		GDeviceTier,
		TEXT("Mobile GS device tier. 0=low Android Vulkan, 1=mid, 2=high/desktop preview."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarDiagnosticsLevel(
		TEXT("r.MobileGS.Diagnostics.Level"),
		GDiagnosticsLevel,
		TEXT("Mobile GS diagnostics level. 0=off, 1=default, 2=investigate, 3=verbose, 4=trace."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarQualityProfile(
		TEXT("r.MobileGS.QualityProfile"),
		GQualityProfile,
		TEXT("Runtime quality profile. 0=Low, 1=Balanced, 2=Quality, 3=DebugMax, 4=Adaptive60."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarMaxVisibleSplats(
		TEXT("r.MobileGS.MaxVisibleSplats"),
		GMaxVisibleSplats,
		TEXT("Hard visible splat budget used by the Tier 0 renderer path. <=0 uses the active quality profile."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarMaxResidentBytes(
		TEXT("r.MobileGS.MaxResidentBytes"),
		GMaxResidentBytes,
		TEXT("Maximum resident compact page bytes owned by Mobile GS. <=0 uses the active quality profile."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarMaxProjectedRadius(
		TEXT("r.MobileGS.MaxProjectedRadius"),
		GMaxProjectedRadius,
		TEXT("Maximum projected splat radius in pixels before Tier 0 clamps or discards. <=0 uses the active quality profile."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarMinAlpha(
		TEXT("r.MobileGS.MinAlpha"),
		GMinAlpha,
		TEXT("Minimum alpha threshold for low-tier splat discard. <0 uses the active quality profile."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarMinContribution(
		TEXT("r.MobileGS.MinContribution"),
		GMinContribution,
		TEXT("Minimum projected contribution threshold. <0 uses the active quality profile."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarMinPixelRadius(
		TEXT("r.MobileGS.MinPixelRadius"),
		GMinPixelRadius,
		TEXT("Minimum projected splat radius in pixels. <0 uses the active quality profile."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarSplatScale(
		TEXT("r.MobileGS.SplatScale"),
		GSplatScale,
		TEXT("Global projected splat footprint scale. <=0 uses the active quality profile."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarMaxOverdrawProxy(
		TEXT("r.MobileGS.MaxOverdrawProxy"),
		GMaxOverdrawProxy,
		TEXT("Soft visible selection overdraw proxy budget. <=0 uses the active quality profile."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarSortMode(
		TEXT("r.MobileGS.SortMode"),
		GSortMode,
		TEXT("Sort mode. 0=budgeted importance, 1=coarse depth buckets, 2=near-to-far budget fill, 3=full-sort placeholder high tier."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarSortPolicy(
		TEXT("r.MobileGS.SortPolicy"),
		GSortPolicy,
		TEXT("GPU visible-index sort policy. 0=keep chunk order, 1=view-threshold sort, 2=sort every frame/high quality."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarSortMinIntervalMs(
		TEXT("r.MobileGS.SortMinIntervalMs"),
		GSortMinIntervalMs,
		TEXT("Minimum time between threshold-based visible-index sort rebuilds."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarSortViewAngleThresholdDeg(
		TEXT("r.MobileGS.SortViewAngleThresholdDeg"),
		GSortViewAngleThresholdDeg,
		TEXT("View direction angle delta in degrees that triggers threshold sort rebuild."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarSortViewDistanceThreshold(
		TEXT("r.MobileGS.SortViewDistanceThreshold"),
		GSortViewDistanceThreshold,
		TEXT("View origin movement in Unreal units that triggers threshold sort rebuild."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarSortActorTransformThreshold(
		TEXT("r.MobileGS.SortActorTransformThreshold"),
		GSortActorTransformThreshold,
		TEXT("Component transform translation delta in Unreal units that triggers threshold sort rebuild."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarCameraChunkMode(
		TEXT("r.MobileGS.CameraChunkMode"),
		GCameraChunkMode,
		TEXT("Runtime camera-near chunk selection. 0=disabled, 1=select full-quality chunks around the active camera."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarCameraChunkRadius(
		TEXT("r.MobileGS.CameraChunkRadius"),
		GCameraChunkRadius,
		TEXT("Radius in component-local Unreal units for camera-near full-quality chunk selection."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarCameraChunkMoveThreshold(
		TEXT("r.MobileGS.CameraChunkMoveThreshold"),
		GCameraChunkMoveThreshold,
		TEXT("Camera movement in Unreal units that refreshes camera-near chunk selection."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarCameraChunkTickInterval(
		TEXT("r.MobileGS.CameraChunkTickInterval"),
		GCameraChunkTickInterval,
		TEXT("Component tick interval in seconds while camera-near chunk selection is active."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarRenderBackend(
		TEXT("r.MobileGS.RenderBackend"),
		GRenderBackend,
		TEXT("Render backend. -1=legacy dynamic mesh fallback, 0=persistent local vertex buffers, 1=compact GPU procedural expansion."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarGpuDebugMode(
		TEXT("r.MobileGS.GpuDebugMode"),
		GGpuDebugMode,
		TEXT("GPU renderer debug mode. 0=normal, 1=screen-space splat grid, 2=projected-center fixed markers."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarReferenceParityMode(
		TEXT("r.MobileGS.ReferenceParityMode"),
		GReferenceParityMode,
		TEXT("Reference GSplat diagnostic path. 0=mobile policy, 1=Spark/PlayCanvas-like footprint, alpha, and selection thresholds."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarTestAssetPath(
		TEXT("r.MobileGS.TestAssetPath"),
		GTestAssetPath,
		TEXT("Optional soft object path loaded by Mobile GS components without an assigned asset. Test harness only."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarTransformPath(
		TEXT("r.MobileGS.TransformPath"),
		GTransformPath,
		TEXT("Tier 0 transform path. 0=direct preview projection, 1=compact CPU transform staging prototype."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarScreenErrorScale(
		TEXT("r.MobileGS.ScreenErrorScale"),
		GScreenErrorScale,
		TEXT("View-independent Phase 6 chunk screen-error scale. Higher values keep more small/far chunks."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarDepthBucketSize(
		TEXT("r.MobileGS.DepthBucketSize"),
		GDepthBucketSize,
		TEXT("Coarse local-depth bucket size used for chunk ordering. Larger buckets reduce ordering churn."),
		ECVF_Default);

	static FEffectivePolicy GetProfileDefaults()
	{
		FEffectivePolicy Policy;
		Policy.QualityProfile = FMath::Clamp(GQualityProfile, 0, 4);
		Policy.DeviceTier = FMath::Clamp(GDeviceTier, 0, 2);

		switch (Policy.QualityProfile)
		{
		case static_cast<int32>(EQualityProfile::Low):
			Policy.VisibleSplats = 250000;
			Policy.ResidentBytes = 16ll * 1024ll * 1024ll;
			Policy.MaxProjectedRadius = 24.0f;
			Policy.MinAlpha = 6.0f / 255.0f;
			Policy.MinContribution = 3.0f;
			Policy.MinPixelRadius = 0.75f;
			Policy.SplatScale = 0.90f;
			Policy.MaxOverdrawProxy = 4500000.0f;
			Policy.SortPolicy = static_cast<int32>(ESortPolicy::ChunkOrder);
			Policy.SortMinIntervalMs = 500.0f;
			Policy.SortViewAngleThresholdDeg = 8.0f;
			Policy.SortViewDistanceThreshold = 80.0f;
			break;
		case static_cast<int32>(EQualityProfile::Quality):
			Policy.VisibleSplats = 1000000;
			Policy.ResidentBytes = 64ll * 1024ll * 1024ll;
			Policy.MaxProjectedRadius = 48.0f;
			Policy.MinAlpha = 2.0f / 255.0f;
			Policy.MinContribution = 1.0f;
			Policy.MinPixelRadius = 0.25f;
			Policy.SplatScale = 1.0f;
			Policy.MaxOverdrawProxy = 14000000.0f;
			Policy.SortPolicy = static_cast<int32>(ESortPolicy::ViewThreshold);
			Policy.SortMinIntervalMs = 125.0f;
			Policy.SortViewAngleThresholdDeg = 1.0f;
			Policy.SortViewDistanceThreshold = 10.0f;
			break;
		case static_cast<int32>(EQualityProfile::DebugMax):
			Policy.VisibleSplats = 2000000;
			Policy.ResidentBytes = 128ll * 1024ll * 1024ll;
			Policy.MaxProjectedRadius = 64.0f;
			Policy.MinAlpha = 1.0f / 255.0f;
			Policy.MinContribution = 0.5f;
			Policy.MinPixelRadius = 0.0f;
			Policy.SplatScale = 1.0f;
			Policy.MaxOverdrawProxy = 0.0f;
			Policy.SortPolicy = static_cast<int32>(ESortPolicy::EveryFrameHighQuality);
			Policy.SortMinIntervalMs = 0.0f;
			Policy.SortViewAngleThresholdDeg = 0.0f;
			Policy.SortViewDistanceThreshold = 0.0f;
			break;
		case static_cast<int32>(EQualityProfile::Adaptive60):
			Policy.VisibleSplats = Policy.DeviceTier == 0 ? 500000 : (Policy.DeviceTier == 1 ? 750000 : 1000000);
			Policy.ResidentBytes = Policy.DeviceTier == 0 ? 32ll * 1024ll * 1024ll : 64ll * 1024ll * 1024ll;
			Policy.MaxProjectedRadius = Policy.DeviceTier == 0 ? 32.0f : 40.0f;
			Policy.MinAlpha = Policy.DeviceTier == 0 ? 4.0f / 255.0f : 3.0f / 255.0f;
			Policy.MinContribution = Policy.DeviceTier == 0 ? 2.0f : 1.5f;
			Policy.MinPixelRadius = Policy.DeviceTier == 0 ? 0.5f : 0.35f;
			Policy.SplatScale = 1.0f;
			Policy.MaxOverdrawProxy = Policy.DeviceTier == 0 ? 9000000.0f : 12000000.0f;
			Policy.SortPolicy = static_cast<int32>(ESortPolicy::ViewThreshold);
			break;
		case static_cast<int32>(EQualityProfile::Balanced):
		default:
			Policy.VisibleSplats = 500000;
			Policy.ResidentBytes = 32ll * 1024ll * 1024ll;
			Policy.MaxProjectedRadius = 32.0f;
			Policy.MinAlpha = 4.0f / 255.0f;
			Policy.MinContribution = 2.0f;
			Policy.MinPixelRadius = 0.5f;
			Policy.SplatScale = 1.0f;
			Policy.MaxOverdrawProxy = 9000000.0f;
			Policy.SortPolicy = static_cast<int32>(ESortPolicy::ViewThreshold);
			break;
		}

		return Policy;
	}

	static FEffectivePolicy GetEffectivePolicy()
	{
		FEffectivePolicy Policy = GetProfileDefaults();
		Policy.VisibleSplats = GMaxVisibleSplats > 0 ? GMaxVisibleSplats : Policy.VisibleSplats;
		Policy.ResidentBytes = GMaxResidentBytes > 0 ? GMaxResidentBytes : Policy.ResidentBytes;
		Policy.MaxProjectedRadius = GMaxProjectedRadius > 0.0f ? GMaxProjectedRadius : Policy.MaxProjectedRadius;
		Policy.MinAlpha = GMinAlpha >= 0.0f ? GMinAlpha : Policy.MinAlpha;
		Policy.MinContribution = GMinContribution >= 0.0f ? GMinContribution : Policy.MinContribution;
		Policy.MinPixelRadius = GMinPixelRadius >= 0.0f ? GMinPixelRadius : Policy.MinPixelRadius;
		Policy.SplatScale = GSplatScale > 0.0f ? GSplatScale : Policy.SplatScale;
		Policy.MaxOverdrawProxy = GMaxOverdrawProxy > 0.0f ? GMaxOverdrawProxy : Policy.MaxOverdrawProxy;
		Policy.SortPolicy = FMath::Clamp(GSortPolicy, 0, 2);
		Policy.SortMinIntervalMs = FMath::Max(0.0f, GSortMinIntervalMs);
		Policy.SortViewAngleThresholdDeg = FMath::Max(0.0f, GSortViewAngleThresholdDeg);
		Policy.SortViewDistanceThreshold = FMath::Max(0.0f, GSortViewDistanceThreshold);
		Policy.SortActorTransformThreshold = FMath::Max(0.0f, GSortActorTransformThreshold);
		Policy.CameraChunkMode = FMath::Clamp(GCameraChunkMode, 0, 1);
		Policy.CameraChunkRadius = FMath::Max(1.0f, GCameraChunkRadius);
		Policy.CameraChunkMoveThreshold = FMath::Max(1.0f, GCameraChunkMoveThreshold);
		Policy.CameraChunkTickInterval = FMath::Clamp(GCameraChunkTickInterval, 0.05f, 10.0f);
		Policy.ReferenceParityMode = FMath::Clamp(GReferenceParityMode, 0, 1);
		if (Policy.ReferenceParityMode != 0)
		{
			Policy.MaxProjectedRadius = GMaxProjectedRadius > 0.0f ? GMaxProjectedRadius : 512.0f;
			Policy.MinAlpha = GMinAlpha >= 0.0f ? GMinAlpha : 0.5f / 255.0f;
			Policy.MinContribution = GMinContribution >= 0.0f ? GMinContribution : 0.0f;
			Policy.MinPixelRadius = GMinPixelRadius >= 0.0f ? GMinPixelRadius : 0.0f;
			Policy.SplatScale = GSplatScale > 0.0f ? GSplatScale : 1.0f;
			Policy.MaxOverdrawProxy = GMaxOverdrawProxy > 0.0f ? GMaxOverdrawProxy : 0.0f;
			Policy.SortPolicy = static_cast<int32>(ESortPolicy::EveryFrameHighQuality);
			Policy.SortMinIntervalMs = 0.0f;
		}
		return Policy;
	}

	static FString BuildEffectivePolicyString()
	{
		const FEffectivePolicy Policy = GetEffectivePolicy();
		return FString::Printf(TEXT("QualityProfile=%d DeviceTier=%d VisibleBudget=%d ResidentBudgetBytes=%lld MaxProjectedRadius=%.2f MinAlpha=%.5f MinContribution=%.3f MinPixelRadius=%.3f SplatScale=%.3f MaxOverdrawProxy=%.1f SortPolicy=%d SortMinIntervalMs=%.1f SortAngleDeg=%.2f SortDistance=%.2f SortActorTransform=%.2f CameraChunkMode=%d CameraChunkRadius=%.1f CameraChunkMoveThreshold=%.1f CameraChunkTickInterval=%.2f ReferenceParityMode=%d"),
			Policy.QualityProfile,
			Policy.DeviceTier,
			Policy.VisibleSplats,
			Policy.ResidentBytes,
			Policy.MaxProjectedRadius,
			Policy.MinAlpha,
			Policy.MinContribution,
			Policy.MinPixelRadius,
			Policy.SplatScale,
			Policy.MaxOverdrawProxy,
			Policy.SortPolicy,
			Policy.SortMinIntervalMs,
			Policy.SortViewAngleThresholdDeg,
			Policy.SortViewDistanceThreshold,
			Policy.SortActorTransformThreshold,
			Policy.CameraChunkMode,
			Policy.CameraChunkRadius,
			Policy.CameraChunkMoveThreshold,
			Policy.CameraChunkTickInterval,
			Policy.ReferenceParityMode);
	}
}

IMPLEMENT_MODULE(FMobileGaussianSplattingRuntimeModule, MobileGaussianSplattingRuntime)

FMobileGaussianSplattingRuntimeModule* FMobileGaussianSplattingRuntimeModule::Get()
{
	return FModuleManager::GetModulePtr<FMobileGaussianSplattingRuntimeModule>(TEXT("MobileGaussianSplattingRuntime"));
}

void FMobileGaussianSplattingRuntimeModule::StartupModule()
{
	Breadcrumbs.SetNum(64);
	RegisterShaderDirectory();
	RegisterRenderDelegate();
	LoadRuntimeOverridesFromFile();
	LogStartupFacts();
	AddBreadcrumb(TEXT("MGS-BOOT-010"), TEXT("Startup"), TEXT("Plugin module startup complete"));
	EmitAndroidLog(TEXT("MGS-BOOT-010"), TEXT("Plugin module startup complete"));
	WriteSessionJournal(TEXT("MGS-BOOT-010"), TEXT("Plugin module startup complete"));
}

void FMobileGaussianSplattingRuntimeModule::LoadRuntimeOverridesFromFile()
{
	TArray<FString> CandidatePaths;
	CandidatePaths.Add(FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("MobileGS"), TEXT("mobilegs_runtime_overrides.txt")));
#if PLATFORM_ANDROID
	CandidatePaths.Add(FPaths::Combine(FPaths::ProjectPersistentDownloadDir(), TEXT("MobileGS"), TEXT("mobilegs_runtime_overrides.txt")));
#endif

	FString OverrideText;
	FString LoadedPath;
	for (const FString& CandidatePath : CandidatePaths)
	{
		if (FFileHelper::LoadFileToString(OverrideText, *CandidatePath))
		{
			LoadedPath = CandidatePath;
			break;
		}
	}

	if (LoadedPath.IsEmpty())
	{
		return;
	}

	TArray<FString> Lines;
	OverrideText.ParseIntoArrayLines(Lines, false);
	int32 AppliedCount = 0;
	auto ApplyInt = [&AppliedCount](const FString& Key, const FString& Value, const TCHAR* CVarName, int32& Target, int32 MinValue, int32 MaxValue)
	{
		Target = FMath::Clamp(FCString::Atoi(*Value), MinValue, MaxValue);
		if (IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(CVarName))
		{
			CVar->Set(Target, ECVF_SetByCode);
		}
		++AppliedCount;
		UE_LOG(LogMobileGSObs, Log, TEXT("MGS-CFG-030 Runtime override %s=%d"), *Key, Target);
	};
	auto ApplyFloat = [&AppliedCount](const FString& Key, const FString& Value, const TCHAR* CVarName, float& Target, float MinValue, float MaxValue)
	{
		Target = FMath::Clamp(FCString::Atof(*Value), MinValue, MaxValue);
		if (IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(CVarName))
		{
			CVar->Set(Target, ECVF_SetByCode);
		}
		++AppliedCount;
		UE_LOG(LogMobileGSObs, Log, TEXT("MGS-CFG-030 Runtime override %s=%.4f"), *Key, Target);
	};
	auto ApplyString = [&AppliedCount](const FString& Key, const FString& Value, const TCHAR* CVarName, FString& Target)
	{
		Target = Value;
		if (IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(CVarName))
		{
			CVar->Set(*Target, ECVF_SetByCode);
		}
		++AppliedCount;
		UE_LOG(LogMobileGSObs, Log, TEXT("MGS-CFG-030 Runtime override %s=%s"), *Key, *Target);
	};

	for (FString Line : Lines)
	{
		Line.TrimStartAndEndInline();
		if (Line.IsEmpty() || Line.StartsWith(TEXT("#")) || Line.StartsWith(TEXT(";")))
		{
			continue;
		}

		FString Key;
		FString Value;
		if (!Line.Split(TEXT("="), &Key, &Value))
		{
			Line.Split(TEXT(" "), &Key, &Value);
		}
		Key.TrimStartAndEndInline();
		Value.TrimStartAndEndInline();
		Key.RemoveFromStart(TEXT("r.MobileGS."));
		if (Key.IsEmpty() || Value.IsEmpty())
		{
			continue;
		}

		if (Key.Equals(TEXT("QualityProfile"), ESearchCase::IgnoreCase))
		{
			ApplyInt(Key, Value, TEXT("r.MobileGS.QualityProfile"), MobileGS::GQualityProfile, 0, 4);
		}
		else if (Key.Equals(TEXT("MaxVisibleSplats"), ESearchCase::IgnoreCase))
		{
			ApplyInt(Key, Value, TEXT("r.MobileGS.MaxVisibleSplats"), MobileGS::GMaxVisibleSplats, 0, 10000000);
		}
		else if (Key.Equals(TEXT("MaxResidentBytes"), ESearchCase::IgnoreCase))
		{
			ApplyInt(Key, Value, TEXT("r.MobileGS.MaxResidentBytes"), MobileGS::GMaxResidentBytes, 0, MAX_int32);
		}
		else if (Key.Equals(TEXT("MaxProjectedRadius"), ESearchCase::IgnoreCase))
		{
			ApplyFloat(Key, Value, TEXT("r.MobileGS.MaxProjectedRadius"), MobileGS::GMaxProjectedRadius, 0.0f, 512.0f);
		}
		else if (Key.Equals(TEXT("MinAlpha"), ESearchCase::IgnoreCase))
		{
			ApplyFloat(Key, Value, TEXT("r.MobileGS.MinAlpha"), MobileGS::GMinAlpha, -1.0f, 1.0f);
		}
		else if (Key.Equals(TEXT("MinContribution"), ESearchCase::IgnoreCase))
		{
			ApplyFloat(Key, Value, TEXT("r.MobileGS.MinContribution"), MobileGS::GMinContribution, -1.0f, 1000.0f);
		}
		else if (Key.Equals(TEXT("MinPixelRadius"), ESearchCase::IgnoreCase))
		{
			ApplyFloat(Key, Value, TEXT("r.MobileGS.MinPixelRadius"), MobileGS::GMinPixelRadius, -1.0f, 128.0f);
		}
		else if (Key.Equals(TEXT("SplatScale"), ESearchCase::IgnoreCase))
		{
			ApplyFloat(Key, Value, TEXT("r.MobileGS.SplatScale"), MobileGS::GSplatScale, 0.0f, 16.0f);
		}
		else if (Key.Equals(TEXT("MaxOverdrawProxy"), ESearchCase::IgnoreCase))
		{
			ApplyFloat(Key, Value, TEXT("r.MobileGS.MaxOverdrawProxy"), MobileGS::GMaxOverdrawProxy, 0.0f, 1000000000.0f);
		}
		else if (Key.Equals(TEXT("SortPolicy"), ESearchCase::IgnoreCase))
		{
			ApplyInt(Key, Value, TEXT("r.MobileGS.SortPolicy"), MobileGS::GSortPolicy, 0, 2);
		}
		else if (Key.Equals(TEXT("SortMode"), ESearchCase::IgnoreCase))
		{
			ApplyInt(Key, Value, TEXT("r.MobileGS.SortMode"), MobileGS::GSortMode, 0, 2);
		}
		else if (Key.Equals(TEXT("SortMinIntervalMs"), ESearchCase::IgnoreCase))
		{
			ApplyFloat(Key, Value, TEXT("r.MobileGS.SortMinIntervalMs"), MobileGS::GSortMinIntervalMs, 0.0f, 60000.0f);
		}
		else if (Key.Equals(TEXT("SortViewAngleThresholdDeg"), ESearchCase::IgnoreCase))
		{
			ApplyFloat(Key, Value, TEXT("r.MobileGS.SortViewAngleThresholdDeg"), MobileGS::GSortViewAngleThresholdDeg, 0.0f, 180.0f);
		}
		else if (Key.Equals(TEXT("SortViewDistanceThreshold"), ESearchCase::IgnoreCase))
		{
			ApplyFloat(Key, Value, TEXT("r.MobileGS.SortViewDistanceThreshold"), MobileGS::GSortViewDistanceThreshold, 0.0f, 1000000.0f);
		}
		else if (Key.Equals(TEXT("SortActorTransformThreshold"), ESearchCase::IgnoreCase))
		{
			ApplyFloat(Key, Value, TEXT("r.MobileGS.SortActorTransformThreshold"), MobileGS::GSortActorTransformThreshold, 0.0f, 1000000.0f);
		}
		else if (Key.Equals(TEXT("CameraChunkMode"), ESearchCase::IgnoreCase))
		{
			ApplyInt(Key, Value, TEXT("r.MobileGS.CameraChunkMode"), MobileGS::GCameraChunkMode, 0, 1);
		}
		else if (Key.Equals(TEXT("CameraChunkRadius"), ESearchCase::IgnoreCase))
		{
			ApplyFloat(Key, Value, TEXT("r.MobileGS.CameraChunkRadius"), MobileGS::GCameraChunkRadius, 1.0f, 1000000.0f);
		}
		else if (Key.Equals(TEXT("CameraChunkMoveThreshold"), ESearchCase::IgnoreCase))
		{
			ApplyFloat(Key, Value, TEXT("r.MobileGS.CameraChunkMoveThreshold"), MobileGS::GCameraChunkMoveThreshold, 1.0f, 1000000.0f);
		}
		else if (Key.Equals(TEXT("CameraChunkTickInterval"), ESearchCase::IgnoreCase))
		{
			ApplyFloat(Key, Value, TEXT("r.MobileGS.CameraChunkTickInterval"), MobileGS::GCameraChunkTickInterval, 0.05f, 10.0f);
		}
		else if (Key.Equals(TEXT("ReferenceParityMode"), ESearchCase::IgnoreCase))
		{
			ApplyInt(Key, Value, TEXT("r.MobileGS.ReferenceParityMode"), MobileGS::GReferenceParityMode, 0, 1);
		}
		else if (Key.Equals(TEXT("TestAssetPath"), ESearchCase::IgnoreCase))
		{
			ApplyString(Key, Value, TEXT("r.MobileGS.TestAssetPath"), MobileGS::GTestAssetPath);
		}
	}

	RecordEvent(TEXT("MGS-CFG-030"), TEXT("Config"), FString::Printf(TEXT("Runtime overrides loaded Path=%s Applied=%d"), *LoadedPath, AppliedCount));
}

void FMobileGaussianSplattingRuntimeModule::ShutdownModule()
{
	AddBreadcrumb(TEXT("MGS-BOOT-090"), TEXT("Shutdown"), TEXT("Plugin module shutdown"));
	UnregisterRenderDelegate();
	EmitAndroidLog(TEXT("MGS-BOOT-090"), TEXT("Plugin module shutdown"));
	WriteSessionJournal(TEXT("MGS-BOOT-090"), TEXT("Plugin module shutdown"));
	UE_LOG(LogMobileGS, Log, TEXT("MGS-BOOT-090 Plugin module shutdown"));
}

void FMobileGaussianSplattingRuntimeModule::RegisterRenderDelegate()
{
	if (IsRunningCommandlet())
	{
		return;
	}

	IRendererModule& RendererModule = FModuleManager::LoadModuleChecked<IRendererModule>(TEXT("Renderer"));
	PostOpaqueRenderDelegateHandle = RendererModule.RegisterPostOpaqueRenderDelegate(
		FPostOpaqueRenderDelegate::CreateStatic(&MobileGS_OnPostOpaqueRender_RenderThread));
	UE_LOG(LogMobileGSRender, Log, TEXT("MGS-GPU-010 Post-opaque GPU renderer delegate registered"));
	RecordEvent(TEXT("MGS-GPU-010"), TEXT("Render"), TEXT("Post-opaque GPU renderer delegate registered"));
}

void FMobileGaussianSplattingRuntimeModule::UnregisterRenderDelegate()
{
	if (!PostOpaqueRenderDelegateHandle.IsValid() || !FModuleManager::Get().IsModuleLoaded(TEXT("Renderer")))
	{
		return;
	}

	IRendererModule& RendererModule = FModuleManager::GetModuleChecked<IRendererModule>(TEXT("Renderer"));
	RendererModule.RemovePostOpaqueRenderDelegate(PostOpaqueRenderDelegateHandle);
	PostOpaqueRenderDelegateHandle.Reset();
}

void FMobileGaussianSplattingRuntimeModule::RegisterShaderDirectory()
{
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("MobileGaussianSplatting"));
	if (!Plugin.IsValid())
	{
		UE_LOG(LogMobileGSRender, Error, TEXT("MGS-SHD-900 Shader directory registration failed Reason=PluginNotFound"));
		return;
	}

	const FString ShaderDirectory = FPaths::Combine(Plugin->GetBaseDir(), TEXT("Source"), TEXT("MobileGaussianSplattingRuntime"), TEXT("Shaders"));
	AddShaderSourceDirectoryMapping(TEXT("/Plugin/MobileGaussianSplatting"), ShaderDirectory);
	UE_LOG(LogMobileGSRender, Log, TEXT("MGS-SHD-010 Shader directory mapped Virtual=/Plugin/MobileGaussianSplatting Physical=%s"), *ShaderDirectory);
}

void FMobileGaussianSplattingRuntimeModule::LogStartupFacts()
{
	const FString PlatformName = FPlatformProperties::PlatformName();
	const FString ProjectName = FApp::GetProjectName();
	UE_LOG(LogMobileGS, Log, TEXT("MGS-BOOT-010 Plugin module startup Project=%s Platform=%s"), *ProjectName, *PlatformName);
	EmitAndroidLog(TEXT("MGS-BOOT-011"), *FString::Printf(TEXT("Project=%s Platform=%s"), *ProjectName, *PlatformName));
	UE_LOG(LogMobileGSObs, Log, TEXT("MGS-CFG-010 Enable=%d DeviceTier=%d DiagnosticsLevel=%d MaxVisibleSplats=%d MaxResidentBytes=%d MaxProjectedRadius=%.2f MinAlpha=%.5f SortMode=%d RenderBackend=%d GpuDebugMode=%d ScreenErrorScale=%.1f DepthBucketSize=%d"),
		MobileGS::GEnable,
		MobileGS::GDeviceTier,
		MobileGS::GDiagnosticsLevel,
		MobileGS::GMaxVisibleSplats,
		MobileGS::GMaxResidentBytes,
		MobileGS::GMaxProjectedRadius,
		MobileGS::GMinAlpha,
		MobileGS::GSortMode,
		MobileGS::GRenderBackend,
		MobileGS::GGpuDebugMode,
		MobileGS::GScreenErrorScale,
		MobileGS::GDepthBucketSize);
	UE_LOG(LogMobileGSObs, Log, TEXT("MGS-POL-100 %s"), *MobileGS::BuildEffectivePolicyString());
	EmitAndroidLog(TEXT("MGS-CFG-010"), *FString::Printf(TEXT("Enable=%d DeviceTier=%d DiagnosticsLevel=%d MaxVisibleSplats=%d MaxResidentBytes=%d SortMode=%d RenderBackend=%d GpuDebugMode=%d ScreenErrorScale=%.1f DepthBucketSize=%d"),
		MobileGS::GEnable,
		MobileGS::GDeviceTier,
		MobileGS::GDiagnosticsLevel,
		MobileGS::GMaxVisibleSplats,
		MobileGS::GMaxResidentBytes,
		MobileGS::GSortMode,
		MobileGS::GRenderBackend,
		MobileGS::GGpuDebugMode,
		MobileGS::GScreenErrorScale,
		MobileGS::GDepthBucketSize));
	EmitAndroidLog(TEXT("MGS-POL-100"), *MobileGS::BuildEffectivePolicyString());
}

void FMobileGaussianSplattingRuntimeModule::AddBreadcrumb(const TCHAR* EventId, const TCHAR* Phase, const FString& Message)
{
	FScopeLock Lock(&BreadcrumbsCriticalSection);

	if (Breadcrumbs.Num() == 0)
	{
		return;
	}

	FBreadcrumb& Breadcrumb = Breadcrumbs[NextBreadcrumbIndex];
	Breadcrumb.EventId = EventId;
	Breadcrumb.Phase = Phase;
	Breadcrumb.Message = Message;
	Breadcrumb.TimeSeconds = FPlatformTime::Seconds();
	Breadcrumb.FrameNumber = GFrameCounter;
	NextBreadcrumbIndex = (NextBreadcrumbIndex + 1) % Breadcrumbs.Num();
}

void FMobileGaussianSplattingRuntimeModule::RecordEvent(const TCHAR* EventId, const TCHAR* Phase, const FString& Message)
{
	AddBreadcrumb(EventId, Phase, Message);
	EmitAndroidLog(EventId, *Message);
	WriteSessionJournal(EventId, Message);
}

void FMobileGaussianSplattingRuntimeModule::RecordRunSummary(const FString& Summary)
{
	WriteRunSummary(Summary);
	WriteSessionJournal(TEXT("MGS-RUN-010"), TEXT("Run summary artifact written"));
}

FString FMobileGaussianSplattingRuntimeModule::BuildDiagnosticsSummary() const
{
	FString Result;
	Result += FString::Printf(TEXT("MobileGS Available=1 Enabled=%d DeviceTier=%d DiagnosticsLevel=%d MaxVisibleSplats=%d MaxResidentBytes=%d SortMode=%d RenderBackend=%d GpuDebugMode=%d ScreenErrorScale=%.1f DepthBucketSize=%d\n"),
		MobileGS::GEnable,
		MobileGS::GDeviceTier,
		MobileGS::GDiagnosticsLevel,
		MobileGS::GMaxVisibleSplats,
		MobileGS::GMaxResidentBytes,
		MobileGS::GSortMode,
		MobileGS::GRenderBackend,
		MobileGS::GGpuDebugMode,
		MobileGS::GScreenErrorScale,
		MobileGS::GDepthBucketSize);
	Result += BuildPolicySummary();
	Result += LINE_TERMINATOR;

	FScopeLock Lock(&BreadcrumbsCriticalSection);
	Result += TEXT("Recent breadcrumbs:\n");
	for (int32 Index = 0; Index < Breadcrumbs.Num(); ++Index)
	{
		const int32 BreadcrumbIndex = (NextBreadcrumbIndex + Index) % Breadcrumbs.Num();
		const FBreadcrumb& Breadcrumb = Breadcrumbs[BreadcrumbIndex];
		if (!Breadcrumb.EventId.IsEmpty())
		{
			Result += FString::Printf(TEXT("  %s Frame=%llu Phase=%s Message=%s\n"),
				*Breadcrumb.EventId,
				Breadcrumb.FrameNumber,
				*Breadcrumb.Phase,
				*Breadcrumb.Message);
		}
	}

	return Result;
}

FString FMobileGaussianSplattingRuntimeModule::BuildPolicySummary() const
{
	return FString::Printf(TEXT("MobileGS Policy %s"), *MobileGS::BuildEffectivePolicyString());
}

void FMobileGaussianSplattingRuntimeModule::WriteSessionJournal(const FString& EventId, const FString& Message) const
{
	if (MobileGS::GDiagnosticsLevel <= 0)
	{
		return;
	}

	const FString Directory = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("MobileGS"));
	IFileManager::Get().MakeDirectory(*Directory, true);
	const FString JournalPath = FPaths::Combine(Directory, TEXT("mobilegs_session_journal.txt"));
	const FString Line = FString::Printf(TEXT("%s Frame=%llu Time=%.3f %s%s"),
		*EventId,
		GFrameCounter,
		FPlatformTime::Seconds(),
		*Message,
		LINE_TERMINATOR);
	FFileHelper::SaveStringToFile(Line, *JournalPath, FFileHelper::EEncodingOptions::AutoDetect, &IFileManager::Get(), FILEWRITE_Append);

#if PLATFORM_ANDROID
	const FString PersistentDirectory = FPaths::Combine(FPaths::ProjectPersistentDownloadDir(), TEXT("MobileGS"));
	IFileManager::Get().MakeDirectory(*PersistentDirectory, true);
	const FString PersistentJournalPath = FPaths::Combine(PersistentDirectory, TEXT("mobilegs_session_journal.txt"));
	FFileHelper::SaveStringToFile(Line, *PersistentJournalPath, FFileHelper::EEncodingOptions::AutoDetect, &IFileManager::Get(), FILEWRITE_Append);
#endif
}

void FMobileGaussianSplattingRuntimeModule::WriteRunSummary(const FString& Summary) const
{
	if (MobileGS::GDiagnosticsLevel <= 0)
	{
		return;
	}

	const FString Directory = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("MobileGS"));
	IFileManager::Get().MakeDirectory(*Directory, true);
	const FString SummaryPath = FPaths::Combine(Directory, TEXT("mobilegs_run_summary.txt"));
	FFileHelper::SaveStringToFile(Summary, *SummaryPath);

#if PLATFORM_ANDROID
	const FString PersistentDirectory = FPaths::Combine(FPaths::ProjectPersistentDownloadDir(), TEXT("MobileGS"));
	IFileManager::Get().MakeDirectory(*PersistentDirectory, true);
	const FString PersistentSummaryPath = FPaths::Combine(PersistentDirectory, TEXT("mobilegs_run_summary.txt"));
	FFileHelper::SaveStringToFile(Summary, *PersistentSummaryPath);
#endif
}

void FMobileGaussianSplattingRuntimeModule::EmitAndroidLog(const TCHAR* EventId, const TCHAR* Message) const
{
#if PLATFORM_ANDROID
	const FString Line = FString::Printf(TEXT("%s %s"), EventId, Message);
	__android_log_print(ANDROID_LOG_INFO, "MobileGS", "%s", TCHAR_TO_UTF8(*Line));
#else
	(void)EventId;
	(void)Message;
#endif
}

bool MobileGS_IsEnabled()
{
	return MobileGS::GEnable != 0;
}

const FString& MobileGS_GetTestAssetPath()
{
	return MobileGS::GTestAssetPath;
}

int32 MobileGS_GetMaxVisibleSplats()
{
	return FMath::Max(1, MobileGS::GetEffectivePolicy().VisibleSplats);
}

int32 MobileGS_GetDeviceTier()
{
	return FMath::Clamp(MobileGS::GDeviceTier, 0, 2);
}

int64 MobileGS_GetMaxResidentBytes()
{
	return FMath::Max<int64>(1024, MobileGS::GetEffectivePolicy().ResidentBytes);
}

float MobileGS_GetMaxProjectedRadius()
{
	return FMath::Max(1.0f, MobileGS::GetEffectivePolicy().MaxProjectedRadius);
}

float MobileGS_GetMinAlpha()
{
	return FMath::Clamp(MobileGS::GetEffectivePolicy().MinAlpha, 0.0f, 1.0f);
}

float MobileGS_GetMinContribution()
{
	return FMath::Max(0.0f, MobileGS::GetEffectivePolicy().MinContribution);
}

float MobileGS_GetMinPixelRadius()
{
	return FMath::Max(0.0f, MobileGS::GetEffectivePolicy().MinPixelRadius);
}

float MobileGS_GetSplatScale()
{
	return FMath::Clamp(MobileGS::GetEffectivePolicy().SplatScale, 0.01f, 16.0f);
}

float MobileGS_GetMaxOverdrawProxy()
{
	return FMath::Max(0.0f, MobileGS::GetEffectivePolicy().MaxOverdrawProxy);
}

int32 MobileGS_GetSortMode()
{
	return MobileGS::GSortMode;
}

int32 MobileGS_GetQualityProfile()
{
	return FMath::Clamp(MobileGS::GQualityProfile, 0, 4);
}

int32 MobileGS_GetSortPolicy()
{
	return FMath::Clamp(MobileGS::GetEffectivePolicy().SortPolicy, 0, 2);
}

float MobileGS_GetSortMinIntervalMs()
{
	return MobileGS::GetEffectivePolicy().SortMinIntervalMs;
}

float MobileGS_GetSortViewAngleThresholdDeg()
{
	return MobileGS::GetEffectivePolicy().SortViewAngleThresholdDeg;
}

float MobileGS_GetSortViewDistanceThreshold()
{
	return MobileGS::GetEffectivePolicy().SortViewDistanceThreshold;
}

float MobileGS_GetSortActorTransformThreshold()
{
	return MobileGS::GetEffectivePolicy().SortActorTransformThreshold;
}

int32 MobileGS_GetCameraChunkMode()
{
	return MobileGS::GetEffectivePolicy().CameraChunkMode;
}

float MobileGS_GetCameraChunkRadius()
{
	return MobileGS::GetEffectivePolicy().CameraChunkRadius;
}

float MobileGS_GetCameraChunkMoveThreshold()
{
	return MobileGS::GetEffectivePolicy().CameraChunkMoveThreshold;
}

float MobileGS_GetCameraChunkTickInterval()
{
	return MobileGS::GetEffectivePolicy().CameraChunkTickInterval;
}

int32 MobileGS_GetTransformPath()
{
	return MobileGS::GTransformPath;
}

int32 MobileGS_GetRenderBackend()
{
	return MobileGS::GRenderBackend;
}

int32 MobileGS_GetGpuDebugMode()
{
	return MobileGS::GGpuDebugMode;
}

int32 MobileGS_GetReferenceParityMode()
{
	return MobileGS::GetEffectivePolicy().ReferenceParityMode;
}

float MobileGS_GetScreenErrorScale()
{
	return FMath::Max(1.0f, MobileGS::GScreenErrorScale);
}

int32 MobileGS_GetDepthBucketSize()
{
	return FMath::Max(1, MobileGS::GDepthBucketSize);
}

void MobileGS_SetEnabled(bool bEnabled)
{
	MobileGS::GEnable = bEnabled ? 1 : 0;
	IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MobileGS.Enable"));
	if (CVar != nullptr)
	{
		CVar->Set(MobileGS::GEnable, ECVF_SetByCode);
	}
}

void MobileGS_SetQualityProfile(int32 QualityProfile)
{
	MobileGS::GQualityProfile = FMath::Clamp(QualityProfile, 0, 4);
	IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MobileGS.QualityProfile"));
	if (CVar != nullptr)
	{
		CVar->Set(MobileGS::GQualityProfile, ECVF_SetByCode);
	}
}
