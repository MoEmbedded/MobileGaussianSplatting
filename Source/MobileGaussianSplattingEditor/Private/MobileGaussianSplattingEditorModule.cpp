#include "Modules/ModuleManager.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "Editor.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "MaterialDomain.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant2Vector.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionSphereMask.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionVertexColor.h"
#include "HAL/FileManager.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"

class FMobileGaussianSplattingEditorModule final : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		EnsureGaussianMaterial();
	}

private:
	static void EnsureGaussianMaterial()
	{
		const FString PackageName = TEXT("/MobileGaussianSplatting/Materials/M_MobileGSGaussianV2");
		if (FindObject<UMaterial>(nullptr, *PackageName) != nullptr || LoadObject<UMaterial>(nullptr, *FString::Printf(TEXT("%s.M_MobileGSGaussianV2"), *PackageName)) != nullptr)
		{
			return;
		}

		UPackage* Package = CreatePackage(*PackageName);
		if (Package == nullptr)
		{
			return;
		}

		UMaterial* Material = NewObject<UMaterial>(Package, TEXT("M_MobileGSGaussianV2"), RF_Public | RF_Standalone | RF_Transactional);
		if (Material == nullptr)
		{
			return;
		}

		Material->MaterialDomain = MD_Surface;
		Material->BlendMode = BLEND_Translucent;
		Material->SetShadingModel(MSM_Unlit);
		Material->TwoSided = true;
		Material->bDisableDepthTest = false;
		Material->bUsedWithInstancedStaticMeshes = true;

		UMaterialExpressionVertexColor* VertexColor = Cast<UMaterialExpressionVertexColor>(
			UMaterialEditingLibrary::CreateMaterialExpression(Material, UMaterialExpressionVertexColor::StaticClass(), -640, -80));
		UMaterialExpressionTextureCoordinate* TexCoord = Cast<UMaterialExpressionTextureCoordinate>(
			UMaterialEditingLibrary::CreateMaterialExpression(Material, UMaterialExpressionTextureCoordinate::StaticClass(), -840, 180));
		UMaterialExpressionConstant2Vector* Center = Cast<UMaterialExpressionConstant2Vector>(
			UMaterialEditingLibrary::CreateMaterialExpression(Material, UMaterialExpressionConstant2Vector::StaticClass(), -640, 260));
		UMaterialExpressionConstant* Radius = Cast<UMaterialExpressionConstant>(
			UMaterialEditingLibrary::CreateMaterialExpression(Material, UMaterialExpressionConstant::StaticClass(), -640, 360));
		UMaterialExpressionConstant* Hardness = Cast<UMaterialExpressionConstant>(
			UMaterialEditingLibrary::CreateMaterialExpression(Material, UMaterialExpressionConstant::StaticClass(), -640, 460));
		UMaterialExpressionSphereMask* SphereMask = Cast<UMaterialExpressionSphereMask>(
			UMaterialEditingLibrary::CreateMaterialExpression(Material, UMaterialExpressionSphereMask::StaticClass(), -420, 230));
		UMaterialExpressionMultiply* OpacityMultiply = Cast<UMaterialExpressionMultiply>(
			UMaterialEditingLibrary::CreateMaterialExpression(Material, UMaterialExpressionMultiply::StaticClass(), -160, 180));
		UMaterialExpressionMultiply* EmissiveMultiply = Cast<UMaterialExpressionMultiply>(
			UMaterialEditingLibrary::CreateMaterialExpression(Material, UMaterialExpressionMultiply::StaticClass(), -160, -80));

		if (VertexColor == nullptr || TexCoord == nullptr || Center == nullptr || Radius == nullptr || Hardness == nullptr || SphereMask == nullptr || OpacityMultiply == nullptr || EmissiveMultiply == nullptr)
		{
			return;
		}

		Center->R = 0.5f;
		Center->G = 0.5f;
		Radius->R = 0.5f;
		Hardness->R = 0.45f;
		SphereMask->AttenuationRadius = 0.5f;
		SphereMask->HardnessPercent = 45.0f;

		UMaterialEditingLibrary::ConnectMaterialExpressions(TexCoord, TEXT(""), SphereMask, TEXT("A"));
		UMaterialEditingLibrary::ConnectMaterialExpressions(Center, TEXT(""), SphereMask, TEXT("B"));
		UMaterialEditingLibrary::ConnectMaterialExpressions(Radius, TEXT(""), SphereMask, TEXT("Radius"));
		UMaterialEditingLibrary::ConnectMaterialExpressions(Hardness, TEXT(""), SphereMask, TEXT("Hardness"));
		UMaterialEditingLibrary::ConnectMaterialExpressions(VertexColor, TEXT("A"), OpacityMultiply, TEXT("A"));
		UMaterialEditingLibrary::ConnectMaterialExpressions(SphereMask, TEXT(""), OpacityMultiply, TEXT("B"));
		UMaterialEditingLibrary::ConnectMaterialExpressions(VertexColor, TEXT(""), EmissiveMultiply, TEXT("A"));
		UMaterialEditingLibrary::ConnectMaterialExpressions(SphereMask, TEXT(""), EmissiveMultiply, TEXT("B"));
		UMaterialEditingLibrary::ConnectMaterialProperty(EmissiveMultiply, TEXT(""), MP_EmissiveColor);
		UMaterialEditingLibrary::ConnectMaterialProperty(OpacityMultiply, TEXT(""), MP_Opacity);

		FAssetRegistryModule::AssetCreated(Material);
		Package->MarkPackageDirty();

		FString PackageFileName;
		if (FPackageName::TryConvertLongPackageNameToFilename(PackageName, PackageFileName, FPackageName::GetAssetPackageExtension()))
		{
			IFileManager::Get().MakeDirectory(*FPaths::GetPath(PackageFileName), true);
			FSavePackageArgs SaveArgs;
			SaveArgs.TopLevelFlags = RF_Public | RF_Standalone;
			SaveArgs.SaveFlags = SAVE_NoError;
			UPackage::SavePackage(Package, Material, *PackageFileName, SaveArgs);
		}
	}
};

IMPLEMENT_MODULE(FMobileGaussianSplattingEditorModule, MobileGaussianSplattingEditor)
