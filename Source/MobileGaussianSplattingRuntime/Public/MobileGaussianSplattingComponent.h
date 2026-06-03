#pragma once

#include "CoreMinimal.h"
#include "Components/PrimitiveComponent.h"
#include "MobileGaussianSplattingComponent.generated.h"

class UGaussianSplatMobileAsset;
class UMaterialInterface;

UCLASS(BlueprintType, Blueprintable, ClassGroup = (Rendering), meta = (BlueprintSpawnableComponent))
class MOBILEGAUSSIANSPLATTINGRUNTIME_API UMobileGaussianSplattingComponent : public UPrimitiveComponent
{
	GENERATED_BODY()

public:
	UMobileGaussianSplattingComponent();

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	TObjectPtr<UGaussianSplatMobileAsset> MobileSplatAsset;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Mobile GS")
	bool bRenderEnabled = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Mobile GS|Debug")
	bool bGenerateDebugSplatsWhenNoAsset = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Mobile GS|Debug", meta = (ClampMin = "1", ClampMax = "4096"))
	int32 DebugSplatCount = 96;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Mobile GS|Rendering", meta = (ClampMin = "1", ClampMax = "10000000"))
	int32 PreviewSplatDrawLimit = 1000000;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Mobile GS|Rendering")
	TObjectPtr<UMaterialInterface> SplatMaterial;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Mobile GS|Rendering")
	bool bCenterAssetAtComponentOrigin = true;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Mobile GS|Debug", meta = (ClampMin = "1.0", ClampMax = "10000.0"))
	float DebugCloudRadius = 120.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Mobile GS|Debug", meta = (ClampMin = "1.0", ClampMax = "64.0"))
	float DebugSplatPointSize = 8.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Mobile GS|Debug")
	FLinearColor DebugSplatColor = FLinearColor(0.1f, 0.85f, 1.0f, 0.85f);

	UFUNCTION(BlueprintCallable, Category = "Mobile GS")
	void SetMobileSplatAsset(UGaussianSplatMobileAsset* InAsset);

	UFUNCTION(BlueprintPure, Category = "Mobile GS")
	bool HasValidMobileSplatAsset() const;

	UFUNCTION(BlueprintPure, Category = "Mobile GS")
	int32 GetRuntimeSplatCountEstimate() const;

protected:
	virtual void TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction) override;
	virtual void OnRegister() override;
	virtual FPrimitiveSceneProxy* CreateSceneProxy() override;
	virtual FBoxSphereBounds CalcBounds(const FTransform& LocalToWorld) const override;

private:
	bool TryGetCameraChunkView(FVector& OutCameraWorld, FVector& OutCameraLocal, FVector& OutCameraForwardLocal) const;

	bool bHasLastCameraChunkSelectionWorldPosition = false;
	FVector LastCameraChunkSelectionWorldPosition = FVector::ZeroVector;
};
