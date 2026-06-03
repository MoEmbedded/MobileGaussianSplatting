#include "MobileGaussianSplattingGpuRenderer.h"

#include "GlobalShader.h"
#include "CommonRenderResources.h"
#include "MobileGaussianSplattingRuntime.h"
#include "PipelineStateCache.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderResource.h"
#include "RendererInterface.h"
#include "RHIStaticStates.h"
#include "SceneView.h"
#include "ShaderParameterStruct.h"

int32 MobileGS_GetGpuDebugMode();
int32 MobileGS_GetSortPolicy();
float MobileGS_GetSortMinIntervalMs();
float MobileGS_GetSortViewAngleThresholdDeg();
float MobileGS_GetSortViewDistanceThreshold();
float MobileGS_GetSortActorTransformThreshold();

namespace
{
	FCriticalSection GMobileGSGpuProxyLock;
	TArray<TSharedRef<FMobileGSGpuProxyData, ESPMode::ThreadSafe>> GMobileGSGpuProxies;
	uint64 GNextMobileGSGpuProxyId = 1;

	struct FMobileGSDrawViewInfo
	{
		const FSceneView* SceneView = nullptr;
		FIntRect ViewRect;
	};

	class FMobileGSSplatVS final : public FGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FMobileGSSplatVS);
		SHADER_USE_PARAMETER_STRUCT(FMobileGSSplatVS, FGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER_SRV(StructuredBuffer<uint>, PackedSplatWords)
			SHADER_PARAMETER_SRV(StructuredBuffer<uint>, VisibleSplatIndices)
			SHADER_PARAMETER_SRV(StructuredBuffer<uint>, SplatChunkIndices)
			SHADER_PARAMETER_SRV(StructuredBuffer<FMobileGSChunkInfo>, ChunkData)
			SHADER_PARAMETER_STRUCT_REF(FViewUniformShaderParameters, View)
			SHADER_PARAMETER(FMatrix44f, LocalToWorld)
			SHADER_PARAMETER(FVector3f, AssetCenter)
			SHADER_PARAMETER(float, PackedRadiusScale)
			SHADER_PARAMETER(float, MaxProjectedRadius)
			SHADER_PARAMETER(float, MinAlpha)
			SHADER_PARAMETER(float, MinContribution)
			SHADER_PARAMETER(float, MinPixelRadius)
			SHADER_PARAMETER(float, SplatScale)
			SHADER_PARAMETER(uint32, ReferenceParityMode)
			SHADER_PARAMETER(FVector2f, ViewportSize)
			SHADER_PARAMETER(uint32, PackedSplatStrideWords)
			SHADER_PARAMETER(uint32, SourceSplatCount)
			SHADER_PARAMETER(uint32, VisibleSplatCount)
			SHADER_PARAMETER(uint32, DebugMode)
			SHADER_PARAMETER(uint32, bApplySourceToUnrealConversion)
		END_SHADER_PARAMETER_STRUCT()

		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
		{
			return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::ES3_1);
		}
	};

	class FMobileGSSplatPS final : public FGlobalShader
	{
		DECLARE_GLOBAL_SHADER(FMobileGSSplatPS);
		SHADER_USE_PARAMETER_STRUCT(FMobileGSSplatPS, FGlobalShader);

		BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
			SHADER_PARAMETER(float, MinAlpha)
			SHADER_PARAMETER(uint32, ReferenceParityMode)
		END_SHADER_PARAMETER_STRUCT()

		static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
		{
			return IsFeatureLevelSupported(Parameters.Platform, ERHIFeatureLevel::ES3_1);
		}
	};

	IMPLEMENT_GLOBAL_SHADER(FMobileGSSplatVS, "/Plugin/MobileGaussianSplatting/MobileGSSplatRender.usf", "MainVS", SF_Vertex);
	IMPLEMENT_GLOBAL_SHADER(FMobileGSSplatPS, "/Plugin/MobileGaussianSplatting/MobileGSSplatRender.usf", "MainPS", SF_Pixel);

	BEGIN_SHADER_PARAMETER_STRUCT(FMobileGSSplatPassParameters, )
		RENDER_TARGET_BINDING_SLOTS()
	END_SHADER_PARAMETER_STRUCT()

	template <typename ElementType>
	void CreateStructuredBufferFromArray(
		FRHICommandListBase& RHICmdList,
		const TCHAR* DebugName,
		const TArray<ElementType>& Source,
		FBufferRHIRef& OutBuffer,
		FShaderResourceViewRHIRef& OutSRV)
	{
		if (Source.Num() <= 0)
		{
			return;
		}

		const uint32 Stride = sizeof(ElementType);
		const uint32 BufferBytes = Source.Num() * Stride;
		FRHIBufferCreateDesc Desc = FRHIBufferCreateDesc::Create(
			DebugName,
			BufferBytes,
			Stride,
			BUF_Static | BUF_ShaderResource | BUF_StructuredBuffer)
			.SetInitialState(ERHIAccess::SRVMask);
		OutBuffer = RHICmdList.CreateBuffer(Desc);
		void* Data = RHICmdList.LockBuffer(OutBuffer, 0, BufferBytes, RLM_WriteOnly);
		FMemory::Memcpy(Data, Source.GetData(), BufferBytes);
		RHICmdList.UnlockBuffer(OutBuffer);
		OutSRV = RHICmdList.CreateShaderResourceView(
			OutBuffer,
			FRHIViewDesc::CreateBufferSRV()
				.SetType(FRHIViewDesc::EBufferType::Structured)
				.SetStride(Stride));
	}

	void DrawGpuProxy_RenderThread(
		FRHICommandListImmediate& RHICmdList,
		const FMobileGSDrawViewInfo& ViewInfo,
		const FMobileGSGpuProxyData& ProxyData)
	{
		if (!ProxyData.HasValidCpuData())
		{
			return;
		}

		const FSceneView* SceneView = ViewInfo.SceneView;
		if (SceneView == nullptr || !SceneView->ViewUniformBuffer.IsValid())
		{
			return;
		}

		ProxyData.InitRHI(RHICmdList, *SceneView);
		if (!ProxyData.IsRHIReady())
		{
			return;
		}

		TShaderMapRef<FMobileGSSplatVS> VertexShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		TShaderMapRef<FMobileGSSplatPS> PixelShader(GetGlobalShaderMap(GMaxRHIFeatureLevel));
		if (!VertexShader.IsValid() || !PixelShader.IsValid())
		{
			return;
		}

		FGraphicsPipelineStateInitializer GraphicsPSOInit;
		RHICmdList.ApplyCachedRenderTargets(GraphicsPSOInit);
		GraphicsPSOInit.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
		GraphicsPSOInit.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
		GraphicsPSOInit.BlendState = TStaticBlendState<
			CW_RGBA, BO_Add, BF_One, BF_InverseSourceAlpha, BO_Add, BF_One, BF_InverseSourceAlpha
		>::GetRHI();
		GraphicsPSOInit.PrimitiveType = PT_TriangleList;
		GraphicsPSOInit.BoundShaderState.VertexDeclarationRHI = GEmptyVertexDeclaration.VertexDeclarationRHI;
		GraphicsPSOInit.BoundShaderState.VertexShaderRHI = VertexShader.GetVertexShader();
		GraphicsPSOInit.BoundShaderState.PixelShaderRHI = PixelShader.GetPixelShader();
		SetGraphicsPipelineState(RHICmdList, GraphicsPSOInit, 0);

		const FIntRect ViewRect = ViewInfo.ViewRect;
		RHICmdList.SetViewport(ViewRect.Min.X, ViewRect.Min.Y, 0.0f, ViewRect.Max.X, ViewRect.Max.Y, 1.0f);

		FMobileGSSplatVS::FParameters VSParameters;
		const FMatrix LocalToClip = FMatrix(ProxyData.LocalToWorld) * SceneView->ViewMatrices.GetViewProjectionMatrix();
		VSParameters.PackedSplatWords = ProxyData.PackedSplatBufferSRV;
		VSParameters.VisibleSplatIndices = ProxyData.VisibleIndexBufferSRV;
		VSParameters.SplatChunkIndices = ProxyData.SplatChunkIndexBufferSRV;
		VSParameters.ChunkData = ProxyData.ChunkBufferSRV;
		VSParameters.View = SceneView->ViewUniformBuffer;
		VSParameters.LocalToWorld = FMatrix44f(LocalToClip);
		VSParameters.AssetCenter = ProxyData.bCenterAsset ? ProxyData.AssetCenter : FVector3f::ZeroVector;
		VSParameters.PackedRadiusScale = FMath::Max(0.001f, ProxyData.PackedRadiusScale);
		VSParameters.MaxProjectedRadius = FMath::Max(1.0f, ProxyData.MaxProjectedRadius);
		VSParameters.MinAlpha = FMath::Clamp(ProxyData.MinAlpha, 0.0f, 1.0f);
		VSParameters.MinContribution = FMath::Max(0.0f, ProxyData.MinContribution);
		VSParameters.MinPixelRadius = FMath::Max(0.0f, ProxyData.MinPixelRadius);
		VSParameters.SplatScale = FMath::Clamp(ProxyData.SplatScale, 0.01f, 4.0f);
		VSParameters.ReferenceParityMode = ProxyData.ReferenceParityMode != 0 ? 1u : 0u;
		VSParameters.ViewportSize = FVector2f(
			FMath::Max(1, ViewRect.Width()),
			FMath::Max(1, ViewRect.Height()));
		VSParameters.PackedSplatStrideWords = FMath::Max(1, ProxyData.PackedSplatStrideWords);
		VSParameters.SourceSplatCount = FMath::Max(0, ProxyData.SourceSplatCount);
		VSParameters.VisibleSplatCount = FMath::Max(0, ProxyData.VisibleSplatCount);
		VSParameters.DebugMode = FMath::Max(0, MobileGS_GetGpuDebugMode());
		VSParameters.bApplySourceToUnrealConversion = ProxyData.bApplySourceToUnrealConversion ? 1u : 0u;
		SetShaderParameters(RHICmdList, VertexShader, VertexShader.GetVertexShader(), VSParameters);

		FMobileGSSplatPS::FParameters PSParameters;
		PSParameters.MinAlpha = FMath::Clamp(ProxyData.MinAlpha, 0.0f, 1.0f);
		PSParameters.ReferenceParityMode = ProxyData.ReferenceParityMode != 0 ? 1u : 0u;
		SetShaderParameters(RHICmdList, PixelShader, PixelShader.GetPixelShader(), PSParameters);

		RHICmdList.SetStreamSource(0, nullptr, 0);
		RHICmdList.DrawIndexedPrimitive(
			ProxyData.IndexBuffer,
			0,
			0,
			4,
			0,
			2,
			ProxyData.VisibleSplatCount);
	}
}

bool FMobileGSGpuProxyData::HasValidCpuData() const
{
	return PackedSplatWords.Num() > 0
		&& VisibleSplatIndices.Num() > 0
		&& SplatChunkIndices.Num() > 0
		&& Chunks.Num() > 0
		&& VisibleSplatCount > 0
		&& SourceSplatCount > 0;
}

bool FMobileGSGpuProxyData::IsRHIReady() const
{
	return PackedSplatBufferSRV.IsValid()
		&& VisibleIndexBufferSRV.IsValid()
		&& SplatChunkIndexBufferSRV.IsValid()
		&& ChunkBufferSRV.IsValid()
		&& IndexBuffer.IsValid();
}

void FMobileGSGpuProxyData::InitRHI(FRHICommandListBase& RHICmdList, const FSceneView& SceneView) const
{
	if (!HasValidCpuData())
	{
		return;
	}

	if (!PackedSplatBufferSRV.IsValid())
	{
		CreateStructuredBufferFromArray(RHICmdList, TEXT("MobileGS.PackedSplatWords"), PackedSplatWords, PackedSplatBuffer, PackedSplatBufferSRV);
	}

	UpdateVisibleIndexBufferRHI(RHICmdList, SceneView);

	if (!SplatChunkIndexBufferSRV.IsValid())
	{
		CreateStructuredBufferFromArray(RHICmdList, TEXT("MobileGS.SplatChunkIndices"), SplatChunkIndices, SplatChunkIndexBuffer, SplatChunkIndexBufferSRV);
	}
	if (!ChunkBufferSRV.IsValid())
	{
		CreateStructuredBufferFromArray(RHICmdList, TEXT("MobileGS.ChunkData"), Chunks, ChunkBuffer, ChunkBufferSRV);
	}

	if (IndexBuffer.IsValid())
	{
		return;
	}
	const uint16 Indices[6] = { 0, 1, 2, 1, 3, 2 };
	FRHIBufferCreateDesc IndexDesc = FRHIBufferCreateDesc::Create(
		TEXT("MobileGS.QuadIndexBuffer"),
		sizeof(Indices),
		sizeof(uint16),
		BUF_Static | BUF_IndexBuffer)
		.SetInitialState(ERHIAccess::VertexOrIndexBuffer);
	IndexBuffer = RHICmdList.CreateBuffer(IndexDesc);
	void* IndexData = RHICmdList.LockBuffer(IndexBuffer, 0, sizeof(Indices), RLM_WriteOnly);
	FMemory::Memcpy(IndexData, Indices, sizeof(Indices));
	RHICmdList.UnlockBuffer(IndexBuffer);
}

void FMobileGSGpuProxyData::UpdateVisibleIndexBufferRHI(FRHICommandListBase& RHICmdList, const FSceneView& SceneView) const
{
	if (!HasValidCpuData())
	{
		return;
	}

	const FVector ViewOrigin = SceneView.ViewMatrices.GetViewOrigin();
	const FVector ViewDirection = SceneView.GetViewDirection().GetSafeNormal();
	const FMatrix CurrentLocalToWorld(LocalToWorld);
	const int32 SortPolicy = MobileGS_GetSortPolicy();
	const double NowSeconds = FPlatformTime::Seconds();
	const double SecondsSinceLastSort = LastSortSeconds < 0.0 ? TNumericLimits<double>::Max() : NowSeconds - LastSortSeconds;
	const float MinIntervalSeconds = MobileGS_GetSortMinIntervalMs() * 0.001f;
	const double ViewDistanceDelta = FVector::Dist(ViewOrigin, LastSortViewOrigin);
	const double DirectionDot = FMath::Clamp(FVector::DotProduct(ViewDirection, LastSortViewDirection), -1.0, 1.0);
	const double ViewAngleDeltaDeg = LastSortViewDirection.IsNearlyZero()
		? 180.0
		: FMath::RadiansToDegrees(FMath::Acos(DirectionDot));
	const double ActorDistanceDelta = FVector::Dist(
		CurrentLocalToWorld.GetOrigin(),
		FMatrix(LastSortLocalToWorld).GetOrigin());
	const bool bNoBuffer = !bVisibleIndexBufferSorted || !VisibleIndexBufferSRV.IsValid();
	const bool bIntervalReady = SecondsSinceLastSort >= static_cast<double>(MinIntervalSeconds);
	const bool bViewThresholdExceeded =
		ViewDistanceDelta >= static_cast<double>(MobileGS_GetSortViewDistanceThreshold())
		|| ViewAngleDeltaDeg >= static_cast<double>(MobileGS_GetSortViewAngleThresholdDeg())
		|| ActorDistanceDelta >= static_cast<double>(MobileGS_GetSortActorTransformThreshold());

	bool bShouldRebuild = bNoBuffer;
	FString SortReason = bNoBuffer ? TEXT("Initial") : TEXT("Skip");
	if (!bShouldRebuild)
	{
		if (SortPolicy <= 0)
		{
			bShouldRebuild = false;
			SortReason = TEXT("ChunkOrder");
		}
		else if (SortPolicy >= 2)
		{
			bShouldRebuild = true;
			SortReason = TEXT("EveryFrame");
		}
		else if (bIntervalReady && bViewThresholdExceeded)
		{
			bShouldRebuild = true;
			SortReason = TEXT("ViewThreshold");
		}
		else
		{
			SortReason = bIntervalReady ? TEXT("BelowViewThreshold") : TEXT("MinInterval");
		}
	}

	if (!bShouldRebuild)
	{
		++SortSkipCount;
		LastSortReason = SortReason;
		return;
	}

	const double SortStartSeconds = FPlatformTime::Seconds();
	TArray<uint32> SortedVisibleSplatIndices = VisibleSplatIndices;
	if (SortPolicy > 0 && SplatLocalCenters.Num() >= SourceSplatCount && SortedVisibleSplatIndices.Num() > 1)
	{
		const FVector SortViewOrigin = ViewOrigin;
		const FMatrix SortLocalToWorld = CurrentLocalToWorld;
		SortedVisibleSplatIndices.Sort([this, &SortViewOrigin, &SortLocalToWorld](uint32 LeftIndex, uint32 RightIndex)
		{
			const FVector3f LeftCenter = SplatLocalCenters.IsValidIndex(static_cast<int32>(LeftIndex))
				? SplatLocalCenters[static_cast<int32>(LeftIndex)]
				: FVector3f::ZeroVector;
			const FVector3f RightCenter = SplatLocalCenters.IsValidIndex(static_cast<int32>(RightIndex))
				? SplatLocalCenters[static_cast<int32>(RightIndex)]
				: FVector3f::ZeroVector;
			const FVector LeftWorld = SortLocalToWorld.TransformPosition(FVector(LeftCenter));
			const FVector RightWorld = SortLocalToWorld.TransformPosition(FVector(RightCenter));
			const double LeftDistanceSq = FVector::DistSquared(LeftWorld, SortViewOrigin);
			const double RightDistanceSq = FVector::DistSquared(RightWorld, SortViewOrigin);
			return LeftDistanceSq > RightDistanceSq;
		});
	}

	VisibleIndexBuffer.SafeRelease();
	VisibleIndexBufferSRV.SafeRelease();
	CreateStructuredBufferFromArray(RHICmdList, TEXT("MobileGS.VisibleSplatIndices"), SortedVisibleSplatIndices, VisibleIndexBuffer, VisibleIndexBufferSRV);
	LastSortViewOrigin = ViewOrigin;
	LastSortViewDirection = ViewDirection;
	LastSortLocalToWorld = LocalToWorld;
	LastSortSeconds = NowSeconds;
	LastSortMs = (FPlatformTime::Seconds() - SortStartSeconds) * 1000.0;
	LastVisibleIndexUploadBytes = static_cast<int64>(SortedVisibleSplatIndices.Num()) * sizeof(uint32);
	LastSortReason = SortReason;
	++SortRebuildCount;
	bVisibleIndexBufferSorted = true;

	UE_LOG(LogMobileGSObs, Log, TEXT("MGS-SORT-100 Policy=%d Reason=%s Rebuilds=%llu Skips=%llu VisibleSplats=%d IndexUploadBytes=%lld SortMs=%.3f ViewAngleDeltaDeg=%.3f ViewDistanceDelta=%.2f ActorDistanceDelta=%.2f"),
		SortPolicy,
		*LastSortReason,
		SortRebuildCount,
		SortSkipCount,
		SortedVisibleSplatIndices.Num(),
		LastVisibleIndexUploadBytes,
		LastSortMs,
		ViewAngleDeltaDeg,
		ViewDistanceDelta,
		ActorDistanceDelta);
}

void FMobileGSGpuProxyData::UpdateLocalToWorld_RenderThread(const FMatrix& InLocalToWorld)
{
	const FMatrix44f NewLocalToWorld(InLocalToWorld);
	LocalToWorld = NewLocalToWorld;
}

void FMobileGSGpuProxyData::ReleaseRHI()
{
	PackedSplatBuffer.SafeRelease();
	PackedSplatBufferSRV.SafeRelease();
	VisibleIndexBuffer.SafeRelease();
	VisibleIndexBufferSRV.SafeRelease();
	bVisibleIndexBufferSorted = false;
	SplatChunkIndexBuffer.SafeRelease();
	SplatChunkIndexBufferSRV.SafeRelease();
	ChunkBuffer.SafeRelease();
	ChunkBufferSRV.SafeRelease();
	IndexBuffer.SafeRelease();
}

int64 FMobileGSGpuProxyData::GetGpuUploadBytes() const
{
	return static_cast<int64>(PackedSplatWords.Num()) * sizeof(uint32)
		+ static_cast<int64>(VisibleSplatIndices.Num()) * sizeof(uint32)
		+ static_cast<int64>(SplatChunkIndices.Num()) * sizeof(uint32)
		+ static_cast<int64>(Chunks.Num()) * sizeof(FMobileGSGpuChunkInfo)
		+ 6 * static_cast<int64>(sizeof(uint16));
}

uint64 MobileGS_AllocateGpuProxyId()
{
	FScopeLock Lock(&GMobileGSGpuProxyLock);
	return GNextMobileGSGpuProxyId++;
}

void MobileGS_RegisterGpuProxy(const TSharedRef<FMobileGSGpuProxyData, ESPMode::ThreadSafe>& ProxyData)
{
	FScopeLock Lock(&GMobileGSGpuProxyLock);
	GMobileGSGpuProxies.AddUnique(ProxyData);
}

void MobileGS_UnregisterGpuProxy(uint64 ProxyId)
{
	TSharedPtr<FMobileGSGpuProxyData, ESPMode::ThreadSafe> RemovedProxy;
	{
		FScopeLock Lock(&GMobileGSGpuProxyLock);
		for (int32 Index = GMobileGSGpuProxies.Num() - 1; Index >= 0; --Index)
		{
			if (GMobileGSGpuProxies[Index]->ProxyId == ProxyId)
			{
				RemovedProxy = GMobileGSGpuProxies[Index];
				GMobileGSGpuProxies.RemoveAtSwap(Index, 1, EAllowShrinking::No);
				break;
			}
		}
	}

	if (RemovedProxy.IsValid())
	{
		ENQUEUE_RENDER_COMMAND(FMobileGSGpuProxyRelease)(
			[RemovedProxy](FRHICommandListImmediate& RHICmdList)
			{
				RemovedProxy->ReleaseRHI();
			});
	}
}

void MobileGS_OnPostOpaqueRender_RenderThread(FPostOpaqueRenderParameters& Parameters)
{
	if (Parameters.GraphBuilder == nullptr || Parameters.ColorTexture == nullptr)
	{
		return;
	}

	TArray<TSharedRef<FMobileGSGpuProxyData, ESPMode::ThreadSafe>> Proxies;
	{
		FScopeLock Lock(&GMobileGSGpuProxyLock);
		Proxies = GMobileGSGpuProxies;
	}

	if (Proxies.Num() == 0)
	{
		return;
	}

	FRDGBuilder& GraphBuilder = *Parameters.GraphBuilder;
	const FMobileGSDrawViewInfo ViewInfo{
		reinterpret_cast<const FSceneView*>(Parameters.View),
		Parameters.ViewportRect
	};
	FMobileGSSplatPassParameters* PassParameters = GraphBuilder.AllocParameters<FMobileGSSplatPassParameters>();
	PassParameters->RenderTargets[0] = FRenderTargetBinding(Parameters.ColorTexture, ERenderTargetLoadAction::ELoad);
	if (Parameters.DepthTexture != nullptr)
	{
		PassParameters->RenderTargets.DepthStencil = FDepthStencilBinding(
			Parameters.DepthTexture,
			ERenderTargetLoadAction::ELoad,
			ERenderTargetLoadAction::ELoad,
			FExclusiveDepthStencil::DepthRead_StencilNop);
	}

	GraphBuilder.AddPass(
		RDG_EVENT_NAME("MobileGS_GPUCompactExpansion"),
		PassParameters,
		ERDGPassFlags::Raster,
		[Proxies, ViewInfo](FRHICommandListImmediate& RHICmdList)
		{
			for (const TSharedRef<FMobileGSGpuProxyData, ESPMode::ThreadSafe>& Proxy : Proxies)
			{
				DrawGpuProxy_RenderThread(RHICmdList, ViewInfo, Proxy.Get());
			}
		});
}
