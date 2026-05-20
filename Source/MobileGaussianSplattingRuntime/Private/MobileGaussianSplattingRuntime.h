#pragma once

#include "CoreMinimal.h"
#include "Modules/ModuleManager.h"

DECLARE_LOG_CATEGORY_EXTERN(LogMobileGS, Log, All);
DECLARE_LOG_CATEGORY_EXTERN(LogMobileGSAsset, Log, All);
DECLARE_LOG_CATEGORY_EXTERN(LogMobileGSRender, Log, All);
DECLARE_LOG_CATEGORY_EXTERN(LogMobileGSAndroid, Log, All);
DECLARE_LOG_CATEGORY_EXTERN(LogMobileGSObs, Log, All);

class FMobileGaussianSplattingRuntimeModule final : public IModuleInterface
{
public:
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;

	static FMobileGaussianSplattingRuntimeModule* Get();

	void AddBreadcrumb(const TCHAR* EventId, const TCHAR* Phase, const FString& Message);
	void RecordEvent(const TCHAR* EventId, const TCHAR* Phase, const FString& Message);
	void RecordRunSummary(const FString& Summary);
	FString BuildDiagnosticsSummary() const;
	FString BuildPolicySummary() const;

private:
	void RegisterShaderDirectory();
	void RegisterRenderDelegate();
	void UnregisterRenderDelegate();
	void LoadRuntimeOverridesFromFile();
	void LogStartupFacts();
	void WriteSessionJournal(const FString& EventId, const FString& Message) const;
	void WriteRunSummary(const FString& Summary) const;
	void EmitAndroidLog(const TCHAR* EventId, const TCHAR* Message) const;

	struct FBreadcrumb
	{
		FString EventId;
		FString Phase;
		FString Message;
		double TimeSeconds = 0.0;
		uint64 FrameNumber = 0;
	};

	mutable FCriticalSection BreadcrumbsCriticalSection;
	TArray<FBreadcrumb> Breadcrumbs;
	int32 NextBreadcrumbIndex = 0;
	FDelegateHandle PostOpaqueRenderDelegateHandle;
};
