#pragma once

#include "CoreMinimal.h"
#include "Kismet/BlueprintFunctionLibrary.h"
#include "MobileGaussianSplattingBlueprintLibrary.generated.h"

UCLASS()
class MOBILEGAUSSIANSPLATTINGRUNTIME_API UMobileGaussianSplattingBlueprintLibrary : public UBlueprintFunctionLibrary
{
	GENERATED_BODY()

public:
	UFUNCTION(BlueprintPure, Category = "Mobile GS")
	static bool IsMobileGaussianSplattingAvailable();

	UFUNCTION(BlueprintCallable, Category = "Mobile GS")
	static void SetMobileGaussianSplattingEnabled(bool bEnabled);

	UFUNCTION(BlueprintPure, Category = "Mobile GS")
	static bool IsMobileGaussianSplattingEnabled();

	UFUNCTION(BlueprintCallable, Category = "Mobile GS|Optimization")
	static void SetMobileGaussianSplattingQualityProfile(int32 QualityProfile);

	UFUNCTION(BlueprintPure, Category = "Mobile GS|Optimization")
	static int32 GetMobileGaussianSplattingQualityProfile();

	UFUNCTION(BlueprintPure, Category = "Mobile GS")
	static FString GetMobileGaussianSplattingDiagnosticsSummary();
};
