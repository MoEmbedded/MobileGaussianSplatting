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
	static int32 GEnable = 1;
	static int32 GDeviceTier = 0;
	static int32 GDiagnosticsLevel = 1;
	static int32 GMaxVisibleSplats = 1000000;
	static int32 GMaxResidentBytes = 32 * 1024 * 1024;
	static float GMaxProjectedRadius = 64.0f;
	static float GMinAlpha = 1.0f / 255.0f;
	static int32 GSortMode = 0;
	static int32 GRenderBackend = 1;
	static int32 GGpuDebugMode = 0;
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

	static FAutoConsoleVariableRef CVarMaxVisibleSplats(
		TEXT("r.MobileGS.MaxVisibleSplats"),
		GMaxVisibleSplats,
		TEXT("Hard visible splat budget used by the Tier 0 renderer path. <=0 uses the device-tier preset."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarMaxResidentBytes(
		TEXT("r.MobileGS.MaxResidentBytes"),
		GMaxResidentBytes,
		TEXT("Maximum resident compact page bytes owned by Mobile GS. <=0 uses the device-tier preset."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarMaxProjectedRadius(
		TEXT("r.MobileGS.MaxProjectedRadius"),
		GMaxProjectedRadius,
		TEXT("Maximum projected splat radius in pixels before Tier 0 clamps or discards."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarMinAlpha(
		TEXT("r.MobileGS.MinAlpha"),
		GMinAlpha,
		TEXT("Minimum alpha threshold for low-tier splat discard."),
		ECVF_Default);

	static FAutoConsoleVariableRef CVarSortMode(
		TEXT("r.MobileGS.SortMode"),
		GSortMode,
		TEXT("Sort mode. 0=budgeted importance, 1=coarse depth buckets, 2=near-to-far budget fill, 3=full-sort placeholder high tier."),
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
	LogStartupFacts();
	AddBreadcrumb(TEXT("MGS-BOOT-010"), TEXT("Startup"), TEXT("Plugin module startup complete"));
	EmitAndroidLog(TEXT("MGS-BOOT-010"), TEXT("Plugin module startup complete"));
	WriteSessionJournal(TEXT("MGS-BOOT-010"), TEXT("Plugin module startup complete"));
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
	if (MobileGS::GMaxVisibleSplats > 0)
	{
		return MobileGS::GMaxVisibleSplats;
	}

	switch (FMath::Clamp(MobileGS::GDeviceTier, 0, 2))
	{
	case 0:
		return 300000;
	case 1:
		return 1000000;
	default:
		return 2000000;
	}
}

int32 MobileGS_GetDeviceTier()
{
	return FMath::Clamp(MobileGS::GDeviceTier, 0, 2);
}

int64 MobileGS_GetMaxResidentBytes()
{
	if (MobileGS::GMaxResidentBytes > 0)
	{
		return MobileGS::GMaxResidentBytes;
	}

	switch (MobileGS_GetDeviceTier())
	{
	case 0:
		return 16ll * 1024ll * 1024ll;
	case 1:
		return 64ll * 1024ll * 1024ll;
	default:
		return 64ll * 1024ll * 1024ll;
	}
}

float MobileGS_GetMaxProjectedRadius()
{
	return FMath::Max(1.0f, MobileGS::GMaxProjectedRadius);
}

float MobileGS_GetMinAlpha()
{
	return FMath::Clamp(MobileGS::GMinAlpha, 0.0f, 1.0f);
}

int32 MobileGS_GetSortMode()
{
	return MobileGS::GSortMode;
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
