param(
	[string]$PackageName = "com.YourCompany.MostOptimizedAndroid",
	[string]$OutputRoot = ".\Artifacts\AndroidRuns",
	[switch]$CapturePerfetto,
	[int]$PerfettoSeconds = 20
)

$timestamp = Get-Date -Format "yyyyMMdd_HHmmss"
$device = (& adb shell getprop ro.product.model 2>$null) -replace '[^\w.-]', '_'
if ([string]::IsNullOrWhiteSpace($device)) {
	$device = "unknown_device"
}

$runDir = Join-Path $OutputRoot "${timestamp}_${device}_${PackageName}"
New-Item -ItemType Directory -Force -Path $runDir | Out-Null

& adb devices | Out-File (Join-Path $runDir "adb_devices.txt")
& adb shell getprop | Out-File (Join-Path $runDir "device_props.txt")
& adb shell dumpsys package $PackageName | Out-File (Join-Path $runDir "package_info.txt")
& adb logcat -d -v threadtime | Out-File (Join-Path $runDir "logcat_raw.txt")
& adb logcat -d -v threadtime MobileGS:* UE:* AndroidRuntime:* ActivityManager:* PackageManager:* libc:* Vulkan:* *:S | Out-File (Join-Path $runDir "logcat_filtered.txt")

$mobileGSRoot = "/sdcard/Android/data/$PackageName/files/MobileGS"
& adb shell "cat $mobileGSRoot/mobilegs_session_journal.txt 2>/dev/null" | Out-File (Join-Path $runDir "mobilegs_session_journal.txt")
& adb shell "cat $mobileGSRoot/mobilegs_run_summary.txt 2>/dev/null" | Out-File (Join-Path $runDir "mobilegs_run_summary.txt")

$perfettoPath = ""
if ($CapturePerfetto) {
	$perfettoPath = "/data/misc/perfetto-traces/mobilegs_$timestamp.perfetto-trace"
	$config = @"
buffers: { size_kb: 32768 fill_policy: RING_BUFFER }
data_sources: {
  config {
    name: "linux.ftrace"
    ftrace_config {
      ftrace_events: "sched/sched_switch"
      ftrace_events: "sched/sched_wakeup"
      ftrace_events: "power/gpu_frequency"
      ftrace_events: "power/cpu_frequency"
      atrace_categories: "gfx"
      atrace_categories: "view"
      atrace_categories: "sched"
      atrace_categories: "freq"
      atrace_apps: "$PackageName"
    }
  }
}
data_sources: { config { name: "linux.process_stats" process_stats_config { scan_all_processes_on_start: true } } }
data_sources: { config { name: "android.log" android_log_config { log_ids: LID_DEFAULT log_ids: LID_CRASH log_ids: LID_SYSTEM } } }
duration_ms: $($PerfettoSeconds * 1000)
"@
	$configPath = Join-Path $runDir "perfetto_mobilegs_config.pbtxt"
	$config | Out-File -Encoding ascii $configPath
	& adb push $configPath /data/local/tmp/mobilegs_perfetto_config.pbtxt | Out-File (Join-Path $runDir "perfetto_push.txt")
	& adb shell "cat /data/local/tmp/mobilegs_perfetto_config.pbtxt | perfetto --txt -c - -o $perfettoPath" | Out-File (Join-Path $runDir "perfetto_capture.txt")
	& adb pull $perfettoPath (Join-Path $runDir "mobilegs.perfetto-trace") | Out-File (Join-Path $runDir "perfetto_pull.txt")
}

@{
	Timestamp = $timestamp
	Device = $device
	PackageName = $PackageName
	MobileGSRoot = $mobileGSRoot
	PerfettoTrace = $perfettoPath
	Result = "COLLECTED"
} | ConvertTo-Json | Out-File (Join-Path $runDir "run_manifest.json")

Write-Host "Evidence collected: $runDir"
