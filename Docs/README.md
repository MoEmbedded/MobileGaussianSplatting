# Mobile Gaussian Splatting Plugin

This is the standalone runtime plugin scaffold for the BrainWiki mobile Vulkan Gaussian Splatting plan.

Current scope:

- Runtime-only module that can be enabled in Blueprint projects.
- Android/Win64 supported target platforms.
- Mobile GS CVars and structured log categories.
- Breadcrumb/session-journal observability spine.
- Placeholder Blueprint component and mobile splat asset type.
- Shader directory mapping for future Tier 0 mobile Vulkan shaders.

The first build is intentionally a no-renderer foundation. It should prove that the plugin loads, packages, and leaves useful evidence before the real packed-asset renderer is added.
