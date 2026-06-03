#include "MobileGaussianSplattingComponent.h"

#include "GaussianSplatMobileAsset.h"
#include "MobileGaussianSplattingGpuRenderer.h"
#include "MobileGaussianSplattingRuntime.h"
#include "DynamicMeshBuilder.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialRenderProxy.h"
#include "LocalVertexFactory.h"
#include "PrimitiveViewRelevance.h"
#include "SceneView.h"
#include "SceneInterface.h"
#include "PrimitiveSceneProxy.h"
#include "SceneManagement.h"
#include "StaticMeshResources.h"

#if PLATFORM_ANDROID
#include <android/log.h>
#endif

bool MobileGS_IsEnabled();
const FString& MobileGS_GetTestAssetPath();
int32 MobileGS_GetMaxVisibleSplats();
int32 MobileGS_GetDeviceTier();
int64 MobileGS_GetMaxResidentBytes();
float MobileGS_GetMaxProjectedRadius();
float MobileGS_GetMinAlpha();
float MobileGS_GetMinContribution();
float MobileGS_GetMinPixelRadius();
float MobileGS_GetSplatScale();
float MobileGS_GetMaxOverdrawProxy();
int32 MobileGS_GetSortMode();
int32 MobileGS_GetQualityProfile();
int32 MobileGS_GetSortPolicy();
int32 MobileGS_GetTransformPath();
int32 MobileGS_GetRenderBackend();
float MobileGS_GetScreenErrorScale();
int32 MobileGS_GetDepthBucketSize();
int32 MobileGS_GetCameraChunkMode();
float MobileGS_GetCameraChunkRadius();
float MobileGS_GetCameraChunkMoveThreshold();
float MobileGS_GetCameraChunkTickInterval();
int32 MobileGS_GetReferenceParityMode();

namespace
{
	class FMobileGaussianSplattingSceneProxy final : public FPrimitiveSceneProxy
	{
	public:
		struct FPreviewSplat
		{
			FVector Position = FVector::ZeroVector;
			FLinearColor Color = FLinearColor::White;
			float Radius = 8.0f;
		};

		FMobileGaussianSplattingSceneProxy(
			const UMobileGaussianSplattingComponent* Component,
			TArray<FPreviewSplat>&& InPreviewSplats,
			TSharedPtr<FMobileGSGpuProxyData, ESPMode::ThreadSafe> InGpuProxyData)
			: FPrimitiveSceneProxy(Component)
			, PreviewSplats(MoveTemp(InPreviewSplats))
			, GpuProxyData(MoveTemp(InGpuProxyData))
			, MaterialRenderProxy(Component->SplatMaterial != nullptr ? Component->SplatMaterial->GetRenderProxy() : nullptr)
			, MaterialInterface(Component->SplatMaterial)
			, MaterialRelevance(Component->SplatMaterial != nullptr ? Component->SplatMaterial->GetRelevance_Concurrent(GetScene().GetShaderPlatform()) : FMaterialRelevance())
			, VertexFactory(GetScene().GetFeatureLevel(), "FMobileGaussianSplattingSceneProxy")
			, bHasAssignedMaterial(Component->SplatMaterial != nullptr)
			, bUseGpuExpansion(MobileGS_GetRenderBackend() == 1 && GpuProxyData.IsValid())
			, bUsePersistentBuffers(MobileGS_GetRenderBackend() == 0)
			, DebugColor(Component->DebugSplatColor)
			, DebugPointSize(Component->DebugSplatPointSize)
			, LocalRadius(FMath::Max(1.0f, Component->DebugCloudRadius))
		{
			bWillEverBeLit = false;
			bSinglePassGDME = true;
			if (bUseGpuExpansion)
			{
				MobileGS_RegisterGpuProxy(GpuProxyData.ToSharedRef());
			}
			else if (bUsePersistentBuffers)
			{
				BuildPersistentBuffers_GameThread();
			}
		}

		virtual ~FMobileGaussianSplattingSceneProxy()
		{
			if (bUseGpuExpansion && GpuProxyData.IsValid())
			{
				MobileGS_UnregisterGpuProxy(GpuProxyData->ProxyId);
			}
			if (bUsePersistentBuffers)
			{
				VertexFactory.ReleaseResource();
				StaticMeshVertexBuffers.PositionVertexBuffer.ReleaseResource();
				StaticMeshVertexBuffers.StaticMeshVertexBuffer.ReleaseResource();
				StaticMeshVertexBuffers.ColorVertexBuffer.ReleaseResource();
			}
		}

		virtual void GetDynamicMeshElements(
			const TArray<const FSceneView*>& Views,
			const FSceneViewFamily& ViewFamily,
			uint32 VisibilityMap,
			FMeshElementCollector& Collector) const override
		{
			QUICK_SCOPE_CYCLE_COUNTER(STAT_MobileGaussianSplattingSceneProxy_GetDynamicMeshElements);

			for (int32 ViewIndex = 0; ViewIndex < Views.Num(); ++ViewIndex)
			{
				if ((VisibilityMap & (1 << ViewIndex)) == 0)
				{
					continue;
				}

				const FSceneView* View = Views[ViewIndex];
				if (View == nullptr)
				{
					continue;
				}

				const FMaterialRenderProxy* SplatMaterialProxy = MaterialRenderProxy;
				if (SplatMaterialProxy == nullptr && GEngine != nullptr && GEngine->DebugMeshMaterial != nullptr)
				{
					SplatMaterialProxy = GEngine->DebugMeshMaterial->GetRenderProxy();
				}
				if (SplatMaterialProxy == nullptr)
				{
					if (UMaterial* DefaultMaterial = UMaterial::GetDefaultMaterial(MD_Surface))
					{
						SplatMaterialProxy = DefaultMaterial->GetRenderProxy();
					}
				}
				if (SplatMaterialProxy == nullptr)
				{
					continue;
				}

				if (bUseGpuExpansion)
				{
					if (GpuProxyData.IsValid())
					{
						GpuProxyData->UpdateLocalToWorld_RenderThread(GetLocalToWorld());
					}
					continue;
				}

				if (bUsePersistentBuffers)
				{
					DrawPersistentBuffers(ViewIndex, Collector, SplatMaterialProxy);
					continue;
				}

				FDynamicMeshBuilder MeshBuilder(View->GetFeatureLevel());
				MeshBuilder.ReserveVertices(PreviewSplats.Num() * 6);
				MeshBuilder.ReserveTriangles(PreviewSplats.Num() * 2);

				const FMatrix& ProxyLocalToWorld = GetLocalToWorld();
				const FVector ViewRight = View->GetViewRight().GetSafeNormal();
				const FVector ViewUp = View->GetViewUp().GetSafeNormal();
				const FVector3f TangentX = FVector3f(ViewRight);
				const FVector3f TangentY = FVector3f(ViewUp);
				const FVector3f TangentZ = FVector3f((ViewRight ^ ViewUp).GetSafeNormal());

				for (const FPreviewSplat& Splat : PreviewSplats)
				{
					const FVector Center = ProxyLocalToWorld.TransformPosition(Splat.Position);
					const float Radius = FMath::Max(0.5f, Splat.Radius);
					const FVector Right = ViewRight * Radius;
					const FVector Up = ViewUp * Radius;
					const FColor VertexColor = Splat.Color.ToFColor(true);

					const int32 V0 = MeshBuilder.AddVertex(FVector3f(Center - Right - Up), FVector2f(0.0f, 1.0f), TangentX, TangentY, TangentZ, VertexColor);
					const int32 V1 = MeshBuilder.AddVertex(FVector3f(Center - Right + Up), FVector2f(0.0f, 0.0f), TangentX, TangentY, TangentZ, VertexColor);
					const int32 V2 = MeshBuilder.AddVertex(FVector3f(Center + Right + Up), FVector2f(1.0f, 0.0f), TangentX, TangentY, TangentZ, VertexColor);
					const int32 V3 = MeshBuilder.AddVertex(FVector3f(Center - Right - Up), FVector2f(0.0f, 1.0f), TangentX, TangentY, TangentZ, VertexColor);
					const int32 V4 = MeshBuilder.AddVertex(FVector3f(Center + Right + Up), FVector2f(1.0f, 0.0f), TangentX, TangentY, TangentZ, VertexColor);
					const int32 V5 = MeshBuilder.AddVertex(FVector3f(Center + Right - Up), FVector2f(1.0f, 1.0f), TangentX, TangentY, TangentZ, VertexColor);
					MeshBuilder.AddTriangle(V0, V1, V2);
					MeshBuilder.AddTriangle(V3, V4, V5);
				}

				FDynamicMeshBuilderSettings Settings;
				Settings.CastShadow = false;
				Settings.bDisableBackfaceCulling = true;
				Settings.bReceivesDecals = false;
				Settings.bUseSelectionOutline = false;
				Settings.bCanApplyViewModeOverrides = false;
				MeshBuilder.GetMesh(FMatrix::Identity, SplatMaterialProxy, SDPG_World, Settings, nullptr, ViewIndex, Collector);
			}
		}

		virtual FPrimitiveViewRelevance GetViewRelevance(const FSceneView* View) const override
		{
			FPrimitiveViewRelevance Result;
			Result.bDrawRelevance = IsShown(View);
			Result.bDynamicRelevance = true;
			Result.bRenderInMainPass = true;
			Result.bNormalTranslucency = true;
			Result.bShadowRelevance = false;
			Result.bEditorPrimitiveRelevance = UseEditorCompositing(View);
			MaterialRelevance.SetPrimitiveViewRelevance(Result);
			return Result;
		}

		virtual bool CanBeOccluded() const override
		{
			return false;
		}

		virtual SIZE_T GetTypeHash() const override
		{
			static size_t UniquePointer;
			return reinterpret_cast<SIZE_T>(&UniquePointer);
		}

		virtual uint32 GetMemoryFootprint() const override
		{
			return sizeof(*this) + GetAllocatedSize();
		}

		uint32 GetAllocatedSize() const
		{
			return static_cast<uint32>(PreviewSplats.GetAllocatedSize());
		}

	private:
		void BuildPersistentBuffers_GameThread()
		{
			const int32 SplatCount = PreviewSplats.Num();
			const int32 VertexCount = SplatCount * 6;
			if (VertexCount <= 0)
			{
				return;
			}

			StaticMeshVertexBuffers.PositionVertexBuffer.Init(VertexCount);
			StaticMeshVertexBuffers.StaticMeshVertexBuffer.Init(VertexCount, 1);
			StaticMeshVertexBuffers.ColorVertexBuffer.Init(VertexCount);

			const FVector3f TangentX(1.0f, 0.0f, 0.0f);
			const FVector3f TangentY(0.0f, 1.0f, 0.0f);
			const FVector3f TangentZ(0.0f, 0.0f, 1.0f);
			const FVector2f UVs[6] =
			{
				FVector2f(0.0f, 1.0f),
				FVector2f(0.0f, 0.0f),
				FVector2f(1.0f, 0.0f),
				FVector2f(0.0f, 1.0f),
				FVector2f(1.0f, 0.0f),
				FVector2f(1.0f, 1.0f)
			};

			for (int32 SplatIndex = 0; SplatIndex < SplatCount; ++SplatIndex)
			{
				const FPreviewSplat& Splat = PreviewSplats[SplatIndex];
				const FVector Center = Splat.Position;
				const float Radius = FMath::Max(0.5f, Splat.Radius);
				const FVector Corners[6] =
				{
					Center + FVector(-Radius, 0.0, -Radius),
					Center + FVector(-Radius, 0.0, Radius),
					Center + FVector(Radius, 0.0, Radius),
					Center + FVector(-Radius, 0.0, -Radius),
					Center + FVector(Radius, 0.0, Radius),
					Center + FVector(Radius, 0.0, -Radius)
				};
				const FColor VertexColor = Splat.Color.ToFColor(true);

				for (int32 CornerIndex = 0; CornerIndex < 6; ++CornerIndex)
				{
					const int32 VertexIndex = SplatIndex * 6 + CornerIndex;
					StaticMeshVertexBuffers.PositionVertexBuffer.VertexPosition(VertexIndex) = FVector3f(Corners[CornerIndex]);
					StaticMeshVertexBuffers.StaticMeshVertexBuffer.SetVertexTangents(VertexIndex, TangentX, TangentY, TangentZ);
					StaticMeshVertexBuffers.StaticMeshVertexBuffer.SetVertexUV(VertexIndex, 0, UVs[CornerIndex]);
					StaticMeshVertexBuffers.ColorVertexBuffer.VertexColor(VertexIndex) = VertexColor;
				}
			}

			FLocalVertexFactory* VertexFactoryPtr = &VertexFactory;
			FStaticMeshVertexBuffers* VertexBuffersPtr = &StaticMeshVertexBuffers;
			ENQUEUE_RENDER_COMMAND(FMobileGSPersistentBufferInit)(
				[VertexFactoryPtr, VertexBuffersPtr](FRHICommandListImmediate& RHICmdList)
				{
					VertexBuffersPtr->PositionVertexBuffer.InitResource(RHICmdList);
					VertexBuffersPtr->StaticMeshVertexBuffer.InitResource(RHICmdList);
					VertexBuffersPtr->ColorVertexBuffer.InitResource(RHICmdList);

					FLocalVertexFactory::FDataType Data;
					VertexBuffersPtr->PositionVertexBuffer.BindPositionVertexBuffer(VertexFactoryPtr, Data);
					VertexBuffersPtr->StaticMeshVertexBuffer.BindTangentVertexBuffer(VertexFactoryPtr, Data);
					VertexBuffersPtr->StaticMeshVertexBuffer.BindPackedTexCoordVertexBuffer(VertexFactoryPtr, Data);
					VertexBuffersPtr->StaticMeshVertexBuffer.BindLightMapVertexBuffer(VertexFactoryPtr, Data, 0);
					VertexBuffersPtr->ColorVertexBuffer.BindColorVertexBuffer(VertexFactoryPtr, Data);
					VertexFactoryPtr->SetData(RHICmdList, Data);
					VertexFactoryPtr->InitResource(RHICmdList);
				});
		}

		void DrawPersistentBuffers(int32 ViewIndex, FMeshElementCollector& Collector, const FMaterialRenderProxy* SplatMaterialProxy) const
		{
			const int32 VertexCount = PreviewSplats.Num() * 6;
			if (VertexCount <= 0)
			{
				return;
			}

			FMeshBatch& Mesh = Collector.AllocateMesh();
			Mesh.VertexFactory = &VertexFactory;
			Mesh.MaterialRenderProxy = SplatMaterialProxy;
			Mesh.LCI = nullptr;
			Mesh.ReverseCulling = IsLocalToWorldDeterminantNegative();
			Mesh.CastShadow = false;
			Mesh.Type = PT_TriangleList;
			Mesh.DepthPriorityGroup = SDPG_World;
			Mesh.bDisableBackfaceCulling = true;
			Mesh.bCanApplyViewModeOverrides = false;
			Mesh.bUseSelectionOutline = false;
			Mesh.bUseWireframeSelectionColoring = false;

			FMeshBatchElement& BatchElement = Mesh.Elements[0];
			BatchElement.IndexBuffer = nullptr;
			BatchElement.FirstIndex = 0;
			BatchElement.MinVertexIndex = 0;
			BatchElement.MaxVertexIndex = VertexCount - 1;
			BatchElement.NumPrimitives = PreviewSplats.Num() * 2;
			BatchElement.BaseVertexIndex = 0;

			Collector.AddMesh(ViewIndex, Mesh);
		}

		TArray<FPreviewSplat> PreviewSplats;
		TSharedPtr<FMobileGSGpuProxyData, ESPMode::ThreadSafe> GpuProxyData;
		const FMaterialRenderProxy* MaterialRenderProxy = nullptr;
		UMaterialInterface* MaterialInterface = nullptr;
		FMaterialRelevance MaterialRelevance;
		mutable FLocalVertexFactory VertexFactory;
		mutable FStaticMeshVertexBuffers StaticMeshVertexBuffers;
		bool bHasAssignedMaterial = false;
		bool bUseGpuExpansion = false;
		bool bUsePersistentBuffers = true;
		FLinearColor DebugColor;
		float DebugPointSize = 8.0f;
		float LocalRadius = 1.0f;
	};

	static TArray<FMobileGaussianSplattingSceneProxy::FPreviewSplat> BuildDebugSplatCloud(int32 SplatCount, float Radius, const FLinearColor& Color, float PointSize)
	{
		TArray<FMobileGaussianSplattingSceneProxy::FPreviewSplat> Result;
		Result.Reserve(SplatCount);

		const int32 SafeCount = FMath::Max(1, SplatCount);
		const float SafeRadius = FMath::Max(1.0f, Radius);
		const float GoldenAngle = PI * (3.0f - FMath::Sqrt(5.0f));
		for (int32 Index = 0; Index < SafeCount; ++Index)
		{
			const float T = (static_cast<float>(Index) + 0.5f) / static_cast<float>(SafeCount);
			const float Y = 1.0f - 2.0f * T;
			const float RingRadius = FMath::Sqrt(FMath::Max(0.0f, 1.0f - Y * Y));
			const float Theta = GoldenAngle * static_cast<float>(Index);
			FMobileGaussianSplattingSceneProxy::FPreviewSplat& Splat = Result.AddDefaulted_GetRef();
			Splat.Position = FVector(
				FMath::Cos(Theta) * RingRadius * SafeRadius,
				FMath::Sin(Theta) * RingRadius * SafeRadius,
				Y * SafeRadius);
			Splat.Color = Color;
			Splat.Radius = PointSize;
		}

		return Result;
	}

	static UMaterialInterface* LoadMobileGSGaussianMaterial()
	{
		static TWeakObjectPtr<UMaterialInterface> CachedMaterial;
		if (CachedMaterial.IsValid())
		{
			return CachedMaterial.Get();
		}

		UMaterialInterface* Material = LoadObject<UMaterialInterface>(
			nullptr,
			TEXT("/MobileGaussianSplatting/Materials/M_MobileGSGaussianV2.M_MobileGSGaussianV2"));
		if (Material != nullptr)
		{
			CachedMaterial = Material;
		}
		return Material;
	}

	static bool IsEngineDebugFallbackMaterial(const UMaterialInterface* Material)
	{
		if (Material == nullptr)
		{
			return true;
		}

		const FString MaterialPath = Material->GetPathName();
		return MaterialPath.Contains(TEXT("/Engine/EngineDebugMaterials/"))
			|| MaterialPath.Contains(TEXT("/Engine/EngineMaterials/WorldGridMaterial"))
			|| MaterialPath.Contains(TEXT("/Engine/EngineMaterials/DefaultMaterial"));
	}

	static UMaterialInterface* ResolveMobileGSSplatMaterial(UMaterialInterface* CurrentMaterial)
	{
		if (!IsEngineDebugFallbackMaterial(CurrentMaterial))
		{
			return CurrentMaterial;
		}

		if (UMaterialInterface* GaussianMaterial = LoadMobileGSGaussianMaterial())
		{
			return GaussianMaterial;
		}

		if (CurrentMaterial != nullptr)
		{
			return CurrentMaterial;
		}

		return UMaterial::GetDefaultMaterial(MD_Surface);
	}

	static int32 GetEffectivePreviewSplatDrawLimit(int32 ComponentLimit)
	{
		const int32 Phase7DefaultBudget = 32768;
		const int32 GpuExpansionDefaultBudget = 1000000;
		const int32 RuntimeVisibleBudget = MobileGS_GetMaxVisibleSplats();
		const int32 RequestedLimit = MobileGS_GetRenderBackend() == 1
			? FMath::Max(ComponentLimit <= 150000 ? GpuExpansionDefaultBudget : ComponentLimit, RuntimeVisibleBudget)
			: (ComponentLimit <= 4096 ? Phase7DefaultBudget : ComponentLimit);
		return FMath::Clamp(RequestedLimit, 1, RuntimeVisibleBudget);
	}

	static TArray<FMobileGaussianSplattingSceneProxy::FPreviewSplat> BuildAssetPreviewSplats(const UGaussianSplatMobileAsset& Asset, int32 DrawLimit)
	{
		TArray<FMobileGaussianSplattingSceneProxy::FPreviewSplat> Result;
		const int32 SafeLimit = FMath::Clamp(DrawLimit, 1, 65536);
		Result.Reserve(FMath::Min(Asset.Splats.Num(), SafeLimit));

		for (int32 Index = 0; Index < Asset.Splats.Num() && Result.Num() < SafeLimit; ++Index)
		{
			const FGaussianSplatMobilePackedSplat& Source = Asset.Splats[Index];
			if (Source.Opacity < MobileGS_GetMinAlpha())
			{
				continue;
			}

			FMobileGaussianSplattingSceneProxy::FPreviewSplat& Splat = Result.AddDefaulted_GetRef();
			Splat.Position = FVector(Source.Position);
			Splat.Color = FLinearColor(Source.Color).CopyWithNewOpacity(Source.Opacity);
			Splat.Radius = FMath::Clamp(Source.Radius, 1.0f, MobileGS_GetMaxProjectedRadius());
		}

		return Result;
	}

	static uint16 ReadUInt16LE(const TArray<uint8>& Payload, int32 Offset)
	{
		if (!Payload.IsValidIndex(Offset + 1))
		{
			return 0;
		}

		return static_cast<uint16>(Payload[Offset]) | (static_cast<uint16>(Payload[Offset + 1]) << 8);
	}

	static int32 GetChunkGlobalFirstSplat(const UGaussianSplatMobileAsset& Asset, const FGaussianSplatMobileChunk& Chunk)
	{
		return Chunk.PageIndex >= 0 && Asset.Pages.IsValidIndex(Chunk.PageIndex)
			? Asset.Pages[Chunk.PageIndex].FirstSplat + Chunk.FirstSplatInPage
			: Chunk.FirstSplatInPage;
	}

	struct FSplatChunkRange
	{
		int32 FirstSplat = 0;
		int32 EndSplat = 0;
		int32 ChunkIndex = INDEX_NONE;
	};

	static TArray<FSplatChunkRange> BuildSortedChunkRanges(const UGaussianSplatMobileAsset& Asset, int32 RuntimeSplatCount)
	{
		TArray<FSplatChunkRange> Ranges;
		Ranges.Reserve(Asset.Chunks.Num());
		for (int32 ChunkIndex = 0; ChunkIndex < Asset.Chunks.Num(); ++ChunkIndex)
		{
			const FGaussianSplatMobileChunk& Chunk = Asset.Chunks[ChunkIndex];
			const int32 FirstSplat = GetChunkGlobalFirstSplat(Asset, Chunk);
			const int32 EndSplat = FMath::Min(FirstSplat + Chunk.SplatCount, RuntimeSplatCount);
			if (FirstSplat >= 0 && EndSplat > FirstSplat)
			{
				FSplatChunkRange& Range = Ranges.AddDefaulted_GetRef();
				Range.FirstSplat = FirstSplat;
				Range.EndSplat = EndSplat;
				Range.ChunkIndex = ChunkIndex;
			}
		}
		Ranges.Sort([](const FSplatChunkRange& Left, const FSplatChunkRange& Right)
		{
			return Left.FirstSplat < Right.FirstSplat;
		});
		return Ranges;
	}

	static int32 FindChunkIndexForSplatIndex(const TArray<FSplatChunkRange>& Ranges, int32 SplatIndex)
	{
		int32 Low = 0;
		int32 High = Ranges.Num() - 1;
		while (Low <= High)
		{
			const int32 Mid = Low + (High - Low) / 2;
			const FSplatChunkRange& Range = Ranges[Mid];
			if (SplatIndex < Range.FirstSplat)
			{
				High = Mid - 1;
			}
			else if (SplatIndex >= Range.EndSplat)
			{
				Low = Mid + 1;
			}
			else
			{
				return Range.ChunkIndex;
			}
		}
		return INDEX_NONE;
	}

	static const FGaussianSplatMobileChunk* FindChunkForSplatIndex(const UGaussianSplatMobileAsset& Asset, int32 SplatIndex)
	{
		for (const FGaussianSplatMobileChunk& Chunk : Asset.Chunks)
		{
			const int32 GlobalFirstSplat = GetChunkGlobalFirstSplat(Asset, Chunk);
			if (SplatIndex >= GlobalFirstSplat && SplatIndex < GlobalFirstSplat + Chunk.SplatCount)
			{
				return &Chunk;
			}
		}

		return nullptr;
	}

	static float GetCompactSplatOpacity(const UGaussianSplatMobileAsset& Asset, int32 SplatIndex)
	{
		if (!Asset.HasCompactPayload())
		{
			return 0.0f;
		}

		const int32 Offset = SplatIndex * Asset.PackedSplatStrideBytes;
		return Asset.PackedSplatData.IsValidIndex(Offset + 15)
			? static_cast<float>(Asset.PackedSplatData[Offset + 15]) / 255.0f
			: 0.0f;
	}

	static float GetCompactSplatRadius(const UGaussianSplatMobileAsset& Asset, int32 SplatIndex)
	{
		if (!Asset.HasCompactPayload())
		{
			return 1.0f;
		}

		const int32 Offset = SplatIndex * Asset.PackedSplatStrideBytes;
		const float RadiusScale = FMath::Max(1.0f, Asset.PackedRadiusScale);
		const float RadiusX = static_cast<float>(ReadUInt16LE(Asset.PackedSplatData, Offset + 6)) / 65535.0f * RadiusScale;
		const float RadiusY = static_cast<float>(ReadUInt16LE(Asset.PackedSplatData, Offset + 8)) / 65535.0f * RadiusScale;
		const float RadiusZ = static_cast<float>(ReadUInt16LE(Asset.PackedSplatData, Offset + 10)) / 65535.0f * RadiusScale;
		return FMath::Clamp(FMath::Max3(RadiusX, RadiusY, RadiusZ), 1.0f, MobileGS_GetMaxProjectedRadius());
	}

	static bool DecodeCompactPreviewSplat(
		const UGaussianSplatMobileAsset& Asset,
		int32 SplatIndex,
		bool bCenterAssetAtComponentOrigin,
		FMobileGaussianSplattingSceneProxy::FPreviewSplat& OutSplat)
	{
		if (!Asset.HasCompactPayload())
		{
			return false;
		}

		const FGaussianSplatMobileChunk* Chunk = FindChunkForSplatIndex(Asset, SplatIndex);
		if (Chunk == nullptr)
		{
			return false;
		}

		const int32 Offset = SplatIndex * Asset.PackedSplatStrideBytes;
		if (!Asset.PackedSplatData.IsValidIndex(Offset + Asset.PackedSplatStrideBytes - 1))
		{
			return false;
		}

		const FVector NormalizedPosition(
			static_cast<double>(ReadUInt16LE(Asset.PackedSplatData, Offset + 0)) / 65535.0,
			static_cast<double>(ReadUInt16LE(Asset.PackedSplatData, Offset + 2)) / 65535.0,
			static_cast<double>(ReadUInt16LE(Asset.PackedSplatData, Offset + 4)) / 65535.0);
		const FVector ChunkCenter = FVector(Chunk->Bounds.Origin);
		const FVector ChunkExtent = FVector(Chunk->Bounds.BoxExtent).ComponentMax(FVector(0.001));
		const FVector CenterOffset = bCenterAssetAtComponentOrigin ? FVector(Asset.AssetBounds.Origin) : FVector::ZeroVector;
		OutSplat.Position = ChunkCenter + ((NormalizedPosition * 2.0) - FVector(1.0)) * ChunkExtent - CenterOffset;
		if (!Asset.bSourceCoordinatesConvertedToUnreal)
		{
			OutSplat.Position = FVector(OutSplat.Position.Z, OutSplat.Position.X, -OutSplat.Position.Y);
		}

		OutSplat.Radius = GetCompactSplatRadius(Asset, SplatIndex);
		OutSplat.Color = FLinearColor(FColor(
			Asset.PackedSplatData[Offset + 12],
			Asset.PackedSplatData[Offset + 13],
			Asset.PackedSplatData[Offset + 14],
			Asset.PackedSplatData[Offset + 15]));
		return true;
	}

	struct FSelectionChunk
	{
		int32 ChunkIndex = INDEX_NONE;
		int32 PageIndex = INDEX_NONE;
		int32 DepthBucket = 0;
		int64 PageBytesIfNew = 0;
		float Score = 0.0f;
		float EstimatedScreenError = 0.0f;
		float DistanceFromComponent = 0.0f;
		float DistanceFromCamera = 0.0f;
		float ViewDepth = 0.0f;
	};

	struct FSelectionView
	{
		bool bHasCamera = false;
		FVector CameraLocal = FVector::ZeroVector;
		FVector CameraForwardLocal = FVector::ForwardVector;
	};

	struct FSelectionResult
	{
		TArray<int32> VisibleSplatIndices;
		int32 SelectedChunks = 0;
		int32 SelectedPages = 0;
		int32 CulledChunks = 0;
		int32 ScreenErrorRejectedChunks = 0;
		int32 ResidentBudgetRejectedChunks = 0;
		int32 ResidentOverBudgetPages = 0;
		int32 VisibleBudgetRejectedChunks = 0;
		int32 AlphaRejected = 0;
		int32 NeedleRejected = 0;
		int32 BorderlineNeedles = 0;
		int32 OverdrawRejected = 0;
		int32 BudgetRejectedSplats = 0;
		int32 CameraRadiusRejectedChunks = 0;
		int32 CandidateChunks = 0;
		int32 CandidatePages = 0;
		int32 CameraChunkMode = 0;
		float CameraChunkRadius = 0.0f;
		int64 ResidentBudgetBytes = 0;
		double SelectionMs = 0.0;
		double TransformMs = 0.0;
		int64 SourceBytes = 0;
		int64 ResidentPageBytes = 0;
		int64 TransientBytes = 0;
		int64 UploadBytes = 0;
		int64 PersistentVertexBytes = 0;
		float OverdrawProxy = 0.0f;
		float HighestSelectedScore = 0.0f;
		float LowestSelectedScore = 0.0f;
	};

	static FVector3f GetCompactSplatRadii(const UGaussianSplatMobileAsset& Asset, int32 SplatIndex)
	{
		const int32 Offset = SplatIndex * Asset.PackedSplatStrideBytes;
		if (!Asset.PackedSplatData.IsValidIndex(Offset + 11))
		{
			return FVector3f::ZeroVector;
		}

		const float RadiusScale = FMath::Max(0.001f, Asset.PackedRadiusScale);
		return FVector3f(
			static_cast<float>(ReadUInt16LE(Asset.PackedSplatData, Offset + 6)) / 65535.0f * RadiusScale,
			static_cast<float>(ReadUInt16LE(Asset.PackedSplatData, Offset + 8)) / 65535.0f * RadiusScale,
			static_cast<float>(ReadUInt16LE(Asset.PackedSplatData, Offset + 10)) / 65535.0f * RadiusScale);
	}

	static float GetEffectiveRankFromRadii(const FVector3f& Radii)
	{
		const FVector3f RadiusSq(
			FMath::Max(Radii.X * Radii.X, 1.0e-10f),
			FMath::Max(Radii.Y * Radii.Y, 1.0e-10f),
			FMath::Max(Radii.Z * Radii.Z, 1.0e-10f));
		const float Sum = FMath::Max(RadiusSq.X + RadiusSq.Y + RadiusSq.Z, 1.0e-10f);
		const float Qx = RadiusSq.X / Sum;
		const float Qy = RadiusSq.Y / Sum;
		const float Qz = RadiusSq.Z / Sum;
		const float Entropy = -(Qx * FMath::Loge(Qx) + Qy * FMath::Loge(Qy) + Qz * FMath::Loge(Qz));
		return FMath::Exp(Entropy);
	}

	static bool IsCompactNeedleSplat(const UGaussianSplatMobileAsset& Asset, int32 SplatIndex, bool& bOutBorderline)
	{
		bOutBorderline = false;
		if (!Asset.HasCompactPayload())
		{
			return false;
		}

		const float EffectiveRank = GetEffectiveRankFromRadii(GetCompactSplatRadii(Asset, SplatIndex));
		if (EffectiveRank < 1.04f)
		{
			return true;
		}

		bOutBorderline = EffectiveRank < 1.08f;
		return false;
	}

	static bool IsChunkVisibleEnough(const UGaussianSplatMobileAsset& Asset, const FGaussianSplatMobileChunk& Chunk)
	{
		if (Chunk.SplatCount <= 0)
		{
			return false;
		}

		const FVector Center = FVector(Chunk.Bounds.Origin);
		const FVector AssetCenter = FVector(Asset.AssetBounds.Origin);
		const double DistanceFromAssetCenter = FVector::Dist(Center, AssetCenter);
		const double MaxDistance = FMath::Max(100.0, static_cast<double>(Asset.AssetBounds.SphereRadius) * 3.0);
		return DistanceFromAssetCenter <= MaxDistance;
	}

	static int64 GetPageEncodedBytes(const UGaussianSplatMobileAsset& Asset, int32 PageIndex)
	{
		return Asset.Pages.IsValidIndex(PageIndex) ? Asset.Pages[PageIndex].EncodedByteSize : 0;
	}

	static float EstimateChunkScreenError(const UGaussianSplatMobileAsset& Asset, const FGaussianSplatMobileChunk& Chunk, float DistanceFromComponent)
	{
		const float ChunkRadius = FMath::Max(1.0f, Chunk.Bounds.SphereRadius);
		const float AssetRadius = FMath::Max(1.0f, Asset.AssetBounds.SphereRadius);
		const float NormalizedImportance = FMath::Max(0.01f, Chunk.Importance);
		const float Distance = FMath::Max(1.0f, DistanceFromComponent);
		const float EstimatedScreenError = (ChunkRadius / Distance) * MobileGS_GetScreenErrorScale() * NormalizedImportance;
		return FMath::Max(Chunk.ScreenError, EstimatedScreenError / AssetRadius);
	}

	static float BuildChunkSelectionScore(const FGaussianSplatMobileChunk& Chunk, float EstimatedScreenError, float DistanceFromComponent)
	{
		const float DistancePenalty = 1.0f / FMath::Sqrt(FMath::Max(1.0f, DistanceFromComponent));
		return FMath::Max(0.01f, Chunk.Importance) * 1000.0f + EstimatedScreenError * 100.0f + DistancePenalty;
	}

	static FVector GetRenderedChunkCenter(const UGaussianSplatMobileAsset& Asset, const FGaussianSplatMobileChunk& Chunk, bool bCenterAssetAtComponentOrigin)
	{
		FVector Center = FVector(Chunk.Bounds.Origin) - (bCenterAssetAtComponentOrigin ? FVector(Asset.AssetBounds.Origin) : FVector::ZeroVector);
		if (!Asset.bSourceCoordinatesConvertedToUnreal)
		{
			Center = FVector(Center.Z, Center.X, -Center.Y);
		}
		return Center;
	}

	static FVector DecodeCompactSplatCenterLocal(
		const UGaussianSplatMobileAsset& Asset,
		const TArray<FSplatChunkRange>& ChunkRanges,
		int32 SplatIndex,
		bool bCenterAssetAtComponentOrigin)
	{
		const int32 ChunkIndex = FindChunkIndexForSplatIndex(ChunkRanges, SplatIndex);
		if (!Asset.Chunks.IsValidIndex(ChunkIndex))
		{
			return FVector::ZeroVector;
		}

		const int32 SourceByteOffset = SplatIndex * Asset.PackedSplatStrideBytes;
		if (!Asset.PackedSplatData.IsValidIndex(SourceByteOffset + 5))
		{
			return FVector::ZeroVector;
		}

		const FGaussianSplatMobileChunk& Chunk = Asset.Chunks[ChunkIndex];
		const FVector ChunkCenter = FVector(Chunk.Bounds.Origin);
		const FVector ChunkExtent = FVector(Chunk.Bounds.BoxExtent).ComponentMax(FVector(0.001));
		const FVector CenterOffset = bCenterAssetAtComponentOrigin ? FVector(Asset.AssetBounds.Origin) : FVector::ZeroVector;
		const FVector NormalizedPosition(
			static_cast<double>(ReadUInt16LE(Asset.PackedSplatData, SourceByteOffset + 0)) / 65535.0,
			static_cast<double>(ReadUInt16LE(Asset.PackedSplatData, SourceByteOffset + 2)) / 65535.0,
			static_cast<double>(ReadUInt16LE(Asset.PackedSplatData, SourceByteOffset + 4)) / 65535.0);

		FVector CenterLocal = ChunkCenter + ((NormalizedPosition * 2.0) - FVector(1.0)) * ChunkExtent - CenterOffset;
		if (!Asset.bSourceCoordinatesConvertedToUnreal)
		{
			CenterLocal = FVector(CenterLocal.Z, CenterLocal.X, -CenterLocal.Y);
		}
		return CenterLocal;
	}

	static FSelectionResult SelectVisibleSplats(const UGaussianSplatMobileAsset& Asset, int32 DrawLimit, const FSelectionView& SelectionView, bool bCenterAssetAtComponentOrigin)
	{
		const double StartSeconds = FPlatformTime::Seconds();
		FSelectionResult Result;

		const int32 VisibleBudget = FMath::Max(1, FMath::Min(DrawLimit, MobileGS_GetMaxVisibleSplats()));
		const int64 ResidentBudget = FMath::Max<int64>(1024, MobileGS_GetMaxResidentBytes());
		const float OverdrawBudget = MobileGS_GetMaxOverdrawProxy();
		const bool bReferenceParityMode = MobileGS_GetReferenceParityMode() != 0;
		const bool bCameraChunkMode = MobileGS_GetCameraChunkMode() != 0 && SelectionView.bHasCamera;
		const float CameraChunkRadius = MobileGS_GetCameraChunkRadius();
		const int32 RuntimeSplatCount = Asset.HasCompactPayload()
			? static_cast<int32>(FMath::Min<int64>(Asset.MobileSplatCount, MAX_int32))
			: Asset.Splats.Num();
		Result.VisibleSplatIndices.Reserve(FMath::Min(VisibleBudget, RuntimeSplatCount));
		Result.SourceBytes = Asset.GetEstimatedPackedPayloadBytes();
		Result.UploadBytes = 0;
		Result.ResidentBudgetBytes = ResidentBudget;
		Result.CameraChunkMode = bCameraChunkMode ? 1 : 0;
		Result.CameraChunkRadius = bCameraChunkMode ? CameraChunkRadius : 0.0f;

		TArray<FSelectionChunk> Candidates;
		Candidates.Reserve(Asset.Chunks.Num());
		TSet<int32> CandidatePages;
		TSet<int32> ResidentPages;

		for (int32 ChunkIndex = 0; ChunkIndex < Asset.Chunks.Num(); ++ChunkIndex)
		{
			const FGaussianSplatMobileChunk& Chunk = Asset.Chunks[ChunkIndex];
			if (!IsChunkVisibleEnough(Asset, Chunk))
			{
				++Result.CulledChunks;
				continue;
			}

			const FVector RenderedChunkCenter = GetRenderedChunkCenter(Asset, Chunk, bCenterAssetAtComponentOrigin);
			const float DistanceFromComponent = static_cast<float>(RenderedChunkCenter.Length());
			float DistanceFromCamera = 0.0f;
			float ViewDepth = 0.0f;
			if (bCameraChunkMode)
			{
				const FVector CameraToChunk = RenderedChunkCenter - SelectionView.CameraLocal;
				DistanceFromCamera = static_cast<float>(CameraToChunk.Length());
				ViewDepth = static_cast<float>(FVector::DotProduct(CameraToChunk, SelectionView.CameraForwardLocal));
				if (DistanceFromCamera > CameraChunkRadius + FMath::Max(0.0f, Chunk.Bounds.SphereRadius))
				{
					++Result.CameraRadiusRejectedChunks;
					Result.BudgetRejectedSplats += Chunk.SplatCount;
					continue;
				}
			}

			const float EstimatedScreenError = EstimateChunkScreenError(Asset, Chunk, DistanceFromComponent);
			if (EstimatedScreenError <= 0.0001f)
			{
				++Result.ScreenErrorRejectedChunks;
				continue;
			}

			FSelectionChunk& Candidate = Candidates.AddDefaulted_GetRef();
			Candidate.ChunkIndex = ChunkIndex;
			Candidate.PageIndex = Chunk.PageIndex;
			Candidate.DepthBucket = FMath::FloorToInt(static_cast<float>(Chunk.Bounds.Origin.Z) / static_cast<float>(MobileGS_GetDepthBucketSize()));
			Candidate.EstimatedScreenError = EstimatedScreenError;
			Candidate.DistanceFromComponent = DistanceFromComponent;
			Candidate.DistanceFromCamera = bCameraChunkMode ? DistanceFromCamera : DistanceFromComponent;
			Candidate.ViewDepth = ViewDepth;
			Candidate.Score = BuildChunkSelectionScore(Chunk, EstimatedScreenError, DistanceFromComponent);
			Candidate.PageBytesIfNew = GetPageEncodedBytes(Asset, Chunk.PageIndex);
			CandidatePages.Add(Chunk.PageIndex);
		}
		Result.CandidateChunks = Candidates.Num();
		Result.CandidatePages = CandidatePages.Num();

		const int32 SortMode = MobileGS_GetSortMode();
		Candidates.Sort([SortMode, bCameraChunkMode](const FSelectionChunk& Left, const FSelectionChunk& Right)
		{
			if (bCameraChunkMode && SortMode == 1 && !FMath::IsNearlyEqual(Left.ViewDepth, Right.ViewDepth))
			{
				return Left.ViewDepth > Right.ViewDepth;
			}

			if (bCameraChunkMode && SortMode != 1 && !FMath::IsNearlyEqual(Left.DistanceFromCamera, Right.DistanceFromCamera))
			{
				return Left.DistanceFromCamera < Right.DistanceFromCamera;
			}

			if (SortMode == 1 && Left.DepthBucket != Right.DepthBucket)
			{
				return Left.DepthBucket > Right.DepthBucket;
			}

			if (SortMode == 2 && !FMath::IsNearlyEqual(Left.DistanceFromComponent, Right.DistanceFromComponent))
			{
				return Left.DistanceFromComponent < Right.DistanceFromComponent;
			}

			if (!FMath::IsNearlyEqual(Left.Score, Right.Score))
			{
				return Left.Score > Right.Score;
			}

			return Left.ChunkIndex < Right.ChunkIndex;
		});

		for (int32 CandidateIndex = 0; CandidateIndex < Candidates.Num(); ++CandidateIndex)
		{
			const FSelectionChunk& Candidate = Candidates[CandidateIndex];
			if (Result.VisibleSplatIndices.Num() >= VisibleBudget)
			{
				Result.VisibleBudgetRejectedChunks += Candidates.Num() - CandidateIndex;
				break;
			}

			const FGaussianSplatMobileChunk& Chunk = Asset.Chunks[Candidate.ChunkIndex];
			const bool bPageAlreadyResident = ResidentPages.Contains(Chunk.PageIndex);
			const int64 PageBytesIfNew = bPageAlreadyResident ? 0 : Candidate.PageBytesIfNew;
			if (PageBytesIfNew > 0 && Result.ResidentPageBytes + PageBytesIfNew > ResidentBudget)
			{
				if (Result.SelectedChunks > 0)
				{
					++Result.ResidentBudgetRejectedChunks;
					Result.BudgetRejectedSplats += Chunk.SplatCount;
					continue;
				}

				++Result.ResidentOverBudgetPages;
			}

			if (!bPageAlreadyResident)
			{
				ResidentPages.Add(Chunk.PageIndex);
				Result.ResidentPageBytes += PageBytesIfNew;
			}

			++Result.SelectedChunks;
			if (Result.SelectedChunks == 1)
			{
				Result.HighestSelectedScore = Candidate.Score;
				Result.LowestSelectedScore = Candidate.Score;
			}
			else
			{
				Result.HighestSelectedScore = FMath::Max(Result.HighestSelectedScore, Candidate.Score);
				Result.LowestSelectedScore = FMath::Min(Result.LowestSelectedScore, Candidate.Score);
			}

			const int32 GlobalFirstSplat = GetChunkGlobalFirstSplat(Asset, Chunk);
			const int32 GlobalEndSplat = FMath::Min(GlobalFirstSplat + Chunk.SplatCount, RuntimeSplatCount);

			for (int32 SplatIndex = GlobalFirstSplat; SplatIndex < GlobalEndSplat; ++SplatIndex)
			{
				if (Result.VisibleSplatIndices.Num() >= VisibleBudget)
				{
					Result.BudgetRejectedSplats += GlobalEndSplat - SplatIndex;
					break;
				}

				const float SplatOpacity = Asset.HasCompactPayload()
					? GetCompactSplatOpacity(Asset, SplatIndex)
					: Asset.Splats[SplatIndex].Opacity;
				if (SplatOpacity < MobileGS_GetMinAlpha())
				{
					++Result.AlphaRejected;
					continue;
				}
				bool bBorderlineNeedle = false;
				if (!bReferenceParityMode && IsCompactNeedleSplat(Asset, SplatIndex, bBorderlineNeedle))
				{
					++Result.NeedleRejected;
					continue;
				}
				if (bBorderlineNeedle)
				{
					++Result.BorderlineNeedles;
				}

				const float SplatRadius = Asset.HasCompactPayload()
					? GetCompactSplatRadius(Asset, SplatIndex)
					: Asset.Splats[SplatIndex].Radius;
				const float SplatOverdraw = FMath::Square(FMath::Clamp(SplatRadius, 1.0f, MobileGS_GetMaxProjectedRadius()));
				if (!bReferenceParityMode && OverdrawBudget > 0.0f && Result.VisibleSplatIndices.Num() > 0 && Result.OverdrawProxy + SplatOverdraw > OverdrawBudget)
				{
					++Result.OverdrawRejected;
					++Result.BudgetRejectedSplats;
					continue;
				}
				Result.OverdrawProxy += SplatOverdraw;
				Result.VisibleSplatIndices.Add(SplatIndex);
			}
		}

		Result.SelectedPages = ResidentPages.Num();

		if (SortMode == 2 && SelectionView.bHasCamera && Result.VisibleSplatIndices.Num() > 1 && Asset.HasCompactPayload())
		{
			struct FSplatDepthSortEntry
			{
				int32 SplatIndex = INDEX_NONE;
				float Depth = 0.0f;
			};

			const TArray<FSplatChunkRange> ChunkRanges = BuildSortedChunkRanges(Asset, RuntimeSplatCount);
			const FVector CameraLocal = SelectionView.CameraLocal;
			const FVector CameraForwardLocal = SelectionView.CameraForwardLocal.GetSafeNormal();

			TArray<FSplatDepthSortEntry> SortEntries;
			SortEntries.Reserve(Result.VisibleSplatIndices.Num());
			for (const int32 SplatIndex : Result.VisibleSplatIndices)
			{
				FSplatDepthSortEntry& Entry = SortEntries.AddDefaulted_GetRef();
				Entry.SplatIndex = SplatIndex;
				Entry.Depth = static_cast<float>(FVector::DotProduct(DecodeCompactSplatCenterLocal(Asset, ChunkRanges, SplatIndex, bCenterAssetAtComponentOrigin) - CameraLocal, CameraForwardLocal));
			}

			SortEntries.Sort([](const FSplatDepthSortEntry& Left, const FSplatDepthSortEntry& Right)
			{
				if (!FMath::IsNearlyEqual(Left.Depth, Right.Depth))
				{
					return Left.Depth > Right.Depth;
				}
				return Left.SplatIndex < Right.SplatIndex;
			});

			Result.VisibleSplatIndices.Reset(SortEntries.Num());
			for (const FSplatDepthSortEntry& Entry : SortEntries)
			{
				Result.VisibleSplatIndices.Add(Entry.SplatIndex);
			}
		}

		Result.SelectionMs = (FPlatformTime::Seconds() - StartSeconds) * 1000.0;
		return Result;
	}

	static TArray<FMobileGaussianSplattingSceneProxy::FPreviewSplat> BuildAssetPreviewSplatsFromSelection(const UGaussianSplatMobileAsset& Asset, FSelectionResult& Selection, bool bCenterAssetAtComponentOrigin)
	{
		const double StartSeconds = FPlatformTime::Seconds();
		TArray<FMobileGaussianSplattingSceneProxy::FPreviewSplat> Result;
		Result.Reserve(Selection.VisibleSplatIndices.Num());

		const FVector CenterOffset = bCenterAssetAtComponentOrigin ? FVector(Asset.AssetBounds.Origin) : FVector::ZeroVector;
		for (const int32 SplatIndex : Selection.VisibleSplatIndices)
		{
			if (Asset.HasCompactPayload())
			{
				FMobileGaussianSplattingSceneProxy::FPreviewSplat& Splat = Result.AddDefaulted_GetRef();
				if (!DecodeCompactPreviewSplat(Asset, SplatIndex, bCenterAssetAtComponentOrigin, Splat))
				{
					Result.Pop(EAllowShrinking::No);
				}
				continue;
			}

			if (!Asset.Splats.IsValidIndex(SplatIndex))
			{
				continue;
			}

			const FGaussianSplatMobilePackedSplat& Source = Asset.Splats[SplatIndex];
			FMobileGaussianSplattingSceneProxy::FPreviewSplat& Splat = Result.AddDefaulted_GetRef();
			Splat.Position = FVector(Source.Position) - CenterOffset;
			Splat.Color = FLinearColor(Source.Color).CopyWithNewOpacity(Source.Opacity);
			Splat.Radius = FMath::Clamp(Source.Radius, 1.0f, MobileGS_GetMaxProjectedRadius());
		}

		const int32 BytesPerTransientSplat = MobileGS_GetTransformPath() == 1 ? 32 : sizeof(FMobileGaussianSplattingSceneProxy::FPreviewSplat);
		Selection.TransientBytes = static_cast<int64>(Result.Num()) * BytesPerTransientSplat;
		Selection.TransformMs = (FPlatformTime::Seconds() - StartSeconds) * 1000.0;
		return Result;
	}

	static TSharedPtr<FMobileGSGpuProxyData, ESPMode::ThreadSafe> BuildGpuProxyDataFromSelection(
		const UGaussianSplatMobileAsset& Asset,
		const FSelectionResult& Selection,
		const FMatrix& LocalToWorld,
		bool bCenterAssetAtComponentOrigin)
	{
		if (!Asset.HasCompactPayload() || Selection.VisibleSplatIndices.Num() <= 0)
		{
			return nullptr;
		}

		TSharedRef<FMobileGSGpuProxyData, ESPMode::ThreadSafe> Data = MakeShared<FMobileGSGpuProxyData, ESPMode::ThreadSafe>();
		Data->ProxyId = MobileGS_AllocateGpuProxyId();
		Data->LocalToWorld = FMatrix44f(LocalToWorld);
		Data->AssetCenter = FVector3f(Asset.AssetBounds.Origin);
		Data->PackedRadiusScale = FMath::Max(0.001f, Asset.PackedRadiusScale);
		Data->MaxProjectedRadius = MobileGS_GetMaxProjectedRadius();
		Data->MinAlpha = MobileGS_GetMinAlpha();
		Data->MinContribution = MobileGS_GetMinContribution();
		Data->MinPixelRadius = MobileGS_GetMinPixelRadius();
		Data->SplatScale = MobileGS_GetSplatScale();
		Data->ReferenceParityMode = MobileGS_GetReferenceParityMode();
		Data->PackedSplatStrideWords = FMath::Max(1, Asset.PackedSplatStrideBytes / static_cast<int32>(sizeof(uint32)));
		Data->SourceSplatCount = 0;
		Data->VisibleSplatCount = 0;
		Data->bCenterAsset = bCenterAssetAtComponentOrigin;
		Data->bApplySourceToUnrealConversion = !Asset.bSourceCoordinatesConvertedToUnreal;

		const int32 RuntimeSplatCount = static_cast<int32>(FMath::Min<int64>(Asset.MobileSplatCount, MAX_int32));
		const TArray<FSplatChunkRange> ChunkRanges = BuildSortedChunkRanges(Asset, RuntimeSplatCount);
		TMap<int32, uint32> ChunkIndexRemap;

		Data->PackedSplatWords.Reserve(Selection.VisibleSplatIndices.Num() * Data->PackedSplatStrideWords);
		Data->VisibleSplatIndices.Reserve(Selection.VisibleSplatIndices.Num());
		Data->SplatChunkIndices.Reserve(Selection.VisibleSplatIndices.Num());
		Data->SplatLocalCenters.Reserve(Selection.VisibleSplatIndices.Num());
		Data->Chunks.Reserve(FMath::Min(Asset.Chunks.Num(), Selection.SelectedChunks));

		const FVector CenterOffset = bCenterAssetAtComponentOrigin ? FVector(Asset.AssetBounds.Origin) : FVector::ZeroVector;
		for (const int32 OriginalSplatIndex : Selection.VisibleSplatIndices)
		{
			const int32 OriginalChunkIndex = FindChunkIndexForSplatIndex(ChunkRanges, OriginalSplatIndex);
			if (!Asset.Chunks.IsValidIndex(OriginalChunkIndex))
			{
				continue;
			}

			uint32* RemappedChunkIndex = ChunkIndexRemap.Find(OriginalChunkIndex);
			if (RemappedChunkIndex == nullptr)
			{
				const FGaussianSplatMobileChunk& SourceChunk = Asset.Chunks[OriginalChunkIndex];
				const uint32 NewChunkIndex = static_cast<uint32>(Data->Chunks.Num());
				ChunkIndexRemap.Add(OriginalChunkIndex, NewChunkIndex);
				RemappedChunkIndex = ChunkIndexRemap.Find(OriginalChunkIndex);

				FMobileGSGpuChunkInfo& ChunkInfo = Data->Chunks.AddDefaulted_GetRef();
				ChunkInfo.OriginRadius = FVector4f(
					static_cast<float>(SourceChunk.Bounds.Origin.X),
					static_cast<float>(SourceChunk.Bounds.Origin.Y),
					static_cast<float>(SourceChunk.Bounds.Origin.Z),
					static_cast<float>(SourceChunk.Bounds.SphereRadius));
				ChunkInfo.ExtentPage = FVector4f(
					static_cast<float>(SourceChunk.Bounds.BoxExtent.X),
					static_cast<float>(SourceChunk.Bounds.BoxExtent.Y),
					static_cast<float>(SourceChunk.Bounds.BoxExtent.Z),
					static_cast<float>(SourceChunk.PageIndex));
			}

			const int32 SourceByteOffset = OriginalSplatIndex * Asset.PackedSplatStrideBytes;
			if (!Asset.PackedSplatData.IsValidIndex(SourceByteOffset + Asset.PackedSplatStrideBytes - 1))
			{
				continue;
			}

			const int32 LocalSplatIndex = Data->SourceSplatCount++;
			const int32 SourceWordOffset = SourceByteOffset / static_cast<int32>(sizeof(uint32));
			for (int32 WordIndex = 0; WordIndex < Data->PackedSplatStrideWords; ++WordIndex)
			{
				const int32 PackedWordIndex = SourceWordOffset + WordIndex;
				uint32 Word = 0;
				if (reinterpret_cast<const uint32*>(Asset.PackedSplatData.GetData()) != nullptr && PackedWordIndex >= 0)
				{
					FMemory::Memcpy(&Word, Asset.PackedSplatData.GetData() + SourceByteOffset + WordIndex * static_cast<int32>(sizeof(uint32)), sizeof(uint32));
				}
				Data->PackedSplatWords.Add(Word);
			}

			Data->VisibleSplatIndices.Add(static_cast<uint32>(LocalSplatIndex));
			Data->SplatChunkIndices.Add(RemappedChunkIndex != nullptr ? *RemappedChunkIndex : 0u);

			const FGaussianSplatMobileChunk& SourceChunk = Asset.Chunks[OriginalChunkIndex];
			const FVector ChunkCenter = FVector(SourceChunk.Bounds.Origin);
			const FVector ChunkExtent = FVector(SourceChunk.Bounds.BoxExtent).ComponentMax(FVector(0.001));
			const FVector NormalizedPosition(
				static_cast<double>(ReadUInt16LE(Asset.PackedSplatData, SourceByteOffset + 0)) / 65535.0,
				static_cast<double>(ReadUInt16LE(Asset.PackedSplatData, SourceByteOffset + 2)) / 65535.0,
				static_cast<double>(ReadUInt16LE(Asset.PackedSplatData, SourceByteOffset + 4)) / 65535.0);
			FVector CenterLocal = ChunkCenter + ((NormalizedPosition * 2.0) - FVector(1.0)) * ChunkExtent - CenterOffset;
			if (!Asset.bSourceCoordinatesConvertedToUnreal)
			{
				CenterLocal = FVector(CenterLocal.Z, CenterLocal.X, -CenterLocal.Y);
			}
			Data->SplatLocalCenters.Add(FVector3f(CenterLocal));
		}

		Data->VisibleSplatCount = Data->VisibleSplatIndices.Num();
		Data->SourceSplatCount = Data->VisibleSplatCount;
		return Data;
	}

	static FString BuildSummaryText(const UGaussianSplatMobileAsset& Asset, const FSelectionResult& Selection, int32 DrawSplats)
	{
		return FString::Printf(
			TEXT("MobileGS Run Summary\n")
			TEXT("Asset=%s\n")
			TEXT("SourceSplats=%lld\n")
			TEXT("MobileSplats=%lld\n")
			TEXT("Pages=%d\n")
			TEXT("Chunks=%d\n")
			TEXT("SelectedPages=%d\n")
			TEXT("SelectedChunks=%d\n")
			TEXT("CandidatePages=%d\n")
			TEXT("CandidateChunks=%d\n")
			TEXT("CulledChunks=%d\n")
			TEXT("CameraChunkMode=%d\n")
			TEXT("CameraChunkRadius=%.1f\n")
			TEXT("CameraRadiusRejectedChunks=%d\n")
			TEXT("ScreenErrorRejectedChunks=%d\n")
			TEXT("ResidentBudgetRejectedChunks=%d\n")
			TEXT("ResidentOverBudgetPages=%d\n")
			TEXT("VisibleBudgetRejectedChunks=%d\n")
			TEXT("VisibleSplats=%d\n")
			TEXT("DrawSplats=%d\n")
			TEXT("AlphaRejected=%d\n")
			TEXT("NeedleRejected=%d\n")
			TEXT("BorderlineNeedles=%d\n")
			TEXT("OverdrawRejected=%d\n")
			TEXT("BudgetRejectedSplats=%d\n")
			TEXT("SelectionMs=%.3f\n")
			TEXT("TransformMs=%.3f\n")
			TEXT("OverdrawProxy=%.1f\n")
			TEXT("SourceBytes=%lld\n")
			TEXT("ResidentBudgetBytes=%lld\n")
			TEXT("ResidentPageBytes=%lld\n")
			TEXT("TransientBytes=%lld\n")
			TEXT("UploadBytes=%lld\n")
			TEXT("PersistentVertexBytes=%lld\n")
			TEXT("PackedPayloadBytes=%lld\n")
			TEXT("CompactPayloadBytes=%d\n")
			TEXT("DecodedDebugPayloadBytes=%lld\n")
			TEXT("PackedSplatStrideBytes=%d\n")
			TEXT("QuantizationBits=%d\n")
			TEXT("PackedRadiusScale=%.3f\n")
			TEXT("PayloadFormat=%d\n")
			TEXT("HasCompactPayload=%d\n")
			TEXT("SourceHasRotation=%d\n")
			TEXT("SourceCoordinatesConvertedToUnreal=%d\n")
			TEXT("QualityProfile=%d\n")
			TEXT("DeviceTier=%d\n")
			TEXT("RenderBackend=%d\n")
			TEXT("SortMode=%d\n")
			TEXT("SortPolicy=%d\n")
			TEXT("MaxProjectedRadius=%.3f\n")
			TEXT("MinAlpha=%.6f\n")
			TEXT("MinContribution=%.3f\n")
			TEXT("MinPixelRadius=%.3f\n")
			TEXT("SplatScale=%.3f\n")
			TEXT("ReferenceParityMode=%d\n")
			TEXT("MaxOverdrawProxy=%.1f\n")
			TEXT("TransformPath=%d\n")
			TEXT("SelectionHighestScore=%.3f\n")
			TEXT("SelectionLowestScore=%.3f\n"),
			*Asset.GetName(),
			Asset.SourceSplatCount,
			Asset.MobileSplatCount,
			Asset.Pages.Num(),
			Asset.Chunks.Num(),
			Selection.SelectedPages,
			Selection.SelectedChunks,
			Selection.CandidatePages,
			Selection.CandidateChunks,
			Selection.CulledChunks,
			Selection.CameraChunkMode,
			Selection.CameraChunkRadius,
			Selection.CameraRadiusRejectedChunks,
			Selection.ScreenErrorRejectedChunks,
			Selection.ResidentBudgetRejectedChunks,
			Selection.ResidentOverBudgetPages,
			Selection.VisibleBudgetRejectedChunks,
			Selection.VisibleSplatIndices.Num(),
			DrawSplats,
			Selection.AlphaRejected,
			Selection.NeedleRejected,
			Selection.BorderlineNeedles,
			Selection.OverdrawRejected,
			Selection.BudgetRejectedSplats,
			Selection.SelectionMs,
			Selection.TransformMs,
			Selection.OverdrawProxy,
			Selection.SourceBytes,
			Selection.ResidentBudgetBytes,
			Selection.ResidentPageBytes,
			Selection.TransientBytes,
			Selection.UploadBytes,
			Selection.PersistentVertexBytes,
			Asset.GetEstimatedPackedPayloadBytes(),
			Asset.PackedSplatData.Num(),
			Asset.DecodedDebugPayloadBytes,
			Asset.PackedSplatStrideBytes,
			Asset.QuantizationBits,
			Asset.PackedRadiusScale,
			static_cast<int32>(Asset.PayloadFormat),
			Asset.HasCompactPayload() ? 1 : 0,
			Asset.bSourceHasRotation ? 1 : 0,
			Asset.bSourceCoordinatesConvertedToUnreal ? 1 : 0,
			MobileGS_GetQualityProfile(),
			MobileGS_GetDeviceTier(),
			MobileGS_GetRenderBackend(),
			MobileGS_GetSortMode(),
			MobileGS_GetSortPolicy(),
			MobileGS_GetMaxProjectedRadius(),
			MobileGS_GetMinAlpha(),
			MobileGS_GetMinContribution(),
			MobileGS_GetMinPixelRadius(),
			MobileGS_GetSplatScale(),
			MobileGS_GetReferenceParityMode(),
			MobileGS_GetMaxOverdrawProxy(),
			MobileGS_GetTransformPath(),
			Selection.HighestSelectedScore,
			Selection.LowestSelectedScore);
	}
}

UMobileGaussianSplattingComponent::UMobileGaussianSplattingComponent()
{
	PrimaryComponentTick.bCanEverTick = true;
	PrimaryComponentTick.bStartWithTickEnabled = true;
	PrimaryComponentTick.TickInterval = 0.25f;
	bAutoActivate = true;
	SetCollisionEnabled(ECollisionEnabled::NoCollision);
	SplatMaterial = ResolveMobileGSSplatMaterial(nullptr);

#if PLATFORM_ANDROID
	__android_log_print(ANDROID_LOG_INFO, "MobileGS", "MGS-CMP-000 Component constructor");
#endif
}

void UMobileGaussianSplattingComponent::SetMobileSplatAsset(UGaussianSplatMobileAsset* InAsset)
{
	MobileSplatAsset = InAsset;
	bHasLastCameraChunkSelectionWorldPosition = false;
	MarkRenderStateDirty();

	if (FMobileGaussianSplattingRuntimeModule* Module = FMobileGaussianSplattingRuntimeModule::Get())
	{
		const FString AssetName = InAsset ? InAsset->GetName() : TEXT("None");
		Module->RecordEvent(TEXT("MGS-AST-020"), TEXT("Asset"), FString::Printf(TEXT("Component asset assigned Asset=%s"), *AssetName));
	}
}

bool UMobileGaussianSplattingComponent::TryGetCameraChunkView(FVector& OutCameraWorld, FVector& OutCameraLocal, FVector& OutCameraForwardLocal) const
{
	const UWorld* World = GetWorld();
	if (World == nullptr)
	{
		return false;
	}

	const APlayerController* PlayerController = World->GetFirstPlayerController();
	if (PlayerController == nullptr)
	{
		return false;
	}

	FRotator ViewRotation = FRotator::ZeroRotator;
	PlayerController->GetPlayerViewPoint(OutCameraWorld, ViewRotation);
	OutCameraLocal = GetComponentTransform().InverseTransformPositionNoScale(OutCameraWorld);
	OutCameraForwardLocal = GetComponentTransform().InverseTransformVectorNoScale(ViewRotation.Vector()).GetSafeNormal();
	if (OutCameraForwardLocal.IsNearlyZero())
	{
		OutCameraForwardLocal = FVector::ForwardVector;
	}
	return true;
}

void UMobileGaussianSplattingComponent::TickComponent(float DeltaTime, ELevelTick TickType, FActorComponentTickFunction* ThisTickFunction)
{
	Super::TickComponent(DeltaTime, TickType, ThisTickFunction);

	PrimaryComponentTick.TickInterval = MobileGS_GetCameraChunkTickInterval();
	if (MobileGS_GetCameraChunkMode() == 0 || MobileGS_GetRenderBackend() != 1 || !HasValidMobileSplatAsset())
	{
		return;
	}

	FVector CameraWorld = FVector::ZeroVector;
	FVector CameraLocal = FVector::ZeroVector;
	FVector CameraForwardLocal = FVector::ForwardVector;
	if (!TryGetCameraChunkView(CameraWorld, CameraLocal, CameraForwardLocal))
	{
		return;
	}

	const float MoveThreshold = MobileGS_GetCameraChunkMoveThreshold();
	if (!bHasLastCameraChunkSelectionWorldPosition || FVector::Dist(CameraWorld, LastCameraChunkSelectionWorldPosition) >= MoveThreshold)
	{
		LastCameraChunkSelectionWorldPosition = CameraWorld;
		bHasLastCameraChunkSelectionWorldPosition = true;
		MarkRenderStateDirty();
		if (FMobileGaussianSplattingRuntimeModule* Module = FMobileGaussianSplattingRuntimeModule::Get())
		{
			Module->RecordEvent(TEXT("MGS-CHK-010"), TEXT("Selection"), FString::Printf(TEXT("Camera chunk refresh CameraWorld=%s MoveThreshold=%.1f Radius=%.1f"),
				*CameraWorld.ToCompactString(),
				MoveThreshold,
				MobileGS_GetCameraChunkRadius()));
		}
	}
}

bool UMobileGaussianSplattingComponent::HasValidMobileSplatAsset() const
{
	return MobileSplatAsset != nullptr && MobileSplatAsset->HasRuntimePayload();
}

int32 UMobileGaussianSplattingComponent::GetRuntimeSplatCountEstimate() const
{
	if (HasValidMobileSplatAsset())
	{
		return static_cast<int32>(FMath::Min<int64>(MobileSplatAsset->MobileSplatCount, MAX_int32));
	}

	return bGenerateDebugSplatsWhenNoAsset ? FMath::Max(1, DebugSplatCount) : 0;
}

void UMobileGaussianSplattingComponent::OnRegister()
{
	Super::OnRegister();

	if (SplatMaterial == nullptr)
	{
		SplatMaterial = ResolveMobileGSSplatMaterial(nullptr);
	}
	else
	{
		SplatMaterial = ResolveMobileGSSplatMaterial(SplatMaterial);
	}

	if (!MobileGS_GetTestAssetPath().IsEmpty())
	{
		if (UGaussianSplatMobileAsset* LoadedAsset = Cast<UGaussianSplatMobileAsset>(StaticLoadObject(UGaussianSplatMobileAsset::StaticClass(), nullptr, *MobileGS_GetTestAssetPath())))
		{
			MobileSplatAsset = LoadedAsset;
			if (FMobileGaussianSplattingRuntimeModule* Module = FMobileGaussianSplattingRuntimeModule::Get())
			{
				Module->RecordEvent(TEXT("MGS-AST-030"), TEXT("Asset"), FString::Printf(TEXT("Test asset loaded Asset=%s Splats=%lld Pages=%d Chunks=%d Forced=%d"),
					*LoadedAsset->GetName(),
					LoadedAsset->MobileSplatCount,
					LoadedAsset->Pages.Num(),
					LoadedAsset->Chunks.Num(),
					1));
			}
		}
		else if (FMobileGaussianSplattingRuntimeModule* Module = FMobileGaussianSplattingRuntimeModule::Get())
		{
			Module->RecordEvent(TEXT("MGS-AST-930"), TEXT("Asset"), FString::Printf(TEXT("Test asset auto-load failed Path=%s"), *MobileGS_GetTestAssetPath()));
		}
	}

	if (FMobileGaussianSplattingRuntimeModule* Module = FMobileGaussianSplattingRuntimeModule::Get())
	{
		Module->RecordEvent(TEXT("MGS-CMP-010"), TEXT("Component"), FString::Printf(TEXT("Component registered HasAsset=%d RenderEnabled=%d RuntimeSplats=%d CenterAsset=%d HasMaterial=%d"),
			HasValidMobileSplatAsset() ? 1 : 0,
			bRenderEnabled ? 1 : 0,
			GetRuntimeSplatCountEstimate(),
			bCenterAssetAtComponentOrigin ? 1 : 0,
			SplatMaterial != nullptr ? 1 : 0));
		Module->RecordEvent(TEXT("MGS-MAT-100"), TEXT("Material"), FString::Printf(TEXT("SplatMaterial=%s GaussianMaterial=%d"),
			SplatMaterial != nullptr ? *SplatMaterial->GetPathName() : TEXT("None"),
			SplatMaterial != nullptr && SplatMaterial->GetPathName().Contains(TEXT("/MobileGaussianSplatting/Materials/M_MobileGSGaussian")) ? 1 : 0));
	}

#if PLATFORM_ANDROID
	__android_log_print(ANDROID_LOG_INFO, "MobileGS", "MGS-CMP-010 Component registered HasAsset=%d RenderEnabled=%d", HasValidMobileSplatAsset() ? 1 : 0, bRenderEnabled ? 1 : 0);
#endif

	if (MobileSplatAsset != nullptr)
	{
		UE_LOG(LogMobileGSAsset, Log, TEXT("MGS-AST-010 Component registered Asset=%s SourceSplats=%lld MobileSplats=%lld Pages=%d Chunks=%d"),
			*MobileSplatAsset->GetName(),
			MobileSplatAsset->SourceSplatCount,
			MobileSplatAsset->MobileSplatCount,
			MobileSplatAsset->Pages.Num(),
			MobileSplatAsset->Chunks.Num());
		if (FMobileGaussianSplattingRuntimeModule* Module = FMobileGaussianSplattingRuntimeModule::Get())
		{
			Module->RecordEvent(TEXT("MGS-AST-040"), TEXT("Asset"), FString::Printf(TEXT("PayloadFormat=%d CompactBytes=%d PackedBytes=%lld Stride=%d HasCompact=%d HasRotation=%d SourceCoordsConverted=%d LegacyRuntimeConvert=%d DecodedDebugBytes=%lld"),
				static_cast<int32>(MobileSplatAsset->PayloadFormat),
				MobileSplatAsset->PackedSplatData.Num(),
				MobileSplatAsset->GetEstimatedPackedPayloadBytes(),
				MobileSplatAsset->PackedSplatStrideBytes,
				MobileSplatAsset->HasCompactPayload() ? 1 : 0,
				MobileSplatAsset->bSourceHasRotation ? 1 : 0,
				MobileSplatAsset->bSourceCoordinatesConvertedToUnreal ? 1 : 0,
				MobileSplatAsset->bSourceCoordinatesConvertedToUnreal ? 0 : 1,
				MobileSplatAsset->DecodedDebugPayloadBytes));
		}
	}
	else
	{
		UE_LOG(LogMobileGSAsset, Verbose, TEXT("MGS-AST-011 Component registered without asset"));
	}
}

FPrimitiveSceneProxy* UMobileGaussianSplattingComponent::CreateSceneProxy()
{
	if (!bRenderEnabled || !MobileGS_IsEnabled())
	{
		if (FMobileGaussianSplattingRuntimeModule* Module = FMobileGaussianSplattingRuntimeModule::Get())
		{
			Module->RecordEvent(TEXT("MGS-RND-050"), TEXT("Render"), FString::Printf(TEXT("Render proxy skipped Enabled=%d RuntimeEnabled=%d"),
				bRenderEnabled ? 1 : 0,
				MobileGS_IsEnabled() ? 1 : 0));
		}
		return nullptr;
	}

	const int32 RuntimeSplats = GetRuntimeSplatCountEstimate();
	if (RuntimeSplats <= 0)
	{
		if (FMobileGaussianSplattingRuntimeModule* Module = FMobileGaussianSplattingRuntimeModule::Get())
		{
			Module->RecordEvent(TEXT("MGS-RND-051"), TEXT("Render"), TEXT("Render proxy skipped Reason=NoSplats"));
		}
		return nullptr;
	}

	TArray<FMobileGaussianSplattingSceneProxy::FPreviewSplat> PreviewSplats;
	TSharedPtr<FMobileGSGpuProxyData, ESPMode::ThreadSafe> GpuProxyData;
	FSelectionResult Selection;
	if (HasValidMobileSplatAsset())
	{
		FSelectionView SelectionView;
		FVector CameraWorld = FVector::ZeroVector;
		if (TryGetCameraChunkView(CameraWorld, SelectionView.CameraLocal, SelectionView.CameraForwardLocal))
		{
			SelectionView.bHasCamera = true;
		}

		Selection = SelectVisibleSplats(*MobileSplatAsset, GetEffectivePreviewSplatDrawLimit(PreviewSplatDrawLimit), SelectionView, bCenterAssetAtComponentOrigin);
		if (MobileGS_GetRenderBackend() == 1)
		{
			const double GpuStartSeconds = FPlatformTime::Seconds();
			GpuProxyData = BuildGpuProxyDataFromSelection(*MobileSplatAsset, Selection, GetComponentToWorld().ToMatrixWithScale(), bCenterAssetAtComponentOrigin);
			Selection.TransformMs = (FPlatformTime::Seconds() - GpuStartSeconds) * 1000.0;
			Selection.TransientBytes = 0;
			Selection.PersistentVertexBytes = 0;
			Selection.UploadBytes = GpuProxyData.IsValid() ? GpuProxyData->GetGpuUploadBytes() : 0;
		}
		else
		{
			PreviewSplats = BuildAssetPreviewSplatsFromSelection(*MobileSplatAsset, Selection, bCenterAssetAtComponentOrigin);
		}
		if (MobileGS_GetRenderBackend() == 0)
		{
			constexpr int32 EstimatedPersistentVertexStride = 32;
			Selection.PersistentVertexBytes = static_cast<int64>(PreviewSplats.Num()) * 6 * EstimatedPersistentVertexStride;
			Selection.UploadBytes = Selection.PersistentVertexBytes;
			Selection.TransientBytes = 0;
		}
	}
	else
	{
		PreviewSplats = BuildDebugSplatCloud(FMath::Min(RuntimeSplats, 4096), DebugCloudRadius, DebugSplatColor, DebugSplatPointSize);
	}

	if (FMobileGaussianSplattingRuntimeModule* Module = FMobileGaussianSplattingRuntimeModule::Get())
	{
		if (HasValidMobileSplatAsset())
		{
			Module->RecordEvent(TEXT("MGS-POL-100"), TEXT("Policy"), Module->BuildPolicySummary());
			Module->RecordEvent(TEXT("MGS-LEV-100"), TEXT("Levers"), FString::Printf(TEXT("MaxProjectedRadius=%.2f MinAlpha=%.5f MinContribution=%.3f MinPixelRadius=%.3f SplatScale=%.3f MaxOverdrawProxy=%.1f SortPolicy=%d"),
				MobileGS_GetMaxProjectedRadius(),
				MobileGS_GetMinAlpha(),
				MobileGS_GetMinContribution(),
				MobileGS_GetMinPixelRadius(),
				MobileGS_GetSplatScale(),
				MobileGS_GetMaxOverdrawProxy(),
				MobileGS_GetSortPolicy()));
			Module->RecordEvent(TEXT("MGS-SEL-100"), TEXT("Selection"), FString::Printf(TEXT("ChunksSelected=%d PagesResident=%d CandidateChunks=%d CandidatePages=%d VisibleSplats=%d CulledChunks=%d CameraRadiusRejected=%d ScreenRejected=%d ResidentRejected=%d ResidentOverBudgetPages=%d VisibleRejected=%d AlphaRejected=%d NeedleRejected=%d BorderlineNeedles=%d OverdrawRejected=%d SelectionMs=%.3f SortMode=%d DeviceTier=%d"),
				Selection.SelectedChunks,
				Selection.SelectedPages,
				Selection.CandidateChunks,
				Selection.CandidatePages,
				Selection.VisibleSplatIndices.Num(),
				Selection.CulledChunks,
				Selection.CameraRadiusRejectedChunks,
				Selection.ScreenErrorRejectedChunks,
				Selection.ResidentBudgetRejectedChunks,
				Selection.ResidentOverBudgetPages,
				Selection.VisibleBudgetRejectedChunks,
				Selection.AlphaRejected,
				Selection.NeedleRejected,
				Selection.BorderlineNeedles,
				Selection.OverdrawRejected,
				Selection.SelectionMs,
				MobileGS_GetSortMode(),
				MobileGS_GetDeviceTier()));
			Module->RecordEvent(TEXT("MGS-CHK-100"), TEXT("Selection"), FString::Printf(TEXT("CameraChunkMode=%d CameraChunkRadius=%.1f CameraRejectedChunks=%d CandidateChunks=%d SelectedChunks=%d VisibleSplats=%d"),
				Selection.CameraChunkMode,
				Selection.CameraChunkRadius,
				Selection.CameraRadiusRejectedChunks,
				Selection.CandidateChunks,
				Selection.SelectedChunks,
				Selection.VisibleSplatIndices.Num()));
			Module->RecordEvent(TEXT("MGS-FLT-100"), TEXT("Filter"), FString::Printf(TEXT("NeedlePolicy=EffectiveRankCull NeedleRankCull=1.040 BorderlineRank=1.080 NeedleRejected=%d BorderlineNeedles=%d AlphaRejected=%d OverdrawRejected=%d VisibleSplats=%d"),
				Selection.NeedleRejected,
				Selection.BorderlineNeedles,
				Selection.AlphaRejected,
				Selection.OverdrawRejected,
				Selection.VisibleSplatIndices.Num()));
			Module->RecordEvent(TEXT("MGS-LOD-100"), TEXT("Selection"), FString::Printf(TEXT("BudgetPolicy=ChunkLOD ResidentBudgetBytes=%lld ResidentPageBytes=%lld VisibleBudget=%d MaxOverdrawProxy=%.1f OverdrawProxy=%.1f BudgetRejectedSplats=%d AlphaRejected=%d HighestScore=%.3f LowestScore=%.3f"),
				Selection.ResidentBudgetBytes,
				Selection.ResidentPageBytes,
				GetEffectivePreviewSplatDrawLimit(PreviewSplatDrawLimit),
				MobileGS_GetMaxOverdrawProxy(),
				Selection.OverdrawProxy,
				Selection.BudgetRejectedSplats,
				Selection.AlphaRejected,
				Selection.HighestSelectedScore,
				Selection.LowestSelectedScore));
			Module->RecordEvent(TEXT("MGS-MEM-100"), TEXT("Memory"), FString::Printf(TEXT("SourceBytes=%lld ResidentBudgetBytes=%lld ResidentPageBytes=%lld TransientBytes=%lld UploadBytes=%lld PersistentVertexBytes=%lld PackedStride=%d CompactBytes=%d DecodedDebugBytes=%lld HasCompact=%d OverdrawProxy=%.1f TransformPath=%d TransformMs=%.3f"),
				Selection.SourceBytes,
				Selection.ResidentBudgetBytes,
				Selection.ResidentPageBytes,
				Selection.TransientBytes,
				Selection.UploadBytes,
				Selection.PersistentVertexBytes,
				MobileSplatAsset->PackedSplatStrideBytes,
				MobileSplatAsset->PackedSplatData.Num(),
				MobileSplatAsset->DecodedDebugPayloadBytes,
				MobileSplatAsset->HasCompactPayload() ? 1 : 0,
				Selection.OverdrawProxy,
				MobileGS_GetTransformPath(),
				Selection.TransformMs));
			Module->RecordRunSummary(BuildSummaryText(*MobileSplatAsset, Selection, MobileGS_GetRenderBackend() == 1 ? Selection.VisibleSplatIndices.Num() : PreviewSplats.Num()));
		}

		const int32 DrawSplatCount = MobileGS_GetRenderBackend() == 1 ? Selection.VisibleSplatIndices.Num() : PreviewSplats.Num();
		Module->RecordEvent(TEXT("MGS-RND-100"), TEXT("Render"), FString::Printf(TEXT("Render proxy created HasAsset=%d RuntimeSplats=%d DrawSplats=%d"),
			HasValidMobileSplatAsset() ? 1 : 0,
			RuntimeSplats,
			DrawSplatCount));
		Module->RecordEvent(TEXT("MGS-RND-300"), TEXT("Render"), FString::Printf(TEXT("First splat draw submitted Mode=%s Splats=%d"),
			HasValidMobileSplatAsset() ? (MobileGS_GetRenderBackend() == 1 ? TEXT("AssetGpuCompactExpansion") : (MobileGS_GetRenderBackend() == 0 ? TEXT("AssetPersistentBufferBillboard") : TEXT("AssetSixVertexBillboard"))) : TEXT("DebugSixVertexBillboard"),
			DrawSplatCount));
		Module->RecordEvent(TEXT("MGS-RND-310"), TEXT("Render"), FString::Printf(TEXT("GeometryBackend=%s Vertices=%d Triangles=%d Material=%s RenderBackend=%d PersistentVertexBytes=%lld"),
			MobileGS_GetRenderBackend() == 1 ? TEXT("GpuCompactProceduralExpansion") : (MobileGS_GetRenderBackend() == 0 ? TEXT("PersistentLocalVertexBuffer") : TEXT("DynamicMeshBillboard")),
			MobileGS_GetRenderBackend() == 1 ? DrawSplatCount * 4 : DrawSplatCount * 6,
			DrawSplatCount * 2,
			SplatMaterial != nullptr ? *SplatMaterial->GetName() : TEXT("None"),
			MobileGS_GetRenderBackend(),
			Selection.PersistentVertexBytes));
		if (MobileGS_GetRenderBackend() == 1 && GpuProxyData.IsValid())
		{
			Module->RecordEvent(TEXT("MGS-GPU-100"), TEXT("Render"), FString::Printf(TEXT("Compact GPU buffers staged DrawSplats=%d CompactBytes=%lld VisibleIndexBytes=%lld SplatChunkIndexBytes=%lld ChunkBytes=%lld UploadBytes=%lld"),
				GpuProxyData->VisibleSplatCount,
				static_cast<int64>(GpuProxyData->PackedSplatWords.Num()) * sizeof(uint32),
				static_cast<int64>(GpuProxyData->VisibleSplatIndices.Num()) * sizeof(uint32),
				static_cast<int64>(GpuProxyData->SplatChunkIndices.Num()) * sizeof(uint32),
				static_cast<int64>(GpuProxyData->Chunks.Num()) * sizeof(FMobileGSGpuChunkInfo),
				GpuProxyData->GetGpuUploadBytes()));
			Module->RecordEvent(TEXT("MGS-GPU-200"), TEXT("Render"), FString::Printf(TEXT("DirectExpansionDraw VisibleSplats=%d Instances=%d QuadVertices=4 PackedStrideWords=%d"),
				GpuProxyData->VisibleSplatCount,
				GpuProxyData->VisibleSplatCount,
				GpuProxyData->PackedSplatStrideWords));
		}
		else if (MobileGS_GetRenderBackend() == 0)
		{
			Module->RecordEvent(TEXT("MGS-RHI-100"), TEXT("Render"), FString::Printf(TEXT("Persistent buffers staged DrawSplats=%d VertexBytes=%lld PackedBytes=%lld CompactSource=1"),
				PreviewSplats.Num(),
				Selection.PersistentVertexBytes,
				HasValidMobileSplatAsset() ? MobileSplatAsset->GetEstimatedPackedPayloadBytes() : 0));
		}
		if (HasValidMobileSplatAsset())
		{
			Module->RecordEvent(TEXT("MGS-RND-320"), TEXT("Render"), FString::Printf(TEXT("AssetBoundsOrigin=%s AssetBoundsRadius=%.2f CenterAsset=%d FirstDrawLocal=%s"),
				*MobileSplatAsset->AssetBounds.Origin.ToString(),
				MobileSplatAsset->AssetBounds.SphereRadius,
				bCenterAssetAtComponentOrigin ? 1 : 0,
				PreviewSplats.Num() > 0 ? *PreviewSplats[0].Position.ToString() : TEXT("GpuPath")));
		}
	}

	return new FMobileGaussianSplattingSceneProxy(this, MoveTemp(PreviewSplats), GpuProxyData);
}

FBoxSphereBounds UMobileGaussianSplattingComponent::CalcBounds(const FTransform& LocalToWorld) const
{
	if (HasValidMobileSplatAsset())
	{
		if (bCenterAssetAtComponentOrigin)
		{
			const FBoxSphereBounds CenteredBounds(FVector::ZeroVector, MobileSplatAsset->AssetBounds.BoxExtent, MobileSplatAsset->AssetBounds.SphereRadius);
			return CenteredBounds.TransformBy(LocalToWorld);
		}

		return MobileSplatAsset->AssetBounds.TransformBy(LocalToWorld);
	}

	const float Radius = FMath::Max(1.0f, DebugCloudRadius);
	return FBoxSphereBounds(FSphere(FVector::ZeroVector, Radius)).TransformBy(LocalToWorld);
}
