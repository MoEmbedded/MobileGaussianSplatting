#include "MobileGaussianSplattingBlueprintLibrary.h"

#include "MobileGaussianSplattingRuntime.h"

bool MobileGS_IsEnabled();
void MobileGS_SetEnabled(bool bEnabled);
void MobileGS_SetQualityProfile(int32 QualityProfile);
int32 MobileGS_GetQualityProfile();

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

void UMobileGaussianSplattingBlueprintLibrary::SetMobileGaussianSplattingQualityProfile(int32 QualityProfile)
{
	MobileGS_SetQualityProfile(QualityProfile);

	if (FMobileGaussianSplattingRuntimeModule* Module = FMobileGaussianSplattingRuntimeModule::Get())
	{
		Module->RecordEvent(TEXT("MGS-POL-110"), TEXT("Policy"), FString::Printf(TEXT("Quality profile changed QualityProfile=%d"), MobileGS_GetQualityProfile()));
	}
}

int32 UMobileGaussianSplattingBlueprintLibrary::GetMobileGaussianSplattingQualityProfile()
{
	return MobileGS_GetQualityProfile();
}

FString UMobileGaussianSplattingBlueprintLibrary::GetMobileGaussianSplattingDiagnosticsSummary()
{
	if (const FMobileGaussianSplattingRuntimeModule* Module = FMobileGaussianSplattingRuntimeModule::Get())
	{
		return Module->BuildDiagnosticsSummary();
	}

	return TEXT("MobileGS Available=0");
}
