#pragma once

#include "Factories/Factory.h"
#include "MobileGaussianSplattingPlyFactory.generated.h"

UCLASS()
class UMobileGaussianSplattingPlyFactory : public UFactory
{
	GENERATED_BODY()

public:
	UMobileGaussianSplattingPlyFactory();

	virtual bool FactoryCanImport(const FString& Filename) override;

	virtual UObject* FactoryCreateFile(
		UClass* InClass,
		UObject* InParent,
		FName InName,
		EObjectFlags Flags,
		const FString& Filename,
		const TCHAR* Parms,
		FFeedbackContext* Warn,
		bool& bOutOperationCanceled) override;
};
