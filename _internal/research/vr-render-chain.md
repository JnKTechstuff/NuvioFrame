# Steam Frame VR render chain

## Build 120 verification

The published 0.01.21 Flatpak was extracted and its embedded JNI bridge was
checked for the `renderer=gpu` creation marker. The attached crash log with
`renderer=gpu-next` has a native build timestamp within build 119's run.
Headset behavior on build 120 is still unverified. Both renderer choices share
the pinned mpv Vulkan import backend, so changing the renderer alone cannot
resolve a crash in that shared code.

FramePlayerX source at `14e7b7534c169eedd7229ebcb31fac612b149120` confirms
direct DMA-BUF imports in `crates/fp-render/src/shared.rs` and OpenXR image
ownership in `crates/fp-xr/src/session.rs`. The existing NuvioFrame direct
decoder experiment remains unintegrated. Integrating it would require audio
clock, seek, authentication and subtitle synchronization with the main player.

## Decision

Use one mpv playback session in VR and replace the GL-only render API with a
caller-owned Vulkan target. Keep the proven flat player path for flat playback.
This retains mpv's demux, authentication, audio clock, subtitles, tracks,
seeking, and Nuvio playback controls while letting OpenXR and mpv share one
Vulkan device.

## FramePlayerX performance findings

The [FramePlayerX renderer](https://github.com/remotesojourner/frameplayerx/blob/25b5ce59a9fb762dc742dcb490802173edca66d8/crates/fp-render/src/renderer.rs)
uses two fenced frame slots, per-pixel projection, eye-target reuse when video
and scene state are unchanged, and GPU-side retirement of resources after the
slot fence completes. Its [README](https://github.com/remotesojourner/frameplayerx/blob/25b5ce59a9fb762dc742dcb490802173edca66d8/README.md)
also describes decoder-buffer sampling, eye-guided variable-rate shading, and
VR egui panels. Apply the GPU and frame-pacing ideas, not its independent
decoder/player implementation or controller artwork:

- Keep Nuvio's single mpv session as the stream, audio, subtitle, and controls
  authority; measure whether mpv's pinned Vulkan backend can import its V4L2
  frames without a CPU copy before claiming direct decode-buffer rendering.
- Reuse the mpv source image and render only when mpv reports a new video
  frame. In cinema, retain the last released swapchain image between video
  updates so OpenXR can continue presenting it without another mpv render.
- Cinema now keeps the released image and skips its Vulkan pass while both the
  mpv frame and cursor are unchanged. Controller models still update each XR
  frame, but their alpha swapchains are capped at 1536 pixels on the long edge
  instead of using the full recommended eye resolution. This cuts per-eye
  controller-layer pixels by about 80% at 3408×3408 while preserving the full
  FOV; device image quality and timing still need validation. The Vulkan path
  currently uses one reusable source image and a synchronous frame fence;
  FramePlayerX's two-slot scheme remains a future performance direction after
  headset timing verifies the single-slot cost.
- In immersive mode, reproject the cached source for current head pose each XR
  frame; never mistake an unchanged video frame for an unchanged eye view.
- Consider eye-tracked variable-rate shading only after confirming the Steam
  Frame runtime exposes the required Vulkan extension and gaze data. Keep a
  fixed-rate fallback and profile actual headset frame times first.
- Keep controller input in OpenXR actions and render SteamVR's runtime-provided
  Steam Frame model assets and animation state in the Vulkan scene. OpenXR does
  not automatically add the SteamVR system overlay to an app's layers. Do not
  bundle FramePlayerX/custom models or use a second decode pipeline.

The Vulkan path keeps cinema images between content or pointer updates and
skips the mpv render when the source frame is unchanged. Immersive projection
still runs each XR frame to follow head pose.

The Flatpak now pins [`posilash/mpv`](https://github.com/posilash/mpv) at
`3977a1e59d31fd7e4aa993cf3a152aa8d37fefbf` (mpv 0.42.0-UNKNOWN), which adds
`MPV_RENDER_API_TYPE_VULKAN` on gpu-next. It imports the application's Vulkan
device, renders into an app-owned image, and signals completion through a
semaphore. This commit requires libplacebo >=7.387.0; Flatpak now pins v7.387.0
to satisfy that requirement. The fork reports Vulkan hardware-decoding
interop, but its published validation is NVIDIA; the Steam Frame V4L2 path
still needs device verification. Do not claim zero-copy decode until Steam
Frame logs and frame-time measurements prove it.

Keep mpv and libplacebo pinned and reviewed together, and vendor the matching
public render headers for the host-built bridge. Do not use the independent
FFmpeg/V4L2 prototype in parallel: it opens a second source and has no audio
path.

## Target chain

```text
Nuvio playback controls / stream selection
      │
      ▼
  one mpv/libplacebo session ─────────── audio decode ──► SteamOS audio
                │                                │
      gpu-next renders to a VkImage              └── mpv audio clock
                │
      Vulkan projection + UI composition
      (or direct cinema target where possible)
                │
      OpenXR Vulkan swapchain images
                ▼
          SteamVR compositor
```

The renderer does not read video pixels back to the CPU. mpv renders into a
reusable Vulkan source image; the projection pass samples it and writes the
OpenXR image. The source image is an intentional GPU composition target, not a
CPU staging copy. Reuse allocations across frames, synchronize mpv and the
projection pass with Vulkan semaphores, and keep queue submissions serialized
through the shared queue lock. Use mpv's audio clock and the OpenXR frame
schedule; avoid blocking the headset render loop on a full video-frame wait.
The WebKitGTK controls are captured into mpv's OSD and rendered into the same
source image; VR overlay dimensions now follow that source/cinema target so
the controls remain aligned with the video.

## Required behavior and fallbacks

- The attached Steam Frame runtime log for SteamVR 2.19.5 advertises
  `XR_KHR_composition_layer_cylinder` and `XR_META_recommended_layer_resolution`,
  but does not advertise either equirectangular composition extension. Prefer a
  direct Vulkan cylinder layer for virtual cinema; immersive 180/360 still
  needs NuvioFrame's own projection pass. The same log reports recommended
  stereo views of 3408×3408 and a 8192×8192 runtime swapchain maximum, so the
  old 2048 per-eye cap is not a runtime limit. Select render-target sizes from
  runtime recommendations and measured frame time.
- Create the Vulkan device through OpenXR's Vulkan enable2 entry points, then
  provide that same instance/device, enabled extensions/features, graphics,
  compute, and transfer queues to mpv.
- Allocate stable, reusable source images and a small in-flight semaphore set;
  do not allocate images or wait for the entire device idle per frame.
- Make decoder selection observable. Hardware decode may use a driver-supported
  interop path or an explicit copy mode; report the active decoder and frame
  timings. Do not silently fall back to software when the user expects hardware
  decode.
- Keep source layout/projection handling explicit. For unsupported layouts,
  report a reason and keep flat playback available; do not sample the source as
  a normal flat quad and call it immersive.
- Keep controller input and the Nuvio UI on the application side; use SteamVR's
  runtime-provided controller visuals when the runtime exposes them. Do not
  render custom controller meshes.
- Flat playback stays on the baseline mpv path. VR exit restores it only after
  the native session has stopped and all DMA-BUF leases have returned.

## Validation gates

1. Build the ARM64 Flatpak and confirm the pinned mpv/libplacebo versions,
   generated SPIR-V, JNI bridge, and packaged libraries all resolve.
2. On Steam Frame, test cinema and immersive playback, all supported layouts,
   runtime controller models, pointer/trigger controls, and normal flat-mode
   recovery.
3. Compare the 10-second mpv-call and Vulkan fence-wait metrics with headset
   frame cadence; profile decoder output separately before claiming zero-copy.
4. Keep the Vulkan path classified as a prototype until those build and
   headset checks pass. Never log stream URLs or request headers.

## Current implementation status

The ARM64 bridge selects `OpenXrVulkanMpvRenderer` for VR while flat playback
keeps the baseline mpv renderer. `OpenXrVulkanContext` obtains the runtime's
Vulkan device and queues through enable2, shares queue locking with mpv, and
reports its device and capabilities. `MpvVulkanTarget` currently selects `gpu`
over Vulkan for the build 120 test and renders into a
reusable caller-owned Vulkan source image with a completion semaphore.
`OpenXrVulkanSession` and `OpenXrVulkanSwapchain` manage session timing and
runtime-owned images; the projection pass draws immersive video and the cinema
quad. SteamVR's interaction-model assets are loaded and rendered as a
transparent projection layer. Controller actions remain in OpenXR.

The cinema pass reuses its released swapchain image while video and pointer
content stay unchanged. Immersive projection redraws each XR frame for head
tracking. WebKit controls are snapshotted into mpv's OSD and sized to the VR
source or cinema target. Gradle tracks native sources and shader inputs,
compiles shaders into a generated header, and uses ccache for ARM64 objects.
Four shaders compile and validate as SPIR-V; native helper objects compile and
link internally on this host. The ARM64 Flatpak build and headset operation
remain unverified, including model visibility, controller pointing, frame
pacing, video orientation, and return to flat playback.
The existing `vr_packet_source`, `vr_v4l2_decoder`, `vr_video_pipeline`, and
`vr_vulkan_import` files are an unintegrated experiment. They open an extra
source and omit audio, so they are excluded from packaging and are not the
selected playback path. Flat mode remains on the baseline mpv path; VR selects
the Vulkan renderer. The installed ARM64 artifact and headset runtime behavior
remain unverified.
