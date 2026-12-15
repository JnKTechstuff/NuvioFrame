# Steam Frame and OpenXR research

Research checked during the VR investigation; re-verify version-sensitive details when changing SDK/runtime integration.

## Steam Frame controllers

Valve documents the Steam Frame controller profile as `XR_VALVE_frame_controller_interaction`, with interaction profile path `/interaction_profiles/valve/frame_controller_valve`. The profile provides controller aim/pose and trigger paths. Bind actions through the active OpenXR profile and log which bindings were selected.

- Valve input documentation: https://partner.steamgames.com/doc/steamhardware/steamframe/input?l=english
- Steam Frame hardware overview: https://partner.steamgames.com/doc/steamhardware/steamframe

## Runtime-provided controller models

SteamVR can advertise `XR_EXT_render_model` and `XR_EXT_interaction_render_model`. These extensions provide the exact active controller model assets and animated state for the application to render; OpenXR does not provide an API for adding SteamVR's system controller overlay to an app scene. To use the default Steam Frame controller appearance, render the runtime-provided GLB and state, not a bundled/custom model. Current NuvioFrame loads those assets but draws them through a CPU-heavy OpenGL fixed-function path and a separate alpha projection layer in cinema mode. Port that model draw to the Vulkan renderer and measure it on device. Do not claim a compositor-owned overlay unless a SteamVR API for one is identified.

- Khronos OpenXR reference: https://registry.khronos.org/OpenXR/specs/1.1/man/html/XR_EXT_interaction_render_model.html
- Khronos OpenXR specification PDF: https://registry.khronos.org/OpenXR/specs/1.1/xrspec.pdf
- Khronos blend-mode reference: https://registry.khronos.org/OpenXR/specs/1.1/man/html/XrEnvironmentBlendMode.html
- SteamVR/runtime support observed in supplied device log: both extensions were advertised (see device findings).

On an OpenXR 1.0 runtime, `XR_EXT_render_model` depends on `XR_EXT_uuid`; enable the UUID extension in the instance before enabling the render-model extensions. Assets are requested with a per-session cache UUID. When retrieving GLB bytes, handle the initial buffer-size query result. Refresh available model IDs after `XR_TYPE_EVENT_DATA_INTERACTION_RENDER_MODELS_CHANGED_EXT`; `xrSyncActions` can queue that event, so it is read during a subsequent event poll.

`XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND` composes the app's submitted layers with the physical world/passthrough. Use opaque blend for the cinema VR scene when passthrough should remain under SteamVR system control. Keep runtime-provided controller models in a source-alpha projection layer (or combine them with the main projection pass in Vulkan); avoid the current per-frame CPU fixed-function mesh submission.

Build-host header compatibility is a concern: Ubuntu Noble's packaged `libopenxr-dev` is 1.0.20 and predates these extension declarations, while the Flatpak build may package a newer loader/SDK. Prefer official recent header definitions when available; if a compatibility header is needed, keep it narrowly scoped, verify constants/types against Khronos headers, and load extension functions through `xrGetInstanceProcAddr`.

## Native target and graphics

Steam Frame supports native Linux ARM64 application deployment. The project targets Linux ARM64 + OpenXR, not an Android package or compatibility layer. The active experimental VR renderer is GLX/libmpv; Vulkan is the target native VR backend.

FramePlayerX reports a native Vulkan renderer with video frames sourced directly from decoder buffers, and avoids redrawing unchanged content. This is an architectural performance reference, not a drop-in fix. NuvioFrame's flat baseline uses mpv's Vulkan `gpu` VO; the active experimental VR renderer uses libmpv OpenGL. A Vulkan migration is needed for direct composition with OpenXR swapchains.

- Valve engine guidance: https://partner.steamgames.com/doc/steamhardware/steamframe/engines/custom
- Valve deployment guidance: https://partner.steamgames.com/doc/steamhardware/steamframe/loadgames
- mpv render API: https://github.com/mpv-player/mpv/blob/master/include/mpv/render.h
- libmpv embedding guidance: https://github.com/mpv-player/mpv-examples/blob/master/libmpv/README.md

## Decoder interpretation

`v4l2m2m-copy` can indicate hardware decode with copied output frames; it does not imply software decoding. Interpret decoder, video output, frame advancement, dropped frames, and queue errors together. A smooth OpenXR frame cadence alone does not prove that video is advancing smoothly.

- Steam Frame codec capabilities depend on the installed SteamOS, FFmpeg, mpv, and selected codec/output path. Re-check current deployed versions when diagnosing a device.
# Vulkan render pipeline decision (2026-12-14)

- Direction: move Steam Frame VR rendering to Vulkan/OpenXR for compatibility and performance. Preserve Nuvio's Kotlin/Web UI and use SteamVR's native controller presentation; do not copy FramePlayerX controller meshes.
- FramePlayerX's current source (`fp-media/v4l2.rs`, `fp-render/renderer.rs`, `fp-render/video.rs`) uses a native stateful V4L2 decoder, lends capture buffers as shared pictures, and keeps them unavailable for reuse until the renderer drops the GPU-fenced frame slot. When sharing is unsafe or the renderer is backed up, it copies into pooled AVFrames rather than starving decoder reference buffers. Its driver path has distinct handling for 8K admission, resolution changes, Q10C TP10, and SteamOS decoder generations; our current prototype implements none of those workarounds and supports only linear NV12. FramePlayerX uses two fenced render slots, reuses unchanged eye images until content/head/gaze changes or a 500 ms limit, and does not redraw static scenes every headset refresh. Its FFmpeg V4L2 wrapper is a fallback, not its fastest path. Treat these as design references; do not import its source or controller meshes.
- The VR renderer now routes the single `libmpv` session through the pinned fork's Vulkan render API and samples a reusable Vulkan source image into OpenXR swapchains. This supersedes the previous GL intermediate-texture VR path. The device's decoder/interoperability and frame pacing remain unverified; current logs have reported `v4l2m2m-copy`, so zero-copy hardware decode is not established.
- The public libmpv API in the pinned v0.41.0 build has no caller-owned Vulkan target. The `posilash/mpv` fork provides `MPV_RENDER_API_TYPE_VULKAN`, a `gpu-next` render path into caller-owned `VkImage`, explicit completion semaphores, and Vulkan hardware-decoder interop. Its current revision is `3977a1e59d31fd7e4aa993cf3a152aa8d37fefbf`, based on mpv 0.42.0 development. This is now the preferred route to preserve mpv's single demux/audio/playback session while rendering with OpenXR's Vulkan device. The fork reports hardware interop tested on NVIDIA; Steam Frame V4L2 decoder interoperability remains unverified.
- The current fixed 2048 eye and cinema limits are a local performance cap, not a FramePlayerX compatibility requirement. FramePlayerX selects configurable eye widths (2160/3072/3744 by defaulting to 3744) and clamps to runtime maxima; it can use foveated shading where supported.
- The unintegrated `vr_video_pipeline` / `vr_vulkan_import` experiment opens a second FFmpeg session and has no audio path. It is superseded as the main VR renderer design: use the mpv Vulkan API and one player session, then retain direct V4L2 import as a future performance optimization only if the Steam Frame's decoder can share buffers safely with mpv/libplacebo.
- The OpenXR Vulkan device must be the device given to libmpv. The render target image is supplied per frame; use a reusable source image for VR projection and serialize Vulkan queue access with mpv's lock callbacks. Keep the runtime-specific composition/controller behavior in NuvioFrame.
- Build integration status (2026-12-14): `player_bridge.cpp` now selects `OpenXrVulkanMpvRenderer`; Gradle compiles its Vulkan/OpenXR objects separately with ccache and generated shaders as task inputs. The renderer handles mpv source rendering, cinema quad and immersive projection, and input actions. Runtime controller model assets are detected but still need Vulkan drawing. No ARM64 Flatpak build or Steam Frame run has verified this integration. The independent FFmpeg/V4L2 prototypes remain excluded because they open a second source and omit audio.
- Performance target: keep one decode-to-display GPU path and avoid CPU readback, per-frame image allocation/import, extra full-resolution blits, and decoder stalls. Reuse imported DMA-BUF images by capture-buffer identity; hold each capture lease until its Vulkan completion fence signals; render only when the video frame or scene changes while still meeting OpenXR frame timing. Use a bounded pair of GPU-fenced render slots and preserve enough queued capture buffers for the decoder's reference pictures. Select eye dimensions from OpenXR recommendations and device limits, then tune with GPU timestamps. Keep a tested libmpv fallback until the full native path passes headset tests.
- Integration gate: build and pin the mpv Vulkan fork; create the OpenXR Vulkan device, pass its handles/extensions/queue locks into the render API, render to stable targets, and verify mpv hardware-decoder selection on Steam Frame. Preserve authenticated access, audio, subtitles, tracks, seeking, UI, and flat-mode recovery. Keep unsupported content on the existing player route with a diagnostic reason.
- OpenXR's Vulkan requirement versions are `XrVersion` values, not `VkApiVersion`. Convert major/minor before passing them to `VkApplicationInfo::apiVersion`; a direct cast truncates the 64 bit value. The DRM modifier extension needs Vulkan 1.2 or explicit `VK_KHR_image_format_list` (plus Vulkan 1.1 functionality). Probe support separately from activating the backend.
- The first native V4L2 capture class handles 8-bit NV12 and normal source setup, but does not yet implement FramePlayerX's SteamOS 8K admission workaround, 10-bit Q10C path, or midstream resolution reconfiguration. Fail these conditions explicitly and keep the working mpv playback path until they are implemented and tested. The packet source uses FFmpeg only for demuxing/access-unit conversion and must be built against the Flatpak's FFmpeg 7.1 ABI.
