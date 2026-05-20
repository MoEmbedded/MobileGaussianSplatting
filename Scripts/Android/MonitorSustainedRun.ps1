param(
	[string]$PackageName = "com.YourCompany.MostOptimizedAndroid",
	[string]$OutputRoot = ".\Artifacts\AndroidSustainedRuns",
	[int]$DurationSeconds = 180,
	[int]$SampleIntervalSeconds = 5,
	[switch]$LaunchApp,
	[switch]$CaptureScreenshots,
	[int]$ScreenshotIntervalSeconds = 30,
	[string]$RuntimeOverrides = ""
)

$ErrorActionPreference = "Stop"

if ($DurationSeconds -lt 1) {
	throw "DurationSeconds must be positive."
}
if ($SampleIntervalSeconds -lt 1) {
	throw "SampleIntervalSeconds must be positive."
}
if ($ScreenshotIntervalSeconds -lt 1) {
	throw "ScreenshotIntervalSeconds must be positive."
}

$timestamp = Get-Date -Format "yyyyMMdd_HHmmss"
$device = (& adb shell getprop ro.product.model 2>$null) -replace '[^\w.-]', '_'
if ([string]::IsNullOrWhiteSpace($device)) {
	$device = "unknown_device"
}

$runDir = Join-Path $OutputRoot "${timestamp}_${device}_${PackageName}_sustained"
New-Item -ItemType Directory -Force -Path $runDir | Out-Null

$thermalCsv = Join-Path $runDir "thermal_samples.csv"
$processCsv = Join-Path $runDir "process_samples.csv"
$batteryCsv = Join-Path $runDir "battery_samples.csv"
$eventsLog = Join-Path $runDir "events.txt"

"ElapsedSeconds,Name,Type,Value,Status" | Out-File -Encoding ascii $thermalCsv
"ElapsedSeconds,Pid,CpuPercent,RssKb,VssKb,Threads,UtimeTicks,StimeTicks" | Out-File -Encoding ascii $processCsv
"ElapsedSeconds,Level,TemperatureC,VoltageMv,UsbPowered,Status" | Out-File -Encoding ascii $batteryCsv

& adb devices | Out-File (Join-Path $runDir "adb_devices.txt")
& adb shell getprop | Out-File (Join-Path $runDir "device_props.txt")

$mobileGSRoot = "/sdcard/Android/data/$PackageName/files/MobileGS"
if (-not [string]::IsNullOrWhiteSpace($RuntimeOverrides)) {
	"Applying runtime overrides:`n$RuntimeOverrides" | Out-File -Append $eventsLog
	& adb shell "mkdir -p $mobileGSRoot" | Out-File -Append $eventsLog
	$tempOverride = Join-Path $runDir "mobilegs_runtime_overrides.txt"
	$RuntimeOverrides -replace ';', "`n" | Out-File -Encoding ascii $tempOverride
	& adb push $tempOverride "$mobileGSRoot/mobilegs_runtime_overrides.txt" | Out-File -Append $eventsLog
}

if ($LaunchApp) {
	"Launching $PackageName" | Out-File -Append $eventsLog
	& adb shell monkey -p $PackageName 1 | Out-File -Append $eventsLog
	Start-Sleep -Seconds 5
}

& adb shell dumpsys thermalservice | Out-File (Join-Path $runDir "thermal_initial.txt")
& adb shell dumpsys battery | Out-File (Join-Path $runDir "battery_initial.txt")

$start = Get-Date
$nextScreenshotAt = 0
$lastProcessTicks = $null
$lastProcessElapsed = $null
$clockTicksPerSecond = 100.0

while ($true) {
	$elapsed = [int]((Get-Date) - $start).TotalSeconds
	if ($elapsed -gt $DurationSeconds) {
		break
	}

	$appPidOutput = (& adb shell pidof $PackageName 2>$null | Out-String).Trim()
	$appPid = (($appPidOutput -split '\s+') | Where-Object { $_ -match '^\d+$' } | Select-Object -First 1)
	if ([string]::IsNullOrWhiteSpace($appPid)) {
		"$elapsed App process not running" | Out-File -Append $eventsLog
	}

	$thermal = & adb shell dumpsys thermalservice
	foreach ($line in $thermal) {
		if ($line -match 'Temperature\{mValue=([-0-9.]+), mType=([0-9]+), mName=([^,]+), mStatus=([0-9-]+)\}') {
			"$elapsed,$($matches[3]),$($matches[2]),$($matches[1]),$($matches[4])" | Out-File -Append -Encoding ascii $thermalCsv
		}
	}

	$battery = & adb shell dumpsys battery
	$level = ""
	$tempC = ""
	$voltage = ""
	$usb = ""
	$status = ""
	foreach ($line in $battery) {
		if ($line -match '^\s*level:\s*(\d+)') { $level = $matches[1] }
		elseif ($line -match '^\s*temperature:\s*(\d+)') { $tempC = [double]$matches[1] / 10.0 }
		elseif ($line -match '^\s*voltage:\s*(\d+)') { $voltage = $matches[1] }
		elseif ($line -match '^\s*USB powered:\s*(\w+)') { $usb = $matches[1] }
		elseif ($line -match '^\s*status:\s*(\d+)') { $status = $matches[1] }
	}
	"$elapsed,$level,$tempC,$voltage,$usb,$status" | Out-File -Append -Encoding ascii $batteryCsv

	if (-not [string]::IsNullOrWhiteSpace($appPid)) {
		$statusText = & adb shell "cat /proc/$appPid/status 2>/dev/null"
		$statOutput = & adb shell "cat /proc/$appPid/stat 2>/dev/null"
		$statLine = if ($null -ne $statOutput) { ($statOutput | Out-String).Trim() } else { "" }
		$statusText | Out-File -Append (Join-Path $runDir "proc_status_raw.txt")
		$statLine | Out-File -Append (Join-Path $runDir "proc_stat_raw.txt")

		$rssKb = ""
		$vssKb = ""
		$threads = ""
		foreach ($line in $statusText) {
			if ($line -match '^VmRSS:\s*(\d+)') { $rssKb = $matches[1] }
			elseif ($line -match '^VmSize:\s*(\d+)') { $vssKb = $matches[1] }
			elseif ($line -match '^Threads:\s*(\d+)') { $threads = $matches[1] }
		}

		$utime = ""
		$stime = ""
		$cpuPercent = ""
		if (-not [string]::IsNullOrWhiteSpace($statLine)) {
			$closeParen = $statLine.LastIndexOf(')')
			if ($closeParen -gt 0 -and $closeParen + 2 -lt $statLine.Length) {
				$afterName = $statLine.Substring($closeParen + 2)
				$fields = ($afterName -split '\s+') | Where-Object { $_ -ne "" }
				if ($fields.Count -gt 13) {
					$utime = [double]$fields[11]
					$stime = [double]$fields[12]
					$totalTicks = $utime + $stime
					if ($lastProcessTicks -ne $null -and $lastProcessElapsed -ne $null -and $elapsed -gt $lastProcessElapsed) {
						$deltaTicks = $totalTicks - $lastProcessTicks
						$deltaSeconds = $elapsed - $lastProcessElapsed
						$cpuPercent = [math]::Round(($deltaTicks / $clockTicksPerSecond) / [math]::Max(0.001, $deltaSeconds) * 100.0, 2)
					}
					$lastProcessTicks = $totalTicks
					$lastProcessElapsed = $elapsed
				}
			}
		}
		"$elapsed,$appPid,$cpuPercent,$rssKb,$vssKb,$threads,$utime,$stime" | Out-File -Append -Encoding ascii $processCsv
	}

	if ($CaptureScreenshots -and $elapsed -ge $nextScreenshotAt) {
		$deviceShot = "/sdcard/MobileGS_sustained_$elapsed.png"
		$localShot = Join-Path $runDir ("screenshot_{0:D4}.png" -f $elapsed)
		& adb shell screencap -p $deviceShot | Out-Null
		& adb pull $deviceShot $localShot | Out-File -Append $eventsLog
		$nextScreenshotAt = $elapsed + $ScreenshotIntervalSeconds
	}

	Start-Sleep -Seconds $SampleIntervalSeconds
}

& adb shell dumpsys thermalservice | Out-File (Join-Path $runDir "thermal_final.txt")
& adb shell dumpsys battery | Out-File (Join-Path $runDir "battery_final.txt")
& adb shell dumpsys gfxinfo $PackageName framestats | Out-File (Join-Path $runDir "gfxinfo_framestats.txt")
& adb shell "cat $mobileGSRoot/mobilegs_session_journal.txt 2>/dev/null" | Out-File (Join-Path $runDir "mobilegs_session_journal.txt")
& adb shell "cat $mobileGSRoot/mobilegs_run_summary.txt 2>/dev/null" | Out-File (Join-Path $runDir "mobilegs_run_summary.txt")
& adb logcat -d -v threadtime MobileGS:* UE:* AndroidRuntime:* ActivityManager:* libc:* Vulkan:* *:S | Out-File (Join-Path $runDir "logcat_filtered.txt")

@{
	Timestamp = $timestamp
	Device = $device
	PackageName = $PackageName
	DurationSeconds = $DurationSeconds
	SampleIntervalSeconds = $SampleIntervalSeconds
	CaptureScreenshots = [bool]$CaptureScreenshots
	Result = "COLLECTED"
} | ConvertTo-Json | Out-File (Join-Path $runDir "run_manifest.json")

Write-Host "Sustained run evidence collected: $runDir"
