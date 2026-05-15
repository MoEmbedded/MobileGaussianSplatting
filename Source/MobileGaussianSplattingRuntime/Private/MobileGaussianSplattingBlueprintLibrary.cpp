#include "MobileGaussianSplattingBlueprintLibrary.h"

#include "MobileGaussianSplattingRuntime.h"

bool MobileGS_IsEnabled();
void MobileGS_SetEnabled(bool bEnabled);

bool UMobileGaussianSplattingBlueprintLibrary::IsMobileGaussianSplattingAvailable()
{
	return FModuleManager::Get().IsModuleLoaded(TEXT("MobileGaussianSplattingRuntime"));
}

void UMobileGaussianSplattingBlueprintLibrary::SetMobileGaussianSplattingEnabled(bool bEnabled)
{
	MobileGS_SetEnabled(bEnabled);

	if (FMobileGaussianSplattingRuntimeModule* Module = FMobileGaussianSplattingRuntimeModule::Get())
	{
		Module->AddBreadcrumb(TEXT("MGS-CFG-020"), TEXT("Config"), FString::Printf(TEXT("Renderer enabled changed Enabled=%d"), bEnabled ? 1 : 0));
	}
}

bool UMobileGaussianSplattingBlueprintLibrary::IsMobileGaussianSplattingEnabled()
{
	return MobileGS_IsEnabled();
}

FString UMobileGaussianSplattingBlueprintLibrary::GetMobileGaussianSplattingDiagnosticsSummary()
{
	if (const FMobileGaussianSplattingRuntimeModule* Module = FMobileGaussianSplattingRuntimeModule::Get())
	{
		return Module->BuildDiagnosticsSummary();
	}

	return TEXT("MobileGS Available=0");
}
