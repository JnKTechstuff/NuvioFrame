# Steam Frame and OpenXR research

Research checked during the VR investigation; re-verify version-sensitive details when changing SDK/runtime integration.

## Steam Frame controllers

Valve documents the Steam Frame controller profile as `XR_VALVE_frame_controller_interaction`, with interaction profile path `/interaction_profiles/valve/frame_controller_valve`. The profile provides controller aim/pose and trigger paths. Bind actions through the active OpenXR profile and log which bindings were selected.

- Valve input documentation: https://partner.steamgames.com/doc/steamhardware/steamframe/input?l=english
- Steam Frame hardware overview: https://partner.steamgames.com/doc/steamhardware/steamframe

## Runtime-provided controller models

SteamVR can advertise `XR_EXT_render_model` and `XR_EXT_interaction_render_model`. These extensions expose runtime-associated device model assets and state for applications to render. They do not automatically add SteamVR's system controller overlay to an application's scene. To display the exact Steam Frame model in NuvioFrame, the app needs to query the extension, load its glTF asset, track its node state, and render it efficiently. The OpenXR spec defines these as app-rendered assets; a true SteamVR compositor/system overlay is a separate runtime-owned UI surface and is not provided by these model extensions. Current NuvioFrame code loads the runtime GLB and draws it in its own alpha projection layer. Verify its appearance on device before pursuing a different API.

- Khronos OpenXR reference: https://registry.khronos.org/OpenXR/specs/1.1/man/html/XR_EXT_interaction_render_model.html
- Khronos OpenXR specification PDF: https://registry.khronos.org/OpenXR/specs/1.1/xrspec.pdf
- Khronos blend-mode reference: https://registry.khronos.org/OpenXR/specs/1.1/man/html/XrEnvironmentBlendMode.html
- SteamVR/runtime support observed in supplied device log: both extensions were advertised (see device findings).

On an OpenXR 1.0 runtime, `XR_EXT_render_model` depends on `XR_EXT_uuid`; enable the UUID extension in the instance before enabling the render-model extensions. Assets are requested with a per-session cache UUID. When retrieving GLB bytes, handle the initial buffer-size query result. Refresh available model IDs after `XR_TYPE_EVENT_DATA_INTERACTION_RENDER_MODELS_CHANGED_EXT`; `xrSyncActions` can queue that event, so it is read during a subsequent event poll.

`XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND` composes the app's submitted layers with the physical world/passthrough. Use opaque blend for the cinema VR scene when passthrough should remain under SteamVR system control. Keep controller model composition in its source-alpha projection layer; reduce its per-eye swapchain resolution because it renders only small tracked models.

Build-host header compatibility is a concern: Ubuntu Noble's packaged `libopenxr-dev` is 1.0.20 and predates these extension declarations, while the Flatpak build may package a newer loader/SDK. Prefer official recent header definitions when available; if a compatibility header is needed, keep it narrowly scoped, verify constants/types against Khronos headers, and load extension functions through `xrGetInstanceProcAddr`.

## Native target and graphics

Steam Frame supports native Linux ARM64 application deployment. The project targets Linux ARM64 + OpenXR and a native libmpv render path, not an Android package or compatibility layer.

FramePlayerX reports a native Vulkan renderer with video frames sourced directly from decoder buffers, and avoids redrawing unchanged content. This is an architectural performance reference, not a drop-in fix: NuvioFrame embeds libmpv through OpenGL. Compare per-frame render cost, decoder-to-render copies, and compositor frame timing before deciding whether a renderer migration is warranted.

- Valve engine guidance: https://partner.steamgames.com/doc/steamhardware/steamframe/engines/custom
- Valve deployment guidance: https://partner.steamgames.com/doc/steamhardware/steamframe/loadgames
- mpv render API: https://github.com/mpv-player/mpv/blob/master/include/mpv/render.h
- libmpv embedding guidance: https://github.com/mpv-player/mpv-examples/blob/master/libmpv/README.md

## Decoder interpretation

`v4l2m2m-copy` can indicate hardware decode with copied output frames; it does not imply software decoding. Interpret decoder, video output, frame advancement, dropped frames, and queue errors together. A smooth OpenXR frame cadence alone does not prove that video is advancing smoothly.

- Steam Frame codec capabilities depend on the installed SteamOS, FFmpeg, mpv, and selected codec/output path. Re-check current deployed versions when diagnosing a device.
# Vulkan render pipeline decision (2026-12-14)

- Direction: move Steam Frame VR rendering to Vulkan/OpenXR for compatibility and performance. Preserve Nuvio's Kotlin/Web UI and use SteamVR's native controller presentation; do not copy FramePlayerX controller meshes.
- FramePlayerX's fastest Steam Frame path uses a native V4L2 capture queue and lends DMA-BUF buffers to Vulkan images, samples those planes in its eye shaders, uses staged GPU work/timestamps, and supports foveation and runtime-bounded eye resolution. Its FFmpeg V4L2 M2M wrapper is a fallback; its own V4L2 decoder handles Steam Frame driver limits and buffer lifetime.
- NuvioFrame currently routes `libmpv` through `MPV_RENDER_API_TYPE_OPENGL`, renders into an intermediate GL texture, then samples that texture for each eye. Current device logs report `v4l2m2m-copy`, so hardware decode is not zero-copy.
- The public libmpv render API does not provide a Vulkan render target (its supported APIs are OpenGL/software/D3D11). Setting an mpv `gpu-api` option to Vulkan alone will not produce an OpenXR-compatible Vulkan image path. A real Vulkan migration therefore needs a decoder-frame interface (FFmpeg `AVDRMFrameDescriptor`/DMA-BUF or equivalent), Vulkan import/synchronization, and preservation of Nuvio playback/UI control semantics.
- The current fixed 2048 eye and cinema limits are a local performance cap, not a FramePlayerX compatibility requirement. FramePlayerX selects configurable eye widths (2160/3072/3744 by defaulting to 3744) and clamps to runtime maxima; it can use foveated shading where supported.
- The native frame contract is `vr_dma_frame.h`: a DRM format/modifier, per-plane DMA-BUF descriptors, timestamp, and a lease that prevents V4L2 buffer reuse while Vulkan reads it. `vr_vulkan_import.cpp` can import linear NV12 planes, and the opt-in OpenXR probe checks device extensions and plane support. These are infrastructure only: the active VR session still uses GLX/OpenGL. Do not mark Vulkan playback or zero-copy decoding as working based on a passing build.
- Complete the chain in order: native V4L2 capture with buffer lifetime and audio sync; persistent Vulkan imports per capture buffer with external queue ownership and GPU completion fences; OpenXR Vulkan eye/quad rendering with correct swapchain layouts; runtime foveation and GPU timestamp driven resolution. Preserve Nuvio's playback/UI behavior and SteamVR controller assets. The public libmpv render API does not expose decoded frames or a Vulkan render target, so dual-decoder playback requires a deliberate demux/audio synchronization design.
- OpenXR's Vulkan requirement versions are `XrVersion` values, not `VkApiVersion`. Convert major/minor before passing them to `VkApplicationInfo::apiVersion`; a direct cast truncates the 64 bit value. The DRM modifier extension needs Vulkan 1.2 or explicit `VK_KHR_image_format_list` (plus Vulkan 1.1 functionality). Probe support separately from activating the backend.
