# Mobile Gaussian Splatting for Unreal Engine

Mobile Gaussian Splatting is an Unreal Engine plugin focused on making 3D Gaussian Splatting usable inside Android Vulkan games and real-time mobile experiences.

The plugin is built around a compact cooked asset format, a mobile GPU splat expansion path, runtime quality policies, and device-side diagnostics. Its goal is not just to display splats on a desktop renderer, but to make large Gaussian scenes tunable on low-end and thermally constrained mobile devices.

> Status: experimental public preview. The plugin is under active development and currently targets Unreal Engine 5.7 Android Vulkan projects.

## Why This Exists

Gaussian Splatting can look excellent, but typical viewers assume desktop-class memory bandwidth, large splat counts, and generous sorting budgets. Mobile games need a different shape of renderer:

- predictable splat budgets
- compact GPU payloads
- Android-friendly evidence logs
- camera-near chunk selection for large scans
- runtime quality profiles that can be changed without rebuilding
- import support for common Gaussian formats
- debugging modes for comparing mobile output against reference viewers

This plugin is being developed specifically for that mobile-first problem.

## Features

- Unreal Engine runtime component for rendering Gaussian splat assets.
- Editor import pipeline for PLY, compressed PLY-style payloads, SPZ, and SOG assets.
- Compact cooked asset representation for mobile GPU upload.
- Procedural GPU splat expansion shader for Android Vulkan.
- Runtime quality profiles and Android override file support.
- Camera-near chunk mode for large scenes.
- Selected-only GPU upload path for camera-local rendering.
- Structured MobileGS logs, session journals, and run summaries.
- Android helper scripts for collecting thermal, process, logcat, screenshot, and MobileGS evidence.
- Reference-parity diagnostic mode for comparing mobile behavior against desktop/viewer assumptions.

## Requirements

- Unreal Engine 5.7
- Android Vulkan project
- Windows development environment for the included PowerShell helper scripts
- Android SDK / `adb` available on PATH for device diagnostics

The plugin includes Win64 editor support for importing and testing, and Android support for packaged runtime rendering.

## Installation

1. Copy or clone this repository into your Unreal project:

   ```text
   YourProject/Plugins/MobileGaussianSplatting
   ```

2. Regenerate project files if needed.

3. Open the project in Unreal Engine.

4. Enable **Mobile Gaussian Splatting** in the Plugins window.

5. Restart the editor.

6. Import a supported Gaussian splat file into your content folder.

7. Add a `MobileGaussianSplattingComponent` to an actor and assign the imported mobile splat asset.

## Runtime Overrides

On Android, the plugin can read runtime settings from:

```text
/sdcard/Android/data/<your.package.name>/files/MobileGS/mobilegs_runtime_overrides.txt
```

Example:

```text
QualityProfile=3
MaxVisibleSplats=1000000
MaxResidentBytes=268435456
MaxProjectedRadius=512
MinContribution=0
SplatScale=1
SortMode=2
CameraChunkMode=0
ReferenceParityMode=1
```

Useful runtime controls include:

- `QualityProfile`
- `MaxVisibleSplats`
- `MaxResidentBytes`
- `MaxProjectedRadius`
- `MinPixelRadius`
- `MinContribution`
- `SplatScale`
- `SortMode`
- `CameraChunkMode`
- `CameraChunkRadius`
- `CameraChunkMoveThreshold`
- `CameraChunkTickInterval`
- `ReferenceParityMode`

These controls are intended for profiling and tuning on real devices.

## Camera-Near Chunking

Large scans can be too expensive to draw all at once on mobile. Camera-near chunk mode keeps original full-quality splats for chunks near the current camera while rejecting distant chunks.

Example:

```text
CameraChunkMode=1
CameraChunkRadius=300
MaxVisibleSplats=1000000
```

This is designed as a thermal and bandwidth tool. It does not create lower-detail replacement splats; it selects nearby original chunks.

## Android Diagnostics

The plugin writes device-side evidence under:

```text
/sdcard/Android/data/<your.package.name>/files/MobileGS/
```

Common files:

- `mobilegs_session_journal.txt`
- `mobilegs_run_summary.txt`
- `mobilegs_runtime_overrides.txt`

Helper scripts:

```powershell
.\Scripts\Android\CollectDeviceEvidence.ps1 -PackageName "com.example.yourgame"
.\Scripts\Android\MonitorSustainedRun.ps1 -PackageName "com.example.yourgame" -LaunchApp -CaptureScreenshots
```

## Current Limitations

- This is not a marketplace-ready production renderer yet.
- The mobile path is tuned for Tier 0 compact payloads and may differ from desktop Gaussian viewers.
- Dense indoor SOG scenes can expose differences in covariance, alpha, sorting, and spherical harmonic handling.
- Higher spherical harmonic bands may be dropped in the current mobile cooked payload path.
- Sorting and chunking policies are still being improved for dense large-scale scans.
- The plugin is optimized for Android Vulkan and has not been broadly validated across every mobile GPU family.

## Development Notes

The repo intentionally ignores generated Unreal folders such as `Binaries`, `Intermediate`, `Saved`, and build/package output. Small plugin-authored `.uasset` materials are tracked because the plugin contains content.

Before reporting visual issues, collect:

- source format and splat count
- Android device model and GPU
- `mobilegs_session_journal.txt`
- `mobilegs_run_summary.txt`
- screenshot
- runtime override file, if used

## Roadmap

- Improve reference parity with SuperSplat / PlayCanvas-style rendering behavior.
- Add fuller spherical harmonic support for mobile payloads.
- Improve local/tile sorting strategies for dense indoor scans.
- Expand device profiling and adaptive quality policy support.
- Add sample project content and documented test assets.
- Harden import reports and validation tooling.

## License

MIT. See [LICENSE](LICENSE).
