#include "MobileGaussianSplattingPlyFactory.h"

#include "GaussianSplatMobileAsset.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

namespace MobileGSPly
{
	static constexpr float SH0 = 0.28209479177387814f;
	static constexpr int32 MobileAssetVersion = 4;
	static constexpr int32 QuantizationBits = 16;
	static constexpr int32 PackedSplatStrideBytes = 24;
	static constexpr int32 SplatsPerPage = 65536;
	static constexpr int32 SplatsPerChunk = 512;

	struct FProperty
	{
		FString Type;
		FString Name;
	};

	struct FHeader
	{
		bool bBinaryLittleEndian = false;
		int32 VertexCount = 0;
		int32 DataOffset = 0;
		TArray<FProperty> Properties;
	};

	static bool ReadFloat(const TArray64<uint8>& Bytes, int64 Offset, float& OutValue)
	{
		if (Offset < 0 || Offset + static_cast<int64>(sizeof(float)) > Bytes.Num())
		{
			return false;
		}

		FMemory::Memcpy(&OutValue, Bytes.GetData() + Offset, sizeof(float));
		return true;
	}

	static void WriteUInt16LE(TArray<uint8>& Payload, int32 Offset, uint16 Value)
	{
		Payload[Offset] = static_cast<uint8>(Value & 0xff);
		Payload[Offset + 1] = static_cast<uint8>((Value >> 8) & 0xff);
	}

	static uint16 QuantizeToUInt16(double Normalized)
	{
		return static_cast<uint16>(FMath::Clamp(FMath::RoundToInt(Normalized * 65535.0), 0, 65535));
	}

	static uint8 QuantizeSignedUnit(float Value)
	{
		const float Normalized = FMath::Clamp(Value * 0.5f + 0.5f, 0.0f, 1.0f);
		return static_cast<uint8>(FMath::RoundToInt(Normalized * 255.0f));
	}

	static float Sigmoid(float Value)
	{
		return 1.0f / (1.0f + FMath::Exp(-Value));
	}

	static uint8 ToColorChannel(float DcValue)
	{
		const float Linear = FMath::Clamp(0.5f + SH0 * DcValue, 0.0f, 1.0f);
		return static_cast<uint8>(FMath::RoundToInt(Linear * 255.0f));
	}

	static FVector4f NormalizeQuaternionOrIdentity(float X, float Y, float Z, float W)
	{
		const FVector4f Quat(X, Y, Z, W);
		const float Length = FMath::Sqrt(X * X + Y * Y + Z * Z + W * W);
		if (Length <= UE_KINDA_SMALL_NUMBER)
		{
			return FVector4f(0.0f, 0.0f, 0.0f, 1.0f);
		}

		return Quat / Length;
	}

	static void WritePackedSplat(
		TArray<uint8>& Payload,
		int32 SplatIndex,
		const FGaussianSplatMobilePackedSplat& Splat,
		const FVector& ChunkCenter,
		const FVector& ChunkExtent,
		float MaxRadiusForQuantization)
	{
		const int32 Offset = SplatIndex * PackedSplatStrideBytes;
		const FVector Normalized = ((FVector(Splat.Position) - ChunkCenter) / ChunkExtent + FVector(1.0)) * 0.5;
		const FVector3f RadiusNormalized(
			FMath::Clamp(Splat.ChunkRelativeRadii.X / MaxRadiusForQuantization, 0.0f, 1.0f),
			FMath::Clamp(Splat.ChunkRelativeRadii.Y / MaxRadiusForQuantization, 0.0f, 1.0f),
			FMath::Clamp(Splat.ChunkRelativeRadii.Z / MaxRadiusForQuantization, 0.0f, 1.0f));

		WriteUInt16LE(Payload, Offset + 0, QuantizeToUInt16(Normalized.X));
		WriteUInt16LE(Payload, Offset + 2, QuantizeToUInt16(Normalized.Y));
		WriteUInt16LE(Payload, Offset + 4, QuantizeToUInt16(Normalized.Z));
		WriteUInt16LE(Payload, Offset + 6, QuantizeToUInt16(RadiusNormalized.X));
		WriteUInt16LE(Payload, Offset + 8, QuantizeToUInt16(RadiusNormalized.Y));
		WriteUInt16LE(Payload, Offset + 10, QuantizeToUInt16(RadiusNormalized.Z));

		Payload[Offset + 12] = Splat.Color.R;
		Payload[Offset + 13] = Splat.Color.G;
		Payload[Offset + 14] = Splat.Color.B;
		Payload[Offset + 15] = Splat.Color.A;
		Payload[Offset + 16] = QuantizeSignedUnit(Splat.Rotation.X);
		Payload[Offset + 17] = QuantizeSignedUnit(Splat.Rotation.Y);
		Payload[Offset + 18] = QuantizeSignedUnit(Splat.Rotation.Z);
		Payload[Offset + 19] = QuantizeSignedUnit(Splat.Rotation.W);

		// Bytes 20-23 are reserved for a future per-splat flags/depth-bucket field.
		WriteUInt16LE(Payload, Offset + 20, 0);
		WriteUInt16LE(Payload, Offset + 22, 0);
	}

	static bool ParseHeader(const TArray64<uint8>& Bytes, FHeader& OutHeader, FString& OutError)
	{
		const FTCHARToUTF8 EndHeaderUtf8(TEXT("end_header\n"));
		const ANSICHAR* EndHeader = EndHeaderUtf8.Get();
		const int32 EndHeaderLen = EndHeaderUtf8.Length();

		int32 HeaderEnd = INDEX_NONE;
		for (int64 Index = 0; Index <= Bytes.Num() - EndHeaderLen; ++Index)
		{
			if (FMemory::Memcmp(Bytes.GetData() + Index, EndHeader, EndHeaderLen) == 0)
			{
				HeaderEnd = static_cast<int32>(Index + EndHeaderLen);
				break;
			}
		}

		if (HeaderEnd == INDEX_NONE)
		{
			OutError = TEXT("Missing end_header marker");
			return false;
		}

		FUTF8ToTCHAR HeaderUtf8(reinterpret_cast<const ANSICHAR*>(Bytes.GetData()), HeaderEnd);
		FString HeaderText(HeaderUtf8.Length(), HeaderUtf8.Get());

		TArray<FString> Lines;
		HeaderText.ParseIntoArrayLines(Lines, true);

		bool bInVertexElement = false;
		for (const FString& Line : Lines)
		{
			TArray<FString> Parts;
			Line.ParseIntoArrayWS(Parts);
			if (Parts.Num() == 0)
			{
				continue;
			}

			if (Parts[0] == TEXT("format"))
			{
				OutHeader.bBinaryLittleEndian = Parts.Num() >= 2 && Parts[1] == TEXT("binary_little_endian");
			}
			else if (Parts[0] == TEXT("element"))
			{
				bInVertexElement = Parts.Num() >= 3 && Parts[1] == TEXT("vertex");
				if (bInVertexElement)
				{
					OutHeader.VertexCount = FCString::Atoi(*Parts[2]);
				}
			}
			else if (bInVertexElement && Parts[0] == TEXT("property") && Parts.Num() >= 3)
			{
				OutHeader.Properties.Add({ Parts[1], Parts[2] });
			}
		}

		OutHeader.DataOffset = HeaderEnd;

		if (!OutHeader.bBinaryLittleEndian)
		{
			OutError = TEXT("Only binary_little_endian PLY is supported in this Phase 2 importer");
			return false;
		}

		if (OutHeader.VertexCount <= 0 || OutHeader.Properties.Num() == 0)
		{
			OutError = TEXT("PLY has no vertex payload");
			return false;
		}

		for (const FProperty& Property : OutHeader.Properties)
		{
			if (Property.Type != TEXT("float"))
			{
				OutError = FString::Printf(TEXT("Only float vertex properties are supported, found %s %s"), *Property.Type, *Property.Name);
				return false;
			}
		}

		const int64 RequiredBytes = static_cast<int64>(OutHeader.DataOffset) + static_cast<int64>(OutHeader.VertexCount) * OutHeader.Properties.Num() * sizeof(float);
		if (RequiredBytes > Bytes.Num())
		{
			OutError = TEXT("PLY ended before the declared vertex payload");
			return false;
		}

		return true;
	}

	static int32 FindProperty(const FHeader& Header, const TCHAR* Name)
	{
		for (int32 Index = 0; Index < Header.Properties.Num(); ++Index)
		{
			if (Header.Properties[Index].Name == Name)
			{
				return Index;
			}
		}

		return INDEX_NONE;
	}
}

UMobileGaussianSplattingPlyFactory::UMobileGaussianSplattingPlyFactory()
{
	Formats.Add(TEXT("ply;Mobile Gaussian Splatting PLY"));
	SupportedClass = UGaussianSplatMobileAsset::StaticClass();
	bCreateNew = false;
	bEditorImport = true;
}

UObject* UMobileGaussianSplattingPlyFactory::FactoryCreateFile(
	UClass* InClass,
	UObject* InParent,
	FName InName,
	EObjectFlags Flags,
	const FString& Filename,
	const TCHAR* Parms,
	FFeedbackContext* Warn,
	bool& bOutOperationCanceled)
{
	bOutOperationCanceled = false;

	TArray64<uint8> Bytes;
	if (!FFileHelper::LoadFileToArray(Bytes, *Filename))
	{
		UE_LOG(LogTemp, Error, TEXT("MGS-IMP-900 Failed to read PLY Filename=%s"), *Filename);
		return nullptr;
	}

	MobileGSPly::FHeader Header;
	FString Error;
	if (!MobileGSPly::ParseHeader(Bytes, Header, Error))
	{
		UE_LOG(LogTemp, Error, TEXT("MGS-IMP-901 Failed to parse PLY Filename=%s Error=%s"), *Filename, *Error);
		return nullptr;
	}

	const int32 XIndex = MobileGSPly::FindProperty(Header, TEXT("x"));
	const int32 YIndex = MobileGSPly::FindProperty(Header, TEXT("y"));
	const int32 ZIndex = MobileGSPly::FindProperty(Header, TEXT("z"));
	const int32 Scale0Index = MobileGSPly::FindProperty(Header, TEXT("scale_0"));
	const int32 Scale1Index = MobileGSPly::FindProperty(Header, TEXT("scale_1"));
	const int32 Scale2Index = MobileGSPly::FindProperty(Header, TEXT("scale_2"));
	const int32 Rot0Index = MobileGSPly::FindProperty(Header, TEXT("rot_0"));
	const int32 Rot1Index = MobileGSPly::FindProperty(Header, TEXT("rot_1"));
	const int32 Rot2Index = MobileGSPly::FindProperty(Header, TEXT("rot_2"));
	const int32 Rot3Index = MobileGSPly::FindProperty(Header, TEXT("rot_3"));
	const int32 RedIndex = MobileGSPly::FindProperty(Header, TEXT("f_dc_0"));
	const int32 GreenIndex = MobileGSPly::FindProperty(Header, TEXT("f_dc_1"));
	const int32 BlueIndex = MobileGSPly::FindProperty(Header, TEXT("f_dc_2"));
	const int32 OpacityIndex = MobileGSPly::FindProperty(Header, TEXT("opacity"));
	const bool bHasRotation = Rot0Index != INDEX_NONE && Rot1Index != INDEX_NONE && Rot2Index != INDEX_NONE && Rot3Index != INDEX_NONE;

	if (XIndex == INDEX_NONE || YIndex == INDEX_NONE || ZIndex == INDEX_NONE)
	{
		UE_LOG(LogTemp, Error, TEXT("MGS-IMP-902 PLY missing x/y/z properties Filename=%s"), *Filename);
		return nullptr;
	}

	UGaussianSplatMobileAsset* Asset = NewObject<UGaussianSplatMobileAsset>(InParent, InClass, InName, Flags);
	Asset->AssetVersion = MobileGSPly::MobileAssetVersion;
	Asset->PayloadFormat = EGaussianSplatMobilePayloadFormat::ChunkRelativeQuatScale24;
	Asset->QuantizationBits = MobileGSPly::QuantizationBits;
	Asset->PackedSplatStrideBytes = MobileGSPly::PackedSplatStrideBytes;
	Asset->PackedPayloadBytes = static_cast<int64>(Header.VertexCount) * Asset->PackedSplatStrideBytes;
	Asset->DecodedDebugPayloadBytes = static_cast<int64>(Header.VertexCount) * sizeof(FGaussianSplatMobilePackedSplat);
	Asset->SourcePath = Filename;
	Asset->SourceSplatCount = Header.VertexCount;
	Asset->MobileSplatCount = Header.VertexCount;
	Asset->SourcePropertyCount = Header.Properties.Num();
	Asset->SourceToUnrealScale = 100.0f;
	Asset->bSourceHasRotation = bHasRotation;
	Asset->bKeepsDecodedDebugSplats = false;
	Asset->Splats.Reset(Header.VertexCount);
	Asset->PackedSplatData.SetNumZeroed(static_cast<int32>(Asset->PackedPayloadBytes));

	FBox Bounds(EForceInit::ForceInit);
	const int32 StrideBytes = Header.Properties.Num() * sizeof(float);

	for (int32 VertexIndex = 0; VertexIndex < Header.VertexCount; ++VertexIndex)
	{
		const int64 VertexOffset = Header.DataOffset + static_cast<int64>(VertexIndex) * StrideBytes;

		float X = 0.0f;
		float Y = 0.0f;
		float Z = 0.0f;
		MobileGSPly::ReadFloat(Bytes, VertexOffset + XIndex * sizeof(float), X);
		MobileGSPly::ReadFloat(Bytes, VertexOffset + YIndex * sizeof(float), Y);
		MobileGSPly::ReadFloat(Bytes, VertexOffset + ZIndex * sizeof(float), Z);

		float Scale0 = -4.0f;
		float Scale1 = -4.0f;
		float Scale2 = -4.0f;
		if (Scale0Index != INDEX_NONE) { MobileGSPly::ReadFloat(Bytes, VertexOffset + Scale0Index * sizeof(float), Scale0); }
		if (Scale1Index != INDEX_NONE) { MobileGSPly::ReadFloat(Bytes, VertexOffset + Scale1Index * sizeof(float), Scale1); }
		if (Scale2Index != INDEX_NONE) { MobileGSPly::ReadFloat(Bytes, VertexOffset + Scale2Index * sizeof(float), Scale2); }

		float Red = 0.0f;
		float Green = 0.0f;
		float Blue = 0.0f;
		if (RedIndex != INDEX_NONE) { MobileGSPly::ReadFloat(Bytes, VertexOffset + RedIndex * sizeof(float), Red); }
		if (GreenIndex != INDEX_NONE) { MobileGSPly::ReadFloat(Bytes, VertexOffset + GreenIndex * sizeof(float), Green); }
		if (BlueIndex != INDEX_NONE) { MobileGSPly::ReadFloat(Bytes, VertexOffset + BlueIndex * sizeof(float), Blue); }

		float OpacityLogit = 4.0f;
		if (OpacityIndex != INDEX_NONE) { MobileGSPly::ReadFloat(Bytes, VertexOffset + OpacityIndex * sizeof(float), OpacityLogit); }

		FGaussianSplatMobilePackedSplat& Splat = Asset->Splats.AddDefaulted_GetRef();
		Splat.Position = FVector3f(X * Asset->SourceToUnrealScale, Y * Asset->SourceToUnrealScale, Z * Asset->SourceToUnrealScale);
		Splat.ChunkRelativeRadii = FVector3f(
			FMath::Clamp(FMath::Exp(Scale0) * Asset->SourceToUnrealScale, 0.25f, 64.0f),
			FMath::Clamp(FMath::Exp(Scale1) * Asset->SourceToUnrealScale, 0.25f, 64.0f),
			FMath::Clamp(FMath::Exp(Scale2) * Asset->SourceToUnrealScale, 0.25f, 64.0f));
		Splat.Opacity = FMath::Clamp(MobileGSPly::Sigmoid(OpacityLogit), 0.0f, 1.0f);
		Splat.Color = FColor(
			MobileGSPly::ToColorChannel(Red),
			MobileGSPly::ToColorChannel(Green),
			MobileGSPly::ToColorChannel(Blue),
			static_cast<uint8>(FMath::RoundToInt(Splat.Opacity * 255.0f)));
		Splat.Radius = FMath::Clamp(FMath::Max3(Splat.ChunkRelativeRadii.X, Splat.ChunkRelativeRadii.Y, Splat.ChunkRelativeRadii.Z), 1.0f, 32.0f);
		if (bHasRotation)
		{
			float Rot0 = 0.0f;
			float Rot1 = 0.0f;
			float Rot2 = 0.0f;
			float Rot3 = 1.0f;
			MobileGSPly::ReadFloat(Bytes, VertexOffset + Rot0Index * sizeof(float), Rot0);
			MobileGSPly::ReadFloat(Bytes, VertexOffset + Rot1Index * sizeof(float), Rot1);
			MobileGSPly::ReadFloat(Bytes, VertexOffset + Rot2Index * sizeof(float), Rot2);
			MobileGSPly::ReadFloat(Bytes, VertexOffset + Rot3Index * sizeof(float), Rot3);
			Splat.Rotation = MobileGSPly::NormalizeQuaternionOrIdentity(Rot1, Rot2, Rot3, Rot0);
		}

		Bounds += FVector(Splat.Position);
	}

	Asset->AssetBounds = FBoxSphereBounds(Bounds);

	for (int32 FirstSplat = 0; FirstSplat < Header.VertexCount; FirstSplat += MobileGSPly::SplatsPerPage)
	{
		FGaussianSplatMobilePage& Page = Asset->Pages.AddDefaulted_GetRef();
		Page.FirstSplat = FirstSplat;
		Page.SplatCount = FMath::Min(MobileGSPly::SplatsPerPage, Header.VertexCount - FirstSplat);
		Page.EncodedByteOffset = static_cast<int64>(FirstSplat) * Asset->PackedSplatStrideBytes;
		Page.EncodedByteSize = static_cast<int64>(Page.SplatCount) * Asset->PackedSplatStrideBytes;
	}

	float MaxRadiusForQuantization = 1.0f;
	for (const FGaussianSplatMobilePackedSplat& Splat : Asset->Splats)
	{
		MaxRadiusForQuantization = FMath::Max(MaxRadiusForQuantization, Splat.Radius);
	}
	Asset->PackedRadiusScale = MaxRadiusForQuantization;

	for (int32 FirstSplat = 0; FirstSplat < Header.VertexCount; FirstSplat += MobileGSPly::SplatsPerChunk)
	{
		const int32 ChunkSplatCount = FMath::Min(MobileGSPly::SplatsPerChunk, Header.VertexCount - FirstSplat);
		FBox ChunkBounds(EForceInit::ForceInit);
		double ChunkAlphaRadiusEnergy = 0.0;
		double ChunkAlpha = 0.0;
		float ChunkMaxRadius = 0.0f;
		for (int32 SplatIndex = FirstSplat; SplatIndex < FirstSplat + ChunkSplatCount; ++SplatIndex)
		{
			const FGaussianSplatMobilePackedSplat& Splat = Asset->Splats[SplatIndex];
			ChunkBounds += FVector(Splat.Position);
			ChunkAlphaRadiusEnergy += static_cast<double>(Splat.Opacity) * static_cast<double>(Splat.Radius) * static_cast<double>(Splat.Radius);
			ChunkAlpha += static_cast<double>(Splat.Opacity);
			ChunkMaxRadius = FMath::Max(ChunkMaxRadius, Splat.Radius);
		}

		FGaussianSplatMobileChunk& Chunk = Asset->Chunks.AddDefaulted_GetRef();
		const int32 ChunkIndex = Asset->Chunks.Num() - 1;
		Chunk.Bounds = FBoxSphereBounds(ChunkBounds);
		Chunk.PageIndex = FirstSplat / MobileGSPly::SplatsPerPage;
		Chunk.FirstSplatInPage = FirstSplat % MobileGSPly::SplatsPerPage;
		Chunk.EncodedByteOffset = static_cast<int64>(FirstSplat) * Asset->PackedSplatStrideBytes;
		Chunk.EncodedByteSize = static_cast<int64>(ChunkSplatCount) * Asset->PackedSplatStrideBytes;
		Chunk.SplatCount = ChunkSplatCount;
		Chunk.ScreenError = FMath::Max(0.001f, ChunkMaxRadius / FMath::Max(1.0f, static_cast<float>(Asset->AssetBounds.SphereRadius)));
		Chunk.Importance = FMath::Clamp(static_cast<float>(ChunkAlphaRadiusEnergy / FMath::Max(1.0, ChunkAlpha)), 0.01f, 1024.0f);

		const FVector Center = Chunk.Bounds.Origin;
		const FVector Extent = FVector(ChunkBounds.GetExtent()).ComponentMax(FVector(0.001));
		for (int32 SplatIndex = FirstSplat; SplatIndex < FirstSplat + ChunkSplatCount; ++SplatIndex)
		{
			FGaussianSplatMobilePackedSplat& Splat = Asset->Splats[SplatIndex];
			const FVector Normalized = ((FVector(Splat.Position) - Center) / Extent + FVector(1.0)) * 0.5;
			Splat.QuantizedPosition = FIntVector(
				FMath::Clamp(FMath::RoundToInt(Normalized.X * 65535.0), 0, 65535),
				FMath::Clamp(FMath::RoundToInt(Normalized.Y * 65535.0), 0, 65535),
				FMath::Clamp(FMath::RoundToInt(Normalized.Z * 65535.0), 0, 65535));
			Splat.ChunkIndex = ChunkIndex;
			MobileGSPly::WritePackedSplat(Asset->PackedSplatData, SplatIndex, Splat, Center, Extent, MaxRadiusForQuantization);
		}
	}

	float MinChunkImportance = TNumericLimits<float>::Max();
	float MaxChunkImportance = 0.0f;
	float MaxChunkScreenError = 0.0f;
	for (const FGaussianSplatMobileChunk& Chunk : Asset->Chunks)
	{
		MinChunkImportance = FMath::Min(MinChunkImportance, Chunk.Importance);
		MaxChunkImportance = FMath::Max(MaxChunkImportance, Chunk.Importance);
		MaxChunkScreenError = FMath::Max(MaxChunkScreenError, Chunk.ScreenError);
	}
	if (Asset->Chunks.Num() == 0)
	{
		MinChunkImportance = 0.0f;
	}

	const double CompressionRatio = Asset->DecodedDebugPayloadBytes > 0
		? static_cast<double>(Asset->PackedPayloadBytes) / static_cast<double>(Asset->DecodedDebugPayloadBytes)
		: 0.0;
	Asset->ImportReport = FString::Printf(
		TEXT("Mobile Gaussian Splatting Import Report\n")
		TEXT("Source=%s\n")
		TEXT("AssetVersion=%d\n")
		TEXT("PayloadFormat=ChunkRelativeQuatScale24\n")
		TEXT("SourceSplats=%d\n")
		TEXT("MobileSplats=%lld\n")
		TEXT("SourceProperties=%d\n")
		TEXT("HasRotation=%d\n")
		TEXT("Pages=%d\n")
		TEXT("Chunks=%d\n")
		TEXT("SplatsPerPage=%d\n")
		TEXT("SplatsPerChunk=%d\n")
		TEXT("MinChunkImportance=%.3f\n")
		TEXT("MaxChunkImportance=%.3f\n")
		TEXT("MaxChunkScreenError=%.5f\n")
		TEXT("QuantizationBits=%d\n")
		TEXT("PackedStrideBytes=%d\n")
		TEXT("PackedPayloadBytes=%lld\n")
		TEXT("DecodedDebugPayloadBytes=%lld\n")
		TEXT("PackedRadiusScale=%.3f\n")
		TEXT("PackedToDecodedRatio=%.3f\n")
		TEXT("BoundsOrigin=%s\n")
		TEXT("BoundsRadius=%.2f\n"),
		*Filename,
		Asset->AssetVersion,
		Header.VertexCount,
		Asset->MobileSplatCount,
		Header.Properties.Num(),
		bHasRotation ? 1 : 0,
		Asset->Pages.Num(),
		Asset->Chunks.Num(),
		MobileGSPly::SplatsPerPage,
		MobileGSPly::SplatsPerChunk,
		MinChunkImportance,
		MaxChunkImportance,
		MaxChunkScreenError,
		Asset->QuantizationBits,
		Asset->PackedSplatStrideBytes,
		Asset->PackedPayloadBytes,
		Asset->DecodedDebugPayloadBytes,
		Asset->PackedRadiusScale,
		CompressionRatio,
		*Asset->AssetBounds.Origin.ToString(),
		Asset->AssetBounds.SphereRadius);

	const FString ReportDirectory = FPaths::ProjectSavedDir() / TEXT("MobileGSImports");
	IFileManager::Get().MakeDirectory(*ReportDirectory, true);
	const FString ReportPath = ReportDirectory / FString::Printf(TEXT("%s_import_report.txt"), *InName.ToString());
	FFileHelper::SaveStringToFile(Asset->ImportReport, *ReportPath);

	UE_LOG(LogTemp, Log, TEXT("MGS-IMP-010 Imported PLY Filename=%s Splats=%d Properties=%d Pages=%d Chunks=%d PackedBytes=%lld DecodedBytes=%lld HasRotation=%d Report=%s"),
		*Filename,
		Header.VertexCount,
		Header.Properties.Num(),
		Asset->Pages.Num(),
		Asset->Chunks.Num(),
		Asset->PackedPayloadBytes,
		Asset->DecodedDebugPayloadBytes,
		bHasRotation ? 1 : 0,
		*ReportPath);

	return Asset;
}
