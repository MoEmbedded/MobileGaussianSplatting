#include "MobileGaussianSplattingPlyFactory.h"

#include "GaussianSplatMobileAsset.h"
#include "Dom/JsonObject.h"
#include "IImageWrapper.h"
#include "IImageWrapperModule.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

#include "zlib.h"

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <wincodec.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

namespace MobileGSImport
{
	static constexpr float SH0 = 0.28209479177387814f;
	static constexpr int32 MobileAssetVersion = 9;
	static constexpr int32 QuantizationBits = 16;
	static constexpr int32 PackedSplatStrideBytes = 24;
	static constexpr float MinMobileSplatRadiusCm = 0.01f;
	static constexpr float MaxMobileSplatRadiusCm = 64.0f;
	static constexpr float SogScaleCodebookMultiplier = 1.0f;
	static constexpr int32 SplatsPerPage = 65536;
	static constexpr int32 SplatsPerChunk = 128;
	static constexpr int32 CompressedPlySourceChunkSize = 256;
	static constexpr uint32 SpzMagic = 0x5053474e; // NGSP

	struct FDecodedSplat
	{
		FVector3f Position = FVector3f::ZeroVector;
		FVector3f Scale = FVector3f(0.02f, 0.02f, 0.02f);
		FVector4f Rotation = FVector4f(0.0f, 0.0f, 0.0f, 1.0f);
		FLinearColor Color = FLinearColor::White;
		float Opacity = 1.0f;
	};

	struct FDecodedScene
	{
		FString SourcePath;
		FString SourceFormat;
		FString SourceVersion;
		int64 SourceBytes = 0;
		int32 SourcePropertyCount = 0;
		int32 DroppedShBands = 0;
		bool bHasRotation = false;
		TArray<FString> Warnings;
		TArray<FDecodedSplat> Splats;
	};

	static uint32 ExpandMorton10(uint32 Value)
	{
		Value &= 0x000003ffu;
		Value = (Value | (Value << 16)) & 0x030000ffu;
		Value = (Value | (Value << 8)) & 0x0300f00fu;
		Value = (Value | (Value << 4)) & 0x030c30c3u;
		Value = (Value | (Value << 2)) & 0x09249249u;
		return Value;
	}

	static uint32 BuildMortonCode(const FVector3f& Position, const FBox& Bounds)
	{
		const FVector Min = Bounds.Min;
		const FVector Extent = Bounds.GetSize().ComponentMax(FVector(0.001));
		const FVector Normalized = (FVector(Position) - Min) / Extent;
		const uint32 X = static_cast<uint32>(FMath::Clamp(FMath::FloorToInt(Normalized.X * 1023.0), 0, 1023));
		const uint32 Y = static_cast<uint32>(FMath::Clamp(FMath::FloorToInt(Normalized.Y * 1023.0), 0, 1023));
		const uint32 Z = static_cast<uint32>(FMath::Clamp(FMath::FloorToInt(Normalized.Z * 1023.0), 0, 1023));
		return ExpandMorton10(X) | (ExpandMorton10(Y) << 1) | (ExpandMorton10(Z) << 2);
	}

	struct FPlyProperty
	{
		FString Type;
		FString Name;
		int32 Offset = 0;
		int32 Size = 0;
	};

	struct FPlyElement
	{
		FString Name;
		int32 Count = 0;
		int32 RecordSize = 0;
		TArray<FPlyProperty> Properties;
		int64 DataOffset = 0;
	};

	struct FPlyHeader
	{
		bool bBinaryLittleEndian = false;
		int32 DataOffset = 0;
		TArray<FPlyElement> Elements;
	};

	struct FZipEntry
	{
		FString Name;
		uint16 CompressionMethod = 0;
		uint32 CompressedSize = 0;
		uint32 UncompressedSize = 0;
		uint32 LocalHeaderOffset = 0;
	};

	struct FImageRgba8
	{
		int32 Width = 0;
		int32 Height = 0;
		TArray<uint8> Rgba;
	};

	static uint16 ReadU16LE(const uint8* Data)
	{
		return static_cast<uint16>(Data[0]) | (static_cast<uint16>(Data[1]) << 8);
	}

	static uint32 ReadU32LE(const uint8* Data)
	{
		return static_cast<uint32>(Data[0])
			| (static_cast<uint32>(Data[1]) << 8)
			| (static_cast<uint32>(Data[2]) << 16)
			| (static_cast<uint32>(Data[3]) << 24);
	}

	static int32 ReadI24LE(const uint8* Data)
	{
		int32 Value = static_cast<int32>(Data[0]) | (static_cast<int32>(Data[1]) << 8) | (static_cast<int32>(Data[2]) << 16);
		if ((Value & 0x00800000) != 0)
		{
			Value |= static_cast<int32>(0xff000000);
		}
		return Value;
	}

	static bool ReadFloatLE(const TArray64<uint8>& Bytes, int64 Offset, float& OutValue)
	{
		if (Offset < 0 || Offset + static_cast<int64>(sizeof(float)) > Bytes.Num())
		{
			return false;
		}
		FMemory::Memcpy(&OutValue, Bytes.GetData() + Offset, sizeof(float));
		return true;
	}

	static bool ReadUInt32LE(const TArray64<uint8>& Bytes, int64 Offset, uint32& OutValue)
	{
		if (Offset < 0 || Offset + 4 > Bytes.Num())
		{
			return false;
		}
		OutValue = ReadU32LE(Bytes.GetData() + Offset);
		return true;
	}

	static void WriteUInt16LE(TArray<uint8>& Payload, int32 Offset, uint16 Value)
	{
		Payload[Offset] = static_cast<uint8>(Value & 0xff);
		Payload[Offset + 1] = static_cast<uint8>((Value >> 8) & 0xff);
	}

	static void WriteUInt32LE(TArray<uint8>& Payload, int32 Offset, uint32 Value)
	{
		Payload[Offset] = static_cast<uint8>(Value & 0xff);
		Payload[Offset + 1] = static_cast<uint8>((Value >> 8) & 0xff);
		Payload[Offset + 2] = static_cast<uint8>((Value >> 16) & 0xff);
		Payload[Offset + 3] = static_cast<uint8>((Value >> 24) & 0xff);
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

	static uint32 PackSmallestThreeQuaternion(const FVector4f& Rotation)
	{
		float Q[4] = { Rotation.X, Rotation.Y, Rotation.Z, Rotation.W };
		int32 Largest = 0;
		float LargestAbs = FMath::Abs(Q[0]);
		for (int32 Index = 1; Index < 4; ++Index)
		{
			const float AbsValue = FMath::Abs(Q[Index]);
			if (AbsValue > LargestAbs)
			{
				Largest = Index;
				LargestAbs = AbsValue;
			}
		}

		if (Q[Largest] < 0.0f)
		{
			for (float& Component : Q)
			{
				Component = -Component;
			}
		}

		uint32 Packed = static_cast<uint32>(Largest) << 30;
		int32 OutComponent = 0;
		for (int32 Index = 0; Index < 4; ++Index)
		{
			if (Index == Largest)
			{
				continue;
			}

			const float Encoded = FMath::Clamp((Q[Index] / FMath::Sqrt(2.0f)) + 0.5f, 0.0f, 1.0f);
			const uint32 Quantized = static_cast<uint32>(FMath::Clamp(FMath::RoundToInt(Encoded * 1023.0f), 0, 1023));
			Packed |= Quantized << (20 - OutComponent * 10);
			++OutComponent;
		}

		return Packed;
	}

	static float Sigmoid(float Value)
	{
		return 1.0f / (1.0f + FMath::Exp(-Value));
	}

	static uint8 ToByte(float Value)
	{
		return static_cast<uint8>(FMath::Clamp(FMath::RoundToInt(Value * 255.0f), 0, 255));
	}

	static FVector4f NormalizeQuaternionOrIdentity(float X, float Y, float Z, float W)
	{
		const float Length = FMath::Sqrt(X * X + Y * Y + Z * Z + W * W);
		if (Length <= UE_KINDA_SMALL_NUMBER)
		{
			return FVector4f(0.0f, 0.0f, 0.0f, 1.0f);
		}
		return FVector4f(X / Length, Y / Length, Z / Length, W / Length);
	}

	static FVector3f ConvertSourcePositionToUnreal(const FVector3f& SourcePosition)
	{
		// 3DGS/web-viewer convention: Z+ forward, X+ right, Y- up.
		// Unreal convention: X+ forward, Y+ right, Z+ up.
		return FVector3f(SourcePosition.Z, SourcePosition.X, -SourcePosition.Y);
	}

	static FVector3f ConvertSourceScaleToUnreal(const FVector3f& SourceScale)
	{
		return FVector3f(SourceScale.Z, SourceScale.X, SourceScale.Y);
	}

	static FVector4f ConvertSourceRotationToUnreal(const FVector4f& SourceRotation)
	{
		// The axis remap above swaps handedness. To keep the covariance orientation
		// equivalent, negate the quaternion imaginary terms while remapping axes.
		return NormalizeQuaternionOrIdentity(
			-SourceRotation.Z,
			-SourceRotation.X,
			SourceRotation.Y,
			SourceRotation.W);
	}

	static int32 PlyTypeSize(const FString& Type)
	{
		if (Type == TEXT("float") || Type == TEXT("float32") || Type == TEXT("uint") || Type == TEXT("uint32") || Type == TEXT("int") || Type == TEXT("int32"))
		{
			return 4;
		}
		if (Type == TEXT("ushort") || Type == TEXT("uint16") || Type == TEXT("short") || Type == TEXT("int16"))
		{
			return 2;
		}
		if (Type == TEXT("uchar") || Type == TEXT("uint8") || Type == TEXT("char") || Type == TEXT("int8"))
		{
			return 1;
		}
		return 0;
	}

	static int32 FindProperty(const FPlyElement& Element, const TCHAR* Name)
	{
		for (int32 Index = 0; Index < Element.Properties.Num(); ++Index)
		{
			if (Element.Properties[Index].Name == Name)
			{
				return Index;
			}
		}
		return INDEX_NONE;
	}

	static const FPlyElement* FindElement(const FPlyHeader& Header, const TCHAR* Name)
	{
		for (const FPlyElement& Element : Header.Elements)
		{
			if (Element.Name == Name)
			{
				return &Element;
			}
		}
		return nullptr;
	}

	static bool ParsePlyHeader(const TArray64<uint8>& Bytes, FPlyHeader& OutHeader, FString& OutError)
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
			OutError = TEXT("MGS-IMP-901 Missing PLY end_header marker");
			return false;
		}

		FUTF8ToTCHAR HeaderUtf8(reinterpret_cast<const ANSICHAR*>(Bytes.GetData()), HeaderEnd);
		FString HeaderText(HeaderUtf8.Length(), HeaderUtf8.Get());

		TArray<FString> Lines;
		HeaderText.ParseIntoArrayLines(Lines, true);

		FPlyElement* CurrentElement = nullptr;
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
			else if (Parts[0] == TEXT("element") && Parts.Num() >= 3)
			{
				FPlyElement& Element = OutHeader.Elements.AddDefaulted_GetRef();
				Element.Name = Parts[1];
				Element.Count = FCString::Atoi(*Parts[2]);
				CurrentElement = &Element;
			}
			else if (CurrentElement && Parts[0] == TEXT("property") && Parts.Num() >= 3 && Parts[1] != TEXT("list"))
			{
				const int32 TypeSize = PlyTypeSize(Parts[1]);
				if (TypeSize <= 0)
				{
					OutError = FString::Printf(TEXT("MGS-IMP-901 Unsupported PLY property type %s"), *Parts[1]);
					return false;
				}
				FPlyProperty& Property = CurrentElement->Properties.AddDefaulted_GetRef();
				Property.Type = Parts[1];
				Property.Name = Parts[2];
				Property.Offset = CurrentElement->RecordSize;
				Property.Size = TypeSize;
				CurrentElement->RecordSize += TypeSize;
			}
		}

		if (!OutHeader.bBinaryLittleEndian)
		{
			OutError = TEXT("MGS-IMP-901 Only binary_little_endian PLY is supported");
			return false;
		}

		OutHeader.DataOffset = HeaderEnd;
		int64 Cursor = HeaderEnd;
		for (FPlyElement& Element : OutHeader.Elements)
		{
			if (Element.Count < 0 || Element.RecordSize <= 0)
			{
				OutError = FString::Printf(TEXT("MGS-IMP-901 Invalid PLY element %s"), *Element.Name);
				return false;
			}
			Element.DataOffset = Cursor;
			Cursor += static_cast<int64>(Element.Count) * Element.RecordSize;
			if (Cursor > Bytes.Num())
			{
				OutError = FString::Printf(TEXT("MGS-IMP-901 PLY ended before element %s payload"), *Element.Name);
				return false;
			}
		}
		return true;
	}

	static FVector3f ClampScaleToMobileRadii(FVector3f Scale, float SourceToUnrealScale)
	{
		return FVector3f(
			FMath::Clamp(Scale.X * SourceToUnrealScale, MinMobileSplatRadiusCm, MaxMobileSplatRadiusCm),
			FMath::Clamp(Scale.Y * SourceToUnrealScale, MinMobileSplatRadiusCm, MaxMobileSplatRadiusCm),
			FMath::Clamp(Scale.Z * SourceToUnrealScale, MinMobileSplatRadiusCm, MaxMobileSplatRadiusCm));
	}

	static FColor ToPackedColor(const FLinearColor& Color, float Opacity)
	{
		return FColor(ToByte(Color.R), ToByte(Color.G), ToByte(Color.B), ToByte(Opacity));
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
		WriteUInt32LE(Payload, Offset + 20, PackSmallestThreeQuaternion(Splat.Rotation));
	}

	static UGaussianSplatMobileAsset* BuildAssetFromDecodedScene(
		const FDecodedScene& Scene,
		UClass* InClass,
		UObject* InParent,
		FName InName,
		EObjectFlags Flags)
	{
		UGaussianSplatMobileAsset* Asset = NewObject<UGaussianSplatMobileAsset>(InParent, InClass, InName, Flags);
		Asset->AssetVersion = MobileAssetVersion;
		Asset->PayloadFormat = EGaussianSplatMobilePayloadFormat::ChunkRelativeQuatScale24;
		Asset->QuantizationBits = QuantizationBits;
		Asset->PackedSplatStrideBytes = PackedSplatStrideBytes;
		Asset->PackedPayloadBytes = static_cast<int64>(Scene.Splats.Num()) * PackedSplatStrideBytes;
		Asset->DecodedDebugPayloadBytes = static_cast<int64>(Scene.Splats.Num()) * sizeof(FGaussianSplatMobilePackedSplat);
		Asset->SourcePath = Scene.SourcePath;
		Asset->SourceSplatCount = Scene.Splats.Num();
		Asset->MobileSplatCount = Scene.Splats.Num();
		Asset->SourcePropertyCount = Scene.SourcePropertyCount;
		Asset->SourceToUnrealScale = 100.0f;
		Asset->bSourceHasRotation = Scene.bHasRotation;
		Asset->bSourceCoordinatesConvertedToUnreal = true;
		Asset->bKeepsDecodedDebugSplats = false;
		Asset->Splats.Reset(Scene.Splats.Num());
		Asset->PackedSplatData.SetNumZeroed(static_cast<int32>(Asset->PackedPayloadBytes));

		FBox Bounds(EForceInit::ForceInit);
		for (const FDecodedSplat& Decoded : Scene.Splats)
		{
			const FVector3f UnrealPosition = ConvertSourcePositionToUnreal(Decoded.Position);
			const FVector3f UnrealScale = ConvertSourceScaleToUnreal(Decoded.Scale);
			const FVector4f UnrealRotation = ConvertSourceRotationToUnreal(Decoded.Rotation);

			FGaussianSplatMobilePackedSplat& Splat = Asset->Splats.AddDefaulted_GetRef();
			Splat.Position = FVector3f(UnrealPosition * Asset->SourceToUnrealScale);
			Splat.ChunkRelativeRadii = ClampScaleToMobileRadii(UnrealScale, Asset->SourceToUnrealScale);
			Splat.Opacity = FMath::Clamp(Decoded.Opacity, 0.0f, 1.0f);
			Splat.Color = ToPackedColor(Decoded.Color, Splat.Opacity);
			Splat.Radius = FMath::Clamp(FMath::Max3(Splat.ChunkRelativeRadii.X, Splat.ChunkRelativeRadii.Y, Splat.ChunkRelativeRadii.Z), 1.0f, 32.0f);
			Splat.Rotation = UnrealRotation;
			Bounds += FVector(Splat.Position);
		}
		Asset->AssetBounds = FBoxSphereBounds(Bounds);

		Asset->Splats.Sort([&Bounds](const FGaussianSplatMobilePackedSplat& Left, const FGaussianSplatMobilePackedSplat& Right)
		{
			const uint32 LeftCode = BuildMortonCode(Left.Position, Bounds);
			const uint32 RightCode = BuildMortonCode(Right.Position, Bounds);
			if (LeftCode != RightCode)
			{
				return LeftCode < RightCode;
			}
			if (!FMath::IsNearlyEqual(Left.Position.X, Right.Position.X))
			{
				return Left.Position.X < Right.Position.X;
			}
			if (!FMath::IsNearlyEqual(Left.Position.Y, Right.Position.Y))
			{
				return Left.Position.Y < Right.Position.Y;
			}
			return Left.Position.Z < Right.Position.Z;
		});

		for (int32 FirstSplat = 0; FirstSplat < Scene.Splats.Num(); FirstSplat += SplatsPerPage)
		{
			FGaussianSplatMobilePage& Page = Asset->Pages.AddDefaulted_GetRef();
			Page.FirstSplat = FirstSplat;
			Page.SplatCount = FMath::Min(SplatsPerPage, Scene.Splats.Num() - FirstSplat);
			Page.EncodedByteOffset = static_cast<int64>(FirstSplat) * Asset->PackedSplatStrideBytes;
			Page.EncodedByteSize = static_cast<int64>(Page.SplatCount) * Asset->PackedSplatStrideBytes;
		}

		float MaxRadiusForQuantization = 1.0f;
		for (const FGaussianSplatMobilePackedSplat& Splat : Asset->Splats)
		{
			MaxRadiusForQuantization = FMath::Max(MaxRadiusForQuantization, Splat.Radius);
		}
		Asset->PackedRadiusScale = MaxRadiusForQuantization;

		for (int32 FirstSplat = 0; FirstSplat < Scene.Splats.Num(); FirstSplat += SplatsPerChunk)
		{
			const int32 ChunkSplatCount = FMath::Min(SplatsPerChunk, Scene.Splats.Num() - FirstSplat);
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
			Chunk.PageIndex = FirstSplat / SplatsPerPage;
			Chunk.FirstSplatInPage = FirstSplat % SplatsPerPage;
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
				WritePackedSplat(Asset->PackedSplatData, SplatIndex, Splat, Center, Extent, MaxRadiusForQuantization);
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

		const double PackedToDecodedRatio = Asset->DecodedDebugPayloadBytes > 0
			? static_cast<double>(Asset->PackedPayloadBytes) / static_cast<double>(Asset->DecodedDebugPayloadBytes)
			: 0.0;

		FString WarningsText;
		for (const FString& Warning : Scene.Warnings)
		{
			WarningsText += FString::Printf(TEXT("Warning=%s\n"), *Warning);
		}
		Asset->ImportReport = FString::Printf(
			TEXT("Mobile Gaussian Splatting Import Report\n")
			TEXT("Source=%s\n")
			TEXT("SourceFormat=%s\n")
			TEXT("SourceVersion=%s\n")
			TEXT("SourceBytes=%lld\n")
			TEXT("AssetVersion=%d\n")
			TEXT("PayloadFormat=ChunkRelativeQuatScale24\n")
			TEXT("SourceSplats=%d\n")
			TEXT("MobileSplats=%lld\n")
			TEXT("SourceProperties=%d\n")
			TEXT("HasRotation=%d\n")
			TEXT("SourceCoordinatesConvertedToUnreal=%d\n")
			TEXT("SourceCoordinateConversion=Z_X_NegY_Position_NegZ_NegX_Y_Quat\n")
			TEXT("DroppedShBands=%d\n")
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
			TEXT("RotationPacking=SmallestThree10FallbackSNorm8\n")
			TEXT("DecodedDebugPayloadBytes=%lld\n")
			TEXT("MinMobileSplatRadiusCm=%.4f\n")
			TEXT("MaxMobileSplatRadiusCm=%.2f\n")
			TEXT("SogScaleCodebookMultiplier=%.3f\n")
			TEXT("PackedRadiusScale=%.3f\n")
			TEXT("PackedToDecodedRatio=%.3f\n")
			TEXT("BoundsOrigin=%s\n")
			TEXT("BoundsRadius=%.2f\n")
			TEXT("%s"),
			*Scene.SourcePath,
			*Scene.SourceFormat,
			*Scene.SourceVersion,
			Scene.SourceBytes,
			Asset->AssetVersion,
			Scene.Splats.Num(),
			Asset->MobileSplatCount,
			Scene.SourcePropertyCount,
			Scene.bHasRotation ? 1 : 0,
			Asset->bSourceCoordinatesConvertedToUnreal ? 1 : 0,
			Scene.DroppedShBands,
			Asset->Pages.Num(),
			Asset->Chunks.Num(),
			SplatsPerPage,
			SplatsPerChunk,
			MinChunkImportance,
			MaxChunkImportance,
			MaxChunkScreenError,
			Asset->QuantizationBits,
			Asset->PackedSplatStrideBytes,
			Asset->PackedPayloadBytes,
			Asset->DecodedDebugPayloadBytes,
			MinMobileSplatRadiusCm,
			MaxMobileSplatRadiusCm,
			Scene.SourceFormat.Equals(TEXT("SOG"), ESearchCase::IgnoreCase) ? SogScaleCodebookMultiplier : 1.0f,
			Asset->PackedRadiusScale,
			PackedToDecodedRatio,
			*Asset->AssetBounds.Origin.ToString(),
			Asset->AssetBounds.SphereRadius,
			*WarningsText);

		const FString ReportDirectory = FPaths::ProjectSavedDir() / TEXT("MobileGSImports");
		IFileManager::Get().MakeDirectory(*ReportDirectory, true);
		const FString ReportPath = ReportDirectory / FString::Printf(TEXT("%s_import_report.txt"), *InName.ToString());
		FFileHelper::SaveStringToFile(Asset->ImportReport, *ReportPath);

		UE_LOG(LogTemp, Log, TEXT("MGS-IMP-010 Imported %s Filename=%s Splats=%d Pages=%d Chunks=%d PackedBytes=%lld Report=%s"),
			*Scene.SourceFormat,
			*Scene.SourcePath,
			Scene.Splats.Num(),
			Asset->Pages.Num(),
			Asset->Chunks.Num(),
			Asset->PackedPayloadBytes,
			*ReportPath);

		return Asset;
	}

	static bool DecodeStandardPly(const TArray64<uint8>& Bytes, const FString& Filename, const FPlyHeader& Header, FDecodedScene& OutScene, FString& OutError)
	{
		const FPlyElement* Vertex = FindElement(Header, TEXT("vertex"));
		if (!Vertex || Vertex->Count <= 0)
		{
			OutError = TEXT("MGS-IMP-902 PLY missing vertex element");
			return false;
		}
		for (const FPlyProperty& Property : Vertex->Properties)
		{
			if (Property.Type != TEXT("float") && Property.Type != TEXT("float32"))
			{
				OutError = FString::Printf(TEXT("MGS-IMP-902 Standard PLY only supports float vertex properties, found %s %s"), *Property.Type, *Property.Name);
				return false;
			}
		}

		const int32 XIndex = FindProperty(*Vertex, TEXT("x"));
		const int32 YIndex = FindProperty(*Vertex, TEXT("y"));
		const int32 ZIndex = FindProperty(*Vertex, TEXT("z"));
		if (XIndex == INDEX_NONE || YIndex == INDEX_NONE || ZIndex == INDEX_NONE)
		{
			OutError = TEXT("MGS-IMP-902 PLY missing x/y/z properties");
			return false;
		}

		const int32 Scale0Index = FindProperty(*Vertex, TEXT("scale_0"));
		const int32 Scale1Index = FindProperty(*Vertex, TEXT("scale_1"));
		const int32 Scale2Index = FindProperty(*Vertex, TEXT("scale_2"));
		const int32 Rot0Index = FindProperty(*Vertex, TEXT("rot_0"));
		const int32 Rot1Index = FindProperty(*Vertex, TEXT("rot_1"));
		const int32 Rot2Index = FindProperty(*Vertex, TEXT("rot_2"));
		const int32 Rot3Index = FindProperty(*Vertex, TEXT("rot_3"));
		const int32 RedIndex = FindProperty(*Vertex, TEXT("f_dc_0"));
		const int32 GreenIndex = FindProperty(*Vertex, TEXT("f_dc_1"));
		const int32 BlueIndex = FindProperty(*Vertex, TEXT("f_dc_2"));
		const int32 OpacityIndex = FindProperty(*Vertex, TEXT("opacity"));
		const bool bHasRotation = Rot0Index != INDEX_NONE && Rot1Index != INDEX_NONE && Rot2Index != INDEX_NONE && Rot3Index != INDEX_NONE;

		OutScene.SourcePath = Filename;
		OutScene.SourceFormat = TEXT("PLY");
		OutScene.SourceVersion = TEXT("binary_little_endian_float");
		OutScene.SourceBytes = Bytes.Num();
		OutScene.SourcePropertyCount = Vertex->Properties.Num();
		OutScene.bHasRotation = bHasRotation;
		OutScene.Splats.SetNum(Vertex->Count);

		for (int32 VertexIndex = 0; VertexIndex < Vertex->Count; ++VertexIndex)
		{
			const int64 VertexOffset = Vertex->DataOffset + static_cast<int64>(VertexIndex) * Vertex->RecordSize;
			float X = 0.0f, Y = 0.0f, Z = 0.0f;
			ReadFloatLE(Bytes, VertexOffset + Vertex->Properties[XIndex].Offset, X);
			ReadFloatLE(Bytes, VertexOffset + Vertex->Properties[YIndex].Offset, Y);
			ReadFloatLE(Bytes, VertexOffset + Vertex->Properties[ZIndex].Offset, Z);

			float Scale0 = -4.0f, Scale1 = -4.0f, Scale2 = -4.0f;
			if (Scale0Index != INDEX_NONE) { ReadFloatLE(Bytes, VertexOffset + Vertex->Properties[Scale0Index].Offset, Scale0); }
			if (Scale1Index != INDEX_NONE) { ReadFloatLE(Bytes, VertexOffset + Vertex->Properties[Scale1Index].Offset, Scale1); }
			if (Scale2Index != INDEX_NONE) { ReadFloatLE(Bytes, VertexOffset + Vertex->Properties[Scale2Index].Offset, Scale2); }

			float Red = 0.0f, Green = 0.0f, Blue = 0.0f;
			if (RedIndex != INDEX_NONE) { ReadFloatLE(Bytes, VertexOffset + Vertex->Properties[RedIndex].Offset, Red); }
			if (GreenIndex != INDEX_NONE) { ReadFloatLE(Bytes, VertexOffset + Vertex->Properties[GreenIndex].Offset, Green); }
			if (BlueIndex != INDEX_NONE) { ReadFloatLE(Bytes, VertexOffset + Vertex->Properties[BlueIndex].Offset, Blue); }

			float OpacityLogit = 4.0f;
			if (OpacityIndex != INDEX_NONE) { ReadFloatLE(Bytes, VertexOffset + Vertex->Properties[OpacityIndex].Offset, OpacityLogit); }

			FDecodedSplat& Splat = OutScene.Splats[VertexIndex];
			Splat.Position = FVector3f(X, Y, Z);
			Splat.Scale = FVector3f(FMath::Exp(Scale0), FMath::Exp(Scale1), FMath::Exp(Scale2));
			Splat.Opacity = FMath::Clamp(Sigmoid(OpacityLogit), 0.0f, 1.0f);
			Splat.Color = FLinearColor(
				FMath::Clamp(0.5f + SH0 * Red, 0.0f, 1.0f),
				FMath::Clamp(0.5f + SH0 * Green, 0.0f, 1.0f),
				FMath::Clamp(0.5f + SH0 * Blue, 0.0f, 1.0f),
				Splat.Opacity);

			if (bHasRotation)
			{
				float Rot0 = 0.0f, Rot1 = 0.0f, Rot2 = 0.0f, Rot3 = 1.0f;
				ReadFloatLE(Bytes, VertexOffset + Vertex->Properties[Rot0Index].Offset, Rot0);
				ReadFloatLE(Bytes, VertexOffset + Vertex->Properties[Rot1Index].Offset, Rot1);
				ReadFloatLE(Bytes, VertexOffset + Vertex->Properties[Rot2Index].Offset, Rot2);
				ReadFloatLE(Bytes, VertexOffset + Vertex->Properties[Rot3Index].Offset, Rot3);
				Splat.Rotation = NormalizeQuaternionOrIdentity(Rot1, Rot2, Rot3, Rot0);
			}
		}
		return true;
	}

	static FVector3f Unpack111011(uint32 Bits)
	{
		return FVector3f(
			static_cast<float>(Bits >> 21) / 2047.0f,
			static_cast<float>((Bits >> 11) & 0x3ffu) / 1023.0f,
			static_cast<float>(Bits & 0x7ffu) / 2047.0f);
	}

	static FVector4f UnpackCompressedPlyRotation(uint32 Bits)
	{
		const float Norm = FMath::Sqrt(2.0f);
		const float A = (static_cast<float>((Bits >> 20) & 0x3ffu) / 1023.0f - 0.5f) * Norm;
		const float B = (static_cast<float>((Bits >> 10) & 0x3ffu) / 1023.0f - 0.5f) * Norm;
		const float C = (static_cast<float>(Bits & 0x3ffu) / 1023.0f - 0.5f) * Norm;
		const float M = FMath::Sqrt(FMath::Max(0.0f, 1.0f - (A * A + B * B + C * C)));
		switch (Bits >> 30)
		{
		case 0: return NormalizeQuaternionOrIdentity(M, A, B, C);
		case 1: return NormalizeQuaternionOrIdentity(A, M, B, C);
		case 2: return NormalizeQuaternionOrIdentity(A, B, M, C);
		default: return NormalizeQuaternionOrIdentity(A, B, C, M);
		}
	}

	static FLinearColor UnpackCompressedPlyColor(uint32 Bits, const float* Chunk)
	{
		const float R = static_cast<float>((Bits >> 24) & 0xffu) / 255.0f;
		const float G = static_cast<float>((Bits >> 16) & 0xffu) / 255.0f;
		const float B = static_cast<float>((Bits >> 8) & 0xffu) / 255.0f;
		const float A = static_cast<float>(Bits & 0xffu) / 255.0f;
		return FLinearColor(
			FMath::Lerp(Chunk[12], Chunk[15], R),
			FMath::Lerp(Chunk[13], Chunk[16], G),
			FMath::Lerp(Chunk[14], Chunk[17], B),
			A);
	}

	static bool IsCompressedPly(const FPlyHeader& Header)
	{
		const FPlyElement* Chunk = FindElement(Header, TEXT("chunk"));
		const FPlyElement* Vertex = FindElement(Header, TEXT("vertex"));
		return Chunk && Vertex
			&& Chunk->Properties.Num() >= 18
			&& FindProperty(*Vertex, TEXT("packed_position")) != INDEX_NONE
			&& FindProperty(*Vertex, TEXT("packed_rotation")) != INDEX_NONE
			&& FindProperty(*Vertex, TEXT("packed_scale")) != INDEX_NONE
			&& FindProperty(*Vertex, TEXT("packed_color")) != INDEX_NONE;
	}

	static bool DecodeCompressedPly(const TArray64<uint8>& Bytes, const FString& Filename, const FPlyHeader& Header, FDecodedScene& OutScene, FString& OutError)
	{
		const FPlyElement* ChunkElement = FindElement(Header, TEXT("chunk"));
		const FPlyElement* VertexElement = FindElement(Header, TEXT("vertex"));
		if (!ChunkElement || !VertexElement)
		{
			OutError = TEXT("MGS-IMP-903 Compressed PLY missing chunk or vertex element");
			return false;
		}
		if (ChunkElement->Properties.Num() < 18)
		{
			OutError = TEXT("MGS-IMP-903 Compressed PLY chunk element has too few properties");
			return false;
		}

		const int32 PackedPositionIndex = FindProperty(*VertexElement, TEXT("packed_position"));
		const int32 PackedRotationIndex = FindProperty(*VertexElement, TEXT("packed_rotation"));
		const int32 PackedScaleIndex = FindProperty(*VertexElement, TEXT("packed_scale"));
		const int32 PackedColorIndex = FindProperty(*VertexElement, TEXT("packed_color"));
		if (PackedPositionIndex == INDEX_NONE || PackedRotationIndex == INDEX_NONE || PackedScaleIndex == INDEX_NONE || PackedColorIndex == INDEX_NONE)
		{
			OutError = TEXT("MGS-IMP-903 Compressed PLY missing packed vertex fields");
			return false;
		}

		TArray<float> ChunkData;
		ChunkData.SetNumZeroed(ChunkElement->Count * ChunkElement->Properties.Num());
		for (int32 ChunkIndex = 0; ChunkIndex < ChunkElement->Count; ++ChunkIndex)
		{
			const int64 ChunkOffset = ChunkElement->DataOffset + static_cast<int64>(ChunkIndex) * ChunkElement->RecordSize;
			for (int32 PropIndex = 0; PropIndex < ChunkElement->Properties.Num(); ++PropIndex)
			{
				ReadFloatLE(Bytes, ChunkOffset + ChunkElement->Properties[PropIndex].Offset, ChunkData[ChunkIndex * ChunkElement->Properties.Num() + PropIndex]);
			}
		}

		OutScene.SourcePath = Filename;
		OutScene.SourceFormat = TEXT("CompressedPLY");
		OutScene.SourceVersion = TEXT("PlayCanvasSuperSplat");
		OutScene.SourceBytes = Bytes.Num();
		OutScene.SourcePropertyCount = ChunkElement->Properties.Num() + VertexElement->Properties.Num();
		OutScene.bHasRotation = true;
		OutScene.Splats.SetNum(VertexElement->Count);

		for (int32 SplatIndex = 0; SplatIndex < VertexElement->Count; ++SplatIndex)
		{
			const int32 SourceChunkIndex = FMath::Clamp(SplatIndex / CompressedPlySourceChunkSize, 0, ChunkElement->Count - 1);
			const float* Chunk = &ChunkData[SourceChunkIndex * ChunkElement->Properties.Num()];
			const int64 VertexOffset = VertexElement->DataOffset + static_cast<int64>(SplatIndex) * VertexElement->RecordSize;

			uint32 PackedPosition = 0, PackedRotation = 0, PackedScale = 0, PackedColor = 0;
			ReadUInt32LE(Bytes, VertexOffset + VertexElement->Properties[PackedPositionIndex].Offset, PackedPosition);
			ReadUInt32LE(Bytes, VertexOffset + VertexElement->Properties[PackedRotationIndex].Offset, PackedRotation);
			ReadUInt32LE(Bytes, VertexOffset + VertexElement->Properties[PackedScaleIndex].Offset, PackedScale);
			ReadUInt32LE(Bytes, VertexOffset + VertexElement->Properties[PackedColorIndex].Offset, PackedColor);

			const FVector3f PositionN = Unpack111011(PackedPosition);
			const FVector3f ScaleN = Unpack111011(PackedScale);
			FDecodedSplat& Splat = OutScene.Splats[SplatIndex];
			Splat.Position = FVector3f(
				FMath::Lerp(Chunk[0], Chunk[3], PositionN.X),
				FMath::Lerp(Chunk[1], Chunk[4], PositionN.Y),
				FMath::Lerp(Chunk[2], Chunk[5], PositionN.Z));
			Splat.Scale = FVector3f(
				FMath::Exp(FMath::Lerp(Chunk[6], Chunk[9], ScaleN.X)),
				FMath::Exp(FMath::Lerp(Chunk[7], Chunk[10], ScaleN.Y)),
				FMath::Exp(FMath::Lerp(Chunk[8], Chunk[11], ScaleN.Z)));
			Splat.Rotation = UnpackCompressedPlyRotation(PackedRotation);
			Splat.Color = UnpackCompressedPlyColor(PackedColor, Chunk);
			Splat.Opacity = Splat.Color.A;
		}
		return true;
	}

	static bool InflateRaw(const uint8* InData, int32 InSize, int32 UncompressedSize, TArray<uint8>& OutData, FString& OutError)
	{
		OutData.SetNumUninitialized(UncompressedSize);
		z_stream Stream;
		FMemory::Memzero(Stream);
		Stream.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(InData));
		Stream.avail_in = InSize;
		Stream.next_out = reinterpret_cast<Bytef*>(OutData.GetData());
		Stream.avail_out = UncompressedSize;
		if (inflateInit2(&Stream, -MAX_WBITS) != Z_OK)
		{
			OutError = TEXT("MGS-IMP-910 Failed to initialize raw deflate decoder");
			return false;
		}
		const int Result = inflate(&Stream, Z_FINISH);
		inflateEnd(&Stream);
		if (Result != Z_STREAM_END)
		{
			OutError = FString::Printf(TEXT("MGS-IMP-910 Raw deflate failed Result=%d"), Result);
			return false;
		}
		return true;
	}

	static bool Gunzip(const TArray64<uint8>& Bytes, TArray<uint8>& OutData, FString& OutError)
	{
		z_stream Stream;
		FMemory::Memzero(Stream);
		Stream.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(Bytes.GetData()));
		Stream.avail_in = static_cast<uInt>(Bytes.Num());
		if (inflateInit2(&Stream, 16 + MAX_WBITS) != Z_OK)
		{
			OutError = TEXT("MGS-IMP-930 Failed to initialize gzip decoder");
			return false;
		}

		TArray<uint8> Buffer;
		Buffer.SetNumUninitialized(256 * 1024);
		while (true)
		{
			Stream.next_out = reinterpret_cast<Bytef*>(Buffer.GetData());
			Stream.avail_out = Buffer.Num();
			const int Result = inflate(&Stream, Z_NO_FLUSH);
			if (Result != Z_OK && Result != Z_STREAM_END)
			{
				inflateEnd(&Stream);
				OutError = FString::Printf(TEXT("MGS-IMP-930 Gzip inflate failed Result=%d"), Result);
				return false;
			}
			const int32 Written = Buffer.Num() - static_cast<int32>(Stream.avail_out);
			OutData.Append(Buffer.GetData(), Written);
			if (Result == Z_STREAM_END)
			{
				break;
			}
		}
		inflateEnd(&Stream);
		return true;
	}

	static bool ParseZip(const TArray64<uint8>& Bytes, TMap<FString, TArray<uint8>>& OutFiles, FString& OutError)
	{
		if (Bytes.Num() < 22)
		{
			OutError = TEXT("MGS-IMP-920 SOG zip is too small");
			return false;
		}
		int64 EocdOffset = INDEX_NONE;
		for (int64 Offset = Bytes.Num() - 22; Offset >= 0 && Offset >= Bytes.Num() - 65558; --Offset)
		{
			if (ReadU32LE(Bytes.GetData() + Offset) == 0x06054b50)
			{
				EocdOffset = Offset;
				break;
			}
		}
		if (EocdOffset == INDEX_NONE)
		{
			OutError = TEXT("MGS-IMP-920 SOG zip missing central directory");
			return false;
		}

		const uint16 NumFiles = ReadU16LE(Bytes.GetData() + EocdOffset + 10);
		const uint32 CdOffset = ReadU32LE(Bytes.GetData() + EocdOffset + 16);
		int64 Cursor = CdOffset;
		TArray<FZipEntry> Entries;
		for (uint16 FileIndex = 0; FileIndex < NumFiles; ++FileIndex)
		{
			if (Cursor + 46 > Bytes.Num() || ReadU32LE(Bytes.GetData() + Cursor) != 0x02014b50)
			{
				OutError = TEXT("MGS-IMP-920 Invalid SOG central directory entry");
				return false;
			}
			const uint16 FileNameLen = ReadU16LE(Bytes.GetData() + Cursor + 28);
			const uint16 ExtraLen = ReadU16LE(Bytes.GetData() + Cursor + 30);
			const uint16 CommentLen = ReadU16LE(Bytes.GetData() + Cursor + 32);
			FZipEntry& Entry = Entries.AddDefaulted_GetRef();
			Entry.CompressionMethod = ReadU16LE(Bytes.GetData() + Cursor + 10);
			Entry.CompressedSize = ReadU32LE(Bytes.GetData() + Cursor + 20);
			Entry.UncompressedSize = ReadU32LE(Bytes.GetData() + Cursor + 24);
			Entry.LocalHeaderOffset = ReadU32LE(Bytes.GetData() + Cursor + 42);
			FUTF8ToTCHAR NameUtf8(reinterpret_cast<const ANSICHAR*>(Bytes.GetData() + Cursor + 46), FileNameLen);
			Entry.Name = FString(NameUtf8.Length(), NameUtf8.Get()).Replace(TEXT("\\"), TEXT("/"));
			Cursor += 46 + FileNameLen + ExtraLen + CommentLen;
		}

		for (const FZipEntry& Entry : Entries)
		{
			const int64 LocalOffset = Entry.LocalHeaderOffset;
			if (LocalOffset + 30 > Bytes.Num() || ReadU32LE(Bytes.GetData() + LocalOffset) != 0x04034b50)
			{
				OutError = FString::Printf(TEXT("MGS-IMP-920 Invalid SOG local file header %s"), *Entry.Name);
				return false;
			}
			const uint16 FileNameLen = ReadU16LE(Bytes.GetData() + LocalOffset + 26);
			const uint16 ExtraLen = ReadU16LE(Bytes.GetData() + LocalOffset + 28);
			const int64 PayloadOffset = LocalOffset + 30 + FileNameLen + ExtraLen;
			if (PayloadOffset + Entry.CompressedSize > Bytes.Num())
			{
				OutError = FString::Printf(TEXT("MGS-IMP-920 SOG zip entry overflows file %s"), *Entry.Name);
				return false;
			}
			TArray<uint8> FileData;
			if (Entry.CompressionMethod == 0)
			{
				FileData.Append(Bytes.GetData() + PayloadOffset, Entry.CompressedSize);
			}
			else if (Entry.CompressionMethod == 8)
			{
				if (!InflateRaw(Bytes.GetData() + PayloadOffset, Entry.CompressedSize, Entry.UncompressedSize, FileData, OutError))
				{
					return false;
				}
			}
			else
			{
				OutError = FString::Printf(TEXT("MGS-IMP-920 Unsupported SOG zip compression method %d for %s"), Entry.CompressionMethod, *Entry.Name);
				return false;
			}
			OutFiles.Add(Entry.Name, MoveTemp(FileData));
		}
		return true;
	}

	static bool DecodeImageToRgba(const TArray<uint8>& Bytes, const FString& Name, FImageRgba8& OutImage, FString& OutError)
	{
		IImageWrapperModule& ImageWrapperModule = FModuleManager::LoadModuleChecked<IImageWrapperModule>(TEXT("ImageWrapper"));
		const EImageFormat Format = ImageWrapperModule.DetectImageFormat(Bytes.GetData(), Bytes.Num());
		if (Format != EImageFormat::Invalid)
		{
			TSharedPtr<IImageWrapper> Wrapper = ImageWrapperModule.CreateImageWrapper(Format);
			if (Wrapper.IsValid() && Wrapper->SetCompressed(Bytes.GetData(), Bytes.Num()))
			{
				TArray<uint8> Raw;
				if (Wrapper->GetRaw(ERGBFormat::RGBA, 8, Raw))
				{
					OutImage.Width = Wrapper->GetWidth();
					OutImage.Height = Wrapper->GetHeight();
					OutImage.Rgba = MoveTemp(Raw);
					return true;
				}
			}
		}

#if PLATFORM_WINDOWS
		if (!Name.EndsWith(TEXT(".webp"), ESearchCase::IgnoreCase))
		{
			OutError = FString::Printf(TEXT("MGS-IMP-921 Unsupported image format %s"), *Name);
			return false;
		}

		IWICImagingFactory* Factory = nullptr;
		HRESULT Hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&Factory));
		if (FAILED(Hr) || Factory == nullptr)
		{
			OutError = TEXT("MGS-IMP-921 Windows WIC factory unavailable for WebP decode");
			return false;
		}

		IWICStream* Stream = nullptr;
		Hr = Factory->CreateStream(&Stream);
		if (SUCCEEDED(Hr))
		{
			Hr = Stream->InitializeFromMemory(const_cast<BYTE*>(reinterpret_cast<const BYTE*>(Bytes.GetData())), Bytes.Num());
		}
		IWICBitmapDecoder* Decoder = nullptr;
		if (SUCCEEDED(Hr))
		{
			Hr = Factory->CreateDecoderFromStream(Stream, nullptr, WICDecodeMetadataCacheOnLoad, &Decoder);
		}
		IWICBitmapFrameDecode* Frame = nullptr;
		if (SUCCEEDED(Hr))
		{
			Hr = Decoder->GetFrame(0, &Frame);
		}
		IWICFormatConverter* Converter = nullptr;
		if (SUCCEEDED(Hr))
		{
			Hr = Factory->CreateFormatConverter(&Converter);
		}
		if (SUCCEEDED(Hr))
		{
			Hr = Converter->Initialize(Frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
		}
		UINT Width = 0, Height = 0;
		if (SUCCEEDED(Hr))
		{
			Hr = Converter->GetSize(&Width, &Height);
		}
		if (SUCCEEDED(Hr))
		{
			OutImage.Width = static_cast<int32>(Width);
			OutImage.Height = static_cast<int32>(Height);
			OutImage.Rgba.SetNumUninitialized(OutImage.Width * OutImage.Height * 4);
			Hr = Converter->CopyPixels(nullptr, Width * 4, OutImage.Rgba.Num(), OutImage.Rgba.GetData());
		}
		if (Converter) { Converter->Release(); }
		if (Frame) { Frame->Release(); }
		if (Decoder) { Decoder->Release(); }
		if (Stream) { Stream->Release(); }
		Factory->Release();
		if (FAILED(Hr))
		{
			OutError = FString::Printf(TEXT("MGS-IMP-921 Failed to decode WebP image %s via Windows WIC. Install the WebP image extension or import converted PLY."), *Name);
			return false;
		}
		return true;
#else
		OutError = FString::Printf(TEXT("MGS-IMP-921 WebP SOG decode is currently implemented for Windows editor only: %s"), *Name);
		return false;
#endif
	}

	static bool GetJsonNumberArray(const TSharedPtr<FJsonObject>& Object, const TCHAR* Field, TArray<double>& OutValues)
	{
		const TArray<TSharedPtr<FJsonValue>>* Array = nullptr;
		if (!Object.IsValid() || !Object->TryGetArrayField(Field, Array))
		{
			return false;
		}
		OutValues.Reset(Array->Num());
		for (const TSharedPtr<FJsonValue>& Value : *Array)
		{
			OutValues.Add(Value->AsNumber());
		}
		return true;
	}

	static bool GetJsonStringArray(const TSharedPtr<FJsonObject>& Object, const TCHAR* Field, TArray<FString>& OutValues)
	{
		const TArray<TSharedPtr<FJsonValue>>* Array = nullptr;
		if (!Object.IsValid() || !Object->TryGetArrayField(Field, Array))
		{
			return false;
		}
		OutValues.Reset(Array->Num());
		for (const TSharedPtr<FJsonValue>& Value : *Array)
		{
			OutValues.Add(Value->AsString());
		}
		return true;
	}

	static const TArray<uint8>* FindSogFile(const TMap<FString, TArray<uint8>>& Files, const FString& MetaName, const FString& Name)
	{
		if (const TArray<uint8>* Direct = Files.Find(Name))
		{
			return Direct;
		}
		FString Prefix;
		if (MetaName.Split(TEXT("/"), &Prefix, nullptr, ESearchCase::IgnoreCase, ESearchDir::FromEnd))
		{
			const FString WithPrefix = Prefix / Name;
			if (const TArray<uint8>* Prefixed = Files.Find(WithPrefix))
			{
				return Prefixed;
			}
		}
		return nullptr;
	}

	static bool DecodeSog(const TArray64<uint8>& Bytes, const FString& Filename, FDecodedScene& OutScene, FString& OutError)
	{
		TMap<FString, TArray<uint8>> Files;
		if (!ParseZip(Bytes, Files, OutError))
		{
			return false;
		}

		FString MetaName;
		for (const TPair<FString, TArray<uint8>>& Pair : Files)
		{
			if (Pair.Key.EndsWith(TEXT("meta.json"), ESearchCase::IgnoreCase))
			{
				MetaName = Pair.Key;
				break;
			}
		}
		if (MetaName.IsEmpty())
		{
			OutError = TEXT("MGS-IMP-922 SOG missing meta.json");
			return false;
		}

		FUTF8ToTCHAR MetaUtf8(reinterpret_cast<const ANSICHAR*>(Files[MetaName].GetData()), Files[MetaName].Num());
		const FString MetaText(MetaUtf8.Length(), MetaUtf8.Get());
		TSharedPtr<FJsonObject> Root;
		const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(MetaText);
		if (!FJsonSerializer::Deserialize(Reader, Root) || !Root.IsValid())
		{
			OutError = TEXT("MGS-IMP-922 Failed to parse SOG meta.json");
			return false;
		}

		double VersionNumber = 0.0;
		if (!Root->TryGetNumberField(TEXT("version"), VersionNumber))
		{
			OutError = TEXT("MGS-IMP-922 SOG meta.json missing version; v1 SOG is not enabled in this importer pass");
			return false;
		}
		const int32 Version = static_cast<int32>(VersionNumber);
		if (Version != 2)
		{
			OutError = FString::Printf(TEXT("MGS-IMP-922 Only SOG v2 is supported in this importer pass, found version %d"), Version);
			return false;
		}
		double CountNumber = 0.0;
		if (!Root->TryGetNumberField(TEXT("count"), CountNumber))
		{
			OutError = TEXT("MGS-IMP-922 SOG meta.json missing count");
			return false;
		}
		const int32 Count = static_cast<int32>(CountNumber);
		if (Count <= 0)
		{
			OutError = TEXT("MGS-IMP-922 SOG count is invalid");
			return false;
		}

		const TSharedPtr<FJsonObject>* MeansObj = nullptr;
		const TSharedPtr<FJsonObject>* ScalesObj = nullptr;
		const TSharedPtr<FJsonObject>* QuatsObj = nullptr;
		const TSharedPtr<FJsonObject>* Sh0Obj = nullptr;
		if (!Root->TryGetObjectField(TEXT("means"), MeansObj)
			|| !Root->TryGetObjectField(TEXT("scales"), ScalesObj)
			|| !Root->TryGetObjectField(TEXT("quats"), QuatsObj)
			|| !Root->TryGetObjectField(TEXT("sh0"), Sh0Obj))
		{
			OutError = TEXT("MGS-IMP-922 SOG meta.json missing means/scales/quats/sh0");
			return false;
		}

		TArray<double> MeansMins, MeansMaxs, ScalesCodebook, Sh0Codebook;
		TArray<FString> MeansFiles, ScalesFiles, QuatFiles, Sh0Files;
		if (!GetJsonNumberArray(*MeansObj, TEXT("mins"), MeansMins) || MeansMins.Num() < 3
			|| !GetJsonNumberArray(*MeansObj, TEXT("maxs"), MeansMaxs) || MeansMaxs.Num() < 3
			|| !GetJsonStringArray(*MeansObj, TEXT("files"), MeansFiles) || MeansFiles.Num() < 2
			|| !GetJsonNumberArray(*ScalesObj, TEXT("codebook"), ScalesCodebook) || ScalesCodebook.Num() < 256
			|| !GetJsonStringArray(*ScalesObj, TEXT("files"), ScalesFiles) || ScalesFiles.Num() < 1
			|| !GetJsonStringArray(*QuatsObj, TEXT("files"), QuatFiles) || QuatFiles.Num() < 1
			|| !GetJsonNumberArray(*Sh0Obj, TEXT("codebook"), Sh0Codebook) || Sh0Codebook.Num() < 256
			|| !GetJsonStringArray(*Sh0Obj, TEXT("files"), Sh0Files) || Sh0Files.Num() < 1)
		{
			OutError = TEXT("MGS-IMP-922 SOG meta.json has incomplete v2 fields");
			return false;
		}

		auto DecodeNamedImage = [&](const FString& Name, FImageRgba8& OutImage) -> bool
		{
			const TArray<uint8>* File = FindSogFile(Files, MetaName, Name);
			if (!File)
			{
				OutError = FString::Printf(TEXT("MGS-IMP-922 SOG missing image %s"), *Name);
				return false;
			}
			return DecodeImageToRgba(*File, Name, OutImage, OutError);
		};

		FImageRgba8 MeansL, MeansU, Scales, Quats, Sh0Image;
		if (!DecodeNamedImage(MeansFiles[0], MeansL)
			|| !DecodeNamedImage(MeansFiles[1], MeansU)
			|| !DecodeNamedImage(ScalesFiles[0], Scales)
			|| !DecodeNamedImage(QuatFiles[0], Quats)
			|| !DecodeNamedImage(Sh0Files[0], Sh0Image))
		{
			return false;
		}
		if (MeansL.Rgba.Num() < Count * 4 || MeansU.Rgba.Num() < Count * 4 || Scales.Rgba.Num() < Count * 4 || Quats.Rgba.Num() < Count * 4 || Sh0Image.Rgba.Num() < Count * 4)
		{
			OutError = TEXT("MGS-IMP-922 SOG image payload is smaller than count");
			return false;
		}

		OutScene.SourcePath = Filename;
		OutScene.SourceFormat = TEXT("SOG");
		OutScene.SourceVersion = TEXT("2");
		OutScene.SourceBytes = Bytes.Num();
		OutScene.SourcePropertyCount = 14;
		OutScene.bHasRotation = true;
		OutScene.Splats.SetNum(Count);
		if (Root->HasField(TEXT("shN")))
		{
			OutScene.DroppedShBands = 1;
			OutScene.Warnings.Add(TEXT("SOG SH bands beyond SH0 were present and dropped for Tier 0 cooked payload"));
		}

		const float Sqrt2 = FMath::Sqrt(2.0f);
		for (int32 Index = 0; Index < Count; ++Index)
		{
			const int32 I4 = Index * 4;
			const float Fx = static_cast<float>(MeansL.Rgba[I4 + 0] + (MeansU.Rgba[I4 + 0] << 8)) / 65535.0f;
			const float Fy = static_cast<float>(MeansL.Rgba[I4 + 1] + (MeansU.Rgba[I4 + 1] << 8)) / 65535.0f;
			const float Fz = static_cast<float>(MeansL.Rgba[I4 + 2] + (MeansU.Rgba[I4 + 2] << 8)) / 65535.0f;
			auto DecodeMean = [](float Min, float Max, float T)
			{
				const float V = FMath::Lerp(Min, Max, T);
				return FMath::Sign(V) * (FMath::Exp(FMath::Abs(V)) - 1.0f);
			};

			const float A = (static_cast<float>(Quats.Rgba[I4 + 0]) / 255.0f - 0.5f) * Sqrt2;
			const float B = (static_cast<float>(Quats.Rgba[I4 + 1]) / 255.0f - 0.5f) * Sqrt2;
			const float C = (static_cast<float>(Quats.Rgba[I4 + 2]) / 255.0f - 0.5f) * Sqrt2;
			const float D = FMath::Sqrt(FMath::Max(0.0f, 1.0f - (A * A + B * B + C * C)));
			const int32 Mode = static_cast<int32>(Quats.Rgba[I4 + 3]) - 252;

			FDecodedSplat& Splat = OutScene.Splats[Index];
			Splat.Position = FVector3f(
				DecodeMean(MeansMins[0], MeansMaxs[0], Fx),
				DecodeMean(MeansMins[1], MeansMaxs[1], Fy),
				DecodeMean(MeansMins[2], MeansMaxs[2], Fz));
			Splat.Scale = FVector3f(
				FMath::Exp(static_cast<float>(ScalesCodebook[Scales.Rgba[I4 + 0]])) * SogScaleCodebookMultiplier,
				FMath::Exp(static_cast<float>(ScalesCodebook[Scales.Rgba[I4 + 1]])) * SogScaleCodebookMultiplier,
				FMath::Exp(static_cast<float>(ScalesCodebook[Scales.Rgba[I4 + 2]])) * SogScaleCodebookMultiplier);
			switch (Mode)
			{
			case 0: Splat.Rotation = NormalizeQuaternionOrIdentity(D, A, B, C); break;
			case 1: Splat.Rotation = NormalizeQuaternionOrIdentity(A, D, B, C); break;
			case 2: Splat.Rotation = NormalizeQuaternionOrIdentity(A, B, D, C); break;
			default: Splat.Rotation = NormalizeQuaternionOrIdentity(A, B, C, D); break;
			}
			Splat.Color = FLinearColor(
				FMath::Clamp(0.5f + SH0 * static_cast<float>(Sh0Codebook[Sh0Image.Rgba[I4 + 0]]), 0.0f, 1.0f),
				FMath::Clamp(0.5f + SH0 * static_cast<float>(Sh0Codebook[Sh0Image.Rgba[I4 + 1]]), 0.0f, 1.0f),
				FMath::Clamp(0.5f + SH0 * static_cast<float>(Sh0Codebook[Sh0Image.Rgba[I4 + 2]]), 0.0f, 1.0f),
				static_cast<float>(Sh0Image.Rgba[I4 + 3]) / 255.0f);
			Splat.Opacity = Splat.Color.A;
		}
		return true;
	}

	static FVector4f DecodeSpzV3Quaternion(const uint8* Bytes)
	{
		const uint32 Packed = ReadU32LE(Bytes);
		const int32 LargestIndex = static_cast<int32>(Packed >> 30);
		uint32 Remaining = Packed;
		const uint32 ValueMask = (1u << 9) - 1u;
		const float MaxValue = 1.0f / FMath::Sqrt(2.0f);
		float Q[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		float SumSquares = 0.0f;
		for (int32 Component = 3; Component >= 0; --Component)
		{
			if (Component != LargestIndex)
			{
				const float Value = MaxValue * (static_cast<float>(Remaining & ValueMask) / static_cast<float>(ValueMask));
				const bool bNegative = ((Remaining >> 9) & 0x1u) != 0;
				Q[Component] = bNegative ? -Value : Value;
				SumSquares += Q[Component] * Q[Component];
				Remaining >>= 10;
			}
		}
		Q[LargestIndex] = FMath::Sqrt(FMath::Max(0.0f, 1.0f - SumSquares));
		return NormalizeQuaternionOrIdentity(Q[0], Q[1], Q[2], Q[3]);
	}

	static bool DecodeSpz(const TArray64<uint8>& Bytes, const FString& Filename, FDecodedScene& OutScene, FString& OutError)
	{
		TArray<uint8> Raw;
		if (!Gunzip(Bytes, Raw, OutError))
		{
			return false;
		}
		if (Raw.Num() < 16 || ReadU32LE(Raw.GetData()) != SpzMagic)
		{
			OutError = TEXT("MGS-IMP-931 Invalid SPZ NGSP header");
			return false;
		}
		const uint32 Version = ReadU32LE(Raw.GetData() + 4);
		if (Version != 3)
		{
			OutError = FString::Printf(TEXT("MGS-IMP-931 Only SPZ v3 is supported in this importer pass, found version %u"), Version);
			return false;
		}
		const int32 Count = static_cast<int32>(ReadU32LE(Raw.GetData() + 8));
		const uint8 ShDegree = Raw[12];
		const uint8 FractionalBits = Raw[13];
		const uint8 Flags = Raw[14];
		if (Count <= 0)
		{
			OutError = TEXT("MGS-IMP-931 SPZ count is invalid");
			return false;
		}

		const int64 RequiredBytes = 16
			+ static_cast<int64>(Count) * 9
			+ static_cast<int64>(Count)
			+ static_cast<int64>(Count) * 3
			+ static_cast<int64>(Count) * 3
			+ static_cast<int64>(Count) * 4
			+ static_cast<int64>(Count) * (ShDegree == 0 ? 0 : 3 * (ShDegree == 1 ? 3 : (ShDegree == 2 ? 8 : 15)));
		if (RequiredBytes > Raw.Num())
		{
			OutError = TEXT("MGS-IMP-931 SPZ payload ended before required sections");
			return false;
		}

		OutScene.SourcePath = Filename;
		OutScene.SourceFormat = TEXT("SPZ");
		OutScene.SourceVersion = TEXT("3");
		OutScene.SourceBytes = Bytes.Num();
		OutScene.SourcePropertyCount = 14;
		OutScene.bHasRotation = true;
		OutScene.DroppedShBands = ShDegree;
		if (ShDegree > 0)
		{
			OutScene.Warnings.Add(FString::Printf(TEXT("SPZ SH degree %d data was present and dropped for Tier 0 cooked payload"), ShDegree));
		}
		if ((Flags & 0x80) != 0)
		{
			OutScene.Warnings.Add(TEXT("SPZ LoD extension was present and ignored; plugin builds its own mobile chunk metadata"));
		}
		OutScene.Splats.SetNum(Count);

		int64 Cursor = 16;
		const uint8* Centers = Raw.GetData() + Cursor; Cursor += static_cast<int64>(Count) * 9;
		const uint8* Alphas = Raw.GetData() + Cursor; Cursor += Count;
		const uint8* Rgb = Raw.GetData() + Cursor; Cursor += static_cast<int64>(Count) * 3;
		const uint8* Scales = Raw.GetData() + Cursor; Cursor += static_cast<int64>(Count) * 3;
		const uint8* Quats = Raw.GetData() + Cursor;
		const float Fixed = static_cast<float>(1u << FractionalBits);
		const float RgbScale = SH0 / 0.15f;

		for (int32 Index = 0; Index < Count; ++Index)
		{
			const int32 I3 = Index * 3;
			const int32 I9 = Index * 9;
			FDecodedSplat& Splat = OutScene.Splats[Index];
			Splat.Position = FVector3f(
				static_cast<float>(ReadI24LE(Centers + I9 + 0)) / Fixed,
				static_cast<float>(ReadI24LE(Centers + I9 + 3)) / Fixed,
				static_cast<float>(ReadI24LE(Centers + I9 + 6)) / Fixed);
			Splat.Opacity = static_cast<float>(Alphas[Index]) / 255.0f;
			Splat.Color = FLinearColor(
				FMath::Clamp((static_cast<float>(Rgb[I3 + 0]) / 255.0f - 0.5f) * RgbScale + 0.5f, 0.0f, 1.0f),
				FMath::Clamp((static_cast<float>(Rgb[I3 + 1]) / 255.0f - 0.5f) * RgbScale + 0.5f, 0.0f, 1.0f),
				FMath::Clamp((static_cast<float>(Rgb[I3 + 2]) / 255.0f - 0.5f) * RgbScale + 0.5f, 0.0f, 1.0f),
				Splat.Opacity);
			Splat.Scale = FVector3f(
				FMath::Exp(static_cast<float>(Scales[I3 + 0]) / 16.0f - 10.0f),
				FMath::Exp(static_cast<float>(Scales[I3 + 1]) / 16.0f - 10.0f),
				FMath::Exp(static_cast<float>(Scales[I3 + 2]) / 16.0f - 10.0f));
			Splat.Rotation = DecodeSpzV3Quaternion(Quats + Index * 4);
		}
		return true;
	}
}

UMobileGaussianSplattingPlyFactory::UMobileGaussianSplattingPlyFactory()
{
	Formats.Add(TEXT("ply;Mobile Gaussian Splatting PLY"));
	Formats.Add(TEXT("sog;Mobile Gaussian Splatting SOG"));
	Formats.Add(TEXT("spz;Mobile Gaussian Splatting SPZ"));
	SupportedClass = UGaussianSplatMobileAsset::StaticClass();
	bCreateNew = false;
	bEditorImport = true;
}

bool UMobileGaussianSplattingPlyFactory::FactoryCanImport(const FString& Filename)
{
	const FString Extension = FPaths::GetExtension(Filename).ToLower();
	return Extension == TEXT("ply") || Extension == TEXT("sog") || Extension == TEXT("spz");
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
	using namespace MobileGSImport;

	bOutOperationCanceled = false;

#if PLATFORM_WINDOWS
	// WIC initialization is harmless if already initialized by the editor.
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif

	TArray64<uint8> Bytes;
	if (!FFileHelper::LoadFileToArray(Bytes, *Filename))
	{
		UE_LOG(LogTemp, Error, TEXT("MGS-IMP-900 Failed to read Filename=%s"), *Filename);
		return nullptr;
	}

	FDecodedScene Scene;
	FString Error;
	const FString Extension = FPaths::GetExtension(Filename).ToLower();
	bool bDecoded = false;
	if (Extension == TEXT("ply"))
	{
		FPlyHeader Header;
		if (!ParsePlyHeader(Bytes, Header, Error))
		{
			UE_LOG(LogTemp, Error, TEXT("%s Filename=%s"), *Error, *Filename);
			return nullptr;
		}
		bDecoded = IsCompressedPly(Header)
			? DecodeCompressedPly(Bytes, Filename, Header, Scene, Error)
			: DecodeStandardPly(Bytes, Filename, Header, Scene, Error);
	}
	else if (Extension == TEXT("sog"))
	{
		bDecoded = DecodeSog(Bytes, Filename, Scene, Error);
	}
	else if (Extension == TEXT("spz"))
	{
		bDecoded = DecodeSpz(Bytes, Filename, Scene, Error);
	}
	else
	{
		Error = FString::Printf(TEXT("MGS-IMP-900 Unsupported extension .%s"), *Extension);
	}

	if (!bDecoded)
	{
		UE_LOG(LogTemp, Error, TEXT("%s Filename=%s"), *Error, *Filename);
		return nullptr;
	}
	if (Scene.Splats.Num() == 0)
	{
		UE_LOG(LogTemp, Error, TEXT("MGS-IMP-904 Decoded source had zero splats Filename=%s"), *Filename);
		return nullptr;
	}

	return BuildAssetFromDecodedScene(Scene, InClass, InParent, InName, Flags);
}
