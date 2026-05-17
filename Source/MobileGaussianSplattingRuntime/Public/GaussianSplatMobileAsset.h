#pragma once

#include "CoreMinimal.h"
#include "Engine/DataAsset.h"
#include "GaussianSplatMobileAsset.generated.h"

USTRUCT(BlueprintType)
struct FGaussianSplatMobilePage
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int32 FirstSplat = 0;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int32 SplatCount = 0;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int64 EncodedByteOffset = 0;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int64 EncodedByteSize = 0;
};

UENUM(BlueprintType)
enum class EGaussianSplatMobilePayloadFormat : uint8
{
	None = 0,
	ChunkRelativeQuatScale24 = 1
};

USTRUCT(BlueprintType)
struct FGaussianSplatMobilePackedSplat
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	FVector3f Position = FVector3f::ZeroVector;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	FIntVector QuantizedPosition = FIntVector::ZeroValue;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	FVector3f ChunkRelativeRadii = FVector3f(2.0f, 2.0f, 2.0f);

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	FVector4f Rotation = FVector4f(0.0f, 0.0f, 0.0f, 1.0f);

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int32 ChunkIndex = INDEX_NONE;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	FColor Color = FColor::White;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	float Radius = 2.0f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	float Opacity = 1.0f;
};

USTRUCT(BlueprintType)
struct FGaussianSplatMobileChunk
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	FBoxSphereBounds Bounds = FBoxSphereBounds(EForceInit::ForceInit);

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int32 PageIndex = INDEX_NONE;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int32 FirstSplatInPage = 0;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int64 EncodedByteOffset = 0;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int64 EncodedByteSize = 0;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int32 SplatCount = 0;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	float ScreenError = 0.0f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	float Importance = 1.0f;
};

UCLASS(BlueprintType)
class MOBILEGAUSSIANSPLATTINGRUNTIME_API UGaussianSplatMobileAsset : public UDataAsset
{
	GENERATED_BODY()

public:
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int32 AssetVersion = 5;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	EGaussianSplatMobilePayloadFormat PayloadFormat = EGaussianSplatMobilePayloadFormat::None;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int32 QuantizationBits = 16;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int32 PackedSplatStrideBytes = 24;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int64 PackedPayloadBytes = 0;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int64 DecodedDebugPayloadBytes = 0;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	float PackedRadiusScale = 32.0f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	FBoxSphereBounds AssetBounds = FBoxSphereBounds(EForceInit::ForceInit);

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int64 SourceSplatCount = 0;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int64 MobileSplatCount = 0;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	TArray<FGaussianSplatMobilePage> Pages;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	TArray<FGaussianSplatMobileChunk> Chunks;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	FString SourcePath;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	float SourceToUnrealScale = 100.0f;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	int32 SourcePropertyCount = 0;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	bool bSourceHasRotation = false;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	bool bSourceCoordinatesConvertedToUnreal = false;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	bool bKeepsDecodedDebugSplats = true;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS", meta = (MultiLine = "true"))
	FString ImportReport;

	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = "Mobile GS")
	TArray<uint8> PackedSplatData;

	UPROPERTY(Transient, BlueprintReadOnly, Category = "Mobile GS")
	TArray<FGaussianSplatMobilePackedSplat> Splats;

	UFUNCTION(BlueprintPure, Category = "Mobile GS")
	bool HasRuntimePayload() const
	{
		const bool bHasCompactPayload = PayloadFormat != EGaussianSplatMobilePayloadFormat::None
			&& PackedSplatStrideBytes > 0
			&& PackedSplatData.Num() >= MobileSplatCount * PackedSplatStrideBytes;
		return AssetVersion > 0 && (bHasCompactPayload || Splats.Num() > 0);
	}

	UFUNCTION(BlueprintPure, Category = "Mobile GS")
	int64 GetEstimatedPackedPayloadBytes() const
	{
		if (PackedPayloadBytes > 0)
		{
			return PackedPayloadBytes;
		}

		if (PackedSplatData.Num() > 0)
		{
			return PackedSplatData.Num();
		}

		return static_cast<int64>(Splats.Num()) * PackedSplatStrideBytes;
	}

	UFUNCTION(BlueprintPure, Category = "Mobile GS")
	bool HasCompactPayload() const
	{
		return PayloadFormat != EGaussianSplatMobilePayloadFormat::None
			&& PackedSplatStrideBytes > 0
			&& PackedSplatData.Num() == MobileSplatCount * PackedSplatStrideBytes;
	}
};
