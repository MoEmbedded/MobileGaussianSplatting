#pragma once

#include "CoreMinimal.h"
#include "RenderResource.h"

class FPostOpaqueRenderParameters;
class FSceneView;

struct FMobileGSGpuChunkInfo
{
	FVector4f OriginRadius = FVector4f(0.0f, 0.0f, 0.0f, 1.0f);
	FVector4f ExtentPage = FVector4f(1.0f, 1.0f, 1.0f, 0.0f);
};

struct FMobileGSGpuProxyData : public TSharedFromThis<FMobileGSGpuProxyData, ESPMode::ThreadSafe>
{
	uint64 ProxyId = 0;
	FMatrix44f LocalToWorld = FMatrix44f::Identity;
	FVector3f AssetCenter = FVector3f::ZeroVector;
	float PackedRadiusScale = 1.0f;
	float MaxProjectedRadius = 64.0f;
	float MinAlpha = 1.0f / 255.0f;
	float MinContribution = 2.0f;
	float MinPixelRadius = 0.5f;
	float SplatScale = 1.0f;
	int32 ReferenceParityMode = 0;
	int32 PackedSplatStrideWords = 6;
	int32 SourceSplatCount = 0;
	int32 VisibleSplatCount = 0;
	bool bCenterAsset = true;
	bool bApplySourceToUnrealConversion = false;

	TArray<uint32> PackedSplatWords;
	TArray<uint32> VisibleSplatIndices;
	TArray<uint32> SplatChunkIndices;
	TArray<FVector3f> SplatLocalCenters;
	TArray<FMobileGSGpuChunkInfo> Chunks;

	mutable FBufferRHIRef PackedSplatBuffer;
	mutable FShaderResourceViewRHIRef PackedSplatBufferSRV;
	mutable FBufferRHIRef VisibleIndexBuffer;
	mutable FShaderResourceViewRHIRef VisibleIndexBufferSRV;
	mutable FVector LastSortViewOrigin = FVector::ZeroVector;
	mutable FVector LastSortViewDirection = FVector::ZeroVector;
	mutable FMatrix44f LastSortLocalToWorld = FMatrix44f::Identity;
	mutable double LastSortSeconds = -1.0;
	mutable uint64 SortRebuildCount = 0;
	mutable uint64 SortSkipCount = 0;
	mutable double LastSortMs = 0.0;
	mutable int64 LastVisibleIndexUploadBytes = 0;
	mutable FString LastSortReason = TEXT("Never");
	mutable bool bVisibleIndexBufferSorted = false;
	mutable FBufferRHIRef SplatChunkIndexBuffer;
	mutable FShaderResourceViewRHIRef SplatChunkIndexBufferSRV;
	mutable FBufferRHIRef ChunkBuffer;
	mutable FShaderResourceViewRHIRef ChunkBufferSRV;
	mutable FBufferRHIRef IndexBuffer;

	bool HasValidCpuData() const;
	bool IsRHIReady() const;
	void InitRHI(FRHICommandListBase& RHICmdList, const FSceneView& SceneView) const;
	void UpdateVisibleIndexBufferRHI(FRHICommandListBase& RHICmdList, const FSceneView& SceneView) const;
	void UpdateLocalToWorld_RenderThread(const FMatrix& InLocalToWorld);
	void ReleaseRHI();
	int64 GetGpuUploadBytes() const;
};

uint64 MobileGS_AllocateGpuProxyId();
void MobileGS_RegisterGpuProxy(const TSharedRef<FMobileGSGpuProxyData, ESPMode::ThreadSafe>& ProxyData);
void MobileGS_UnregisterGpuProxy(uint64 ProxyId);
void MobileGS_OnPostOpaqueRender_RenderThread(FPostOpaqueRenderParameters& Parameters);
