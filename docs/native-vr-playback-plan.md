# Native VR playback plan

## Target

Add optional Steam Frame VR playback on native Linux ARM64. Keep the existing desktop playback path intact. For VR, keep one libmpv session for stream access, audio, subtitles, seeking, and playback controls; render it through the pinned mpv Vulkan render API on the same Vulkan device used by OpenXR. Do not start a second demux/decode session for VR.

Steam Frame supports native ARM64 Linux applications and OpenXR. The implementation target is therefore a native Linux/OpenXR session, not an Android APK, WebXR page, Proton process, or Android-TV player stack.

## Reference source

- Valve Steam Frame hardware documentation: https://partner.steamgames.com/doc/steamhardware/steamframe
- Valve custom-engine guidance recommends OpenXR and targets Android 10 or Linux ARM64: https://partner.steamgames.com/doc/steamhardware/steamframe/engines/custom
- Valve's deployment guide explicitly selects Steam Linux Runtime 3.0 ARM64 (Sniper) for Linux ARM64 binaries; APK is the separate Android runtime choice: https://partner.steamgames.com/doc/steamhardware/steamframe/loadgames
- mpv render API (`render.h`): https://github.com/mpv-player/mpv/blob/master/include/mpv/render.h
- libmpv embedding and render guidance: https://github.com/mpv-player/mpv-examples/blob/master/libmpv/README.md

## Hardware decode on Steam Frame

The Snapdragon 8 Gen 3 reference lists AV1 playback, and Qualcomm's product brief describes hardware acceleration for HEVC, VP9 and AV1. SteamOS, the installed FFmpeg build and the video output determine which formats Nuvio can accelerate on the headset.

- [Qualcomm Snapdragon 8 Gen 3 specifications](https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8-gen-3-mobile-platform)
- [Qualcomm product brief](https://docs.qualcomm.com/doc/87-71408-1/87-71408-1_REV_G_Snapdragon_8_gen_3_Mobile_Platform_Product_Brief.pdf)
- [NuvioDesktop Steam Frame investigation](https://github.com/NuvioMedia/NuvioDesktop/issues/1219)

Nuvio prefers `v4l2m2m-copy` on ARM64 Linux. Qualcomm Iris decodes the bitstream, then mpv copies the decoded frames for display. Stream Info reports the active decoder, video output, GPU context and any hardware interop. Copy mode can work without a direct GPU interop entry.

### Headset verification

1. Start with automatic decoding and a short 1080p SDR H.264 clip. Confirm a visible picture and `V4L2M2M-COPY` in Stream Info. `Software` means mpv fell back to CPU decoding.
2. Seek backward and forward, let the clip end, then open it again. An upstream report describes a Steam Frame decoder hang at the end of a clip on one mpv and FFmpeg combination. [mpv issue #18642](https://github.com/mpv-player/mpv/issues/18642)
3. Repeat with HEVC, then VP9. Check AV1 and HDR separately. Record the SteamOS version, codec and resolution next to the decoder reading.
4. If the picture is black, compare the same clip in software mode and record the Stream Info line in both modes. To capture native player details, start the extracted bundle from Konsole with `NUVIO_BRIDGE_DEBUG=1 ./bin/Nuvio 2>&1 | tee nuvio-playback.log`. Use a local clip for diagnostics so the log does not include stream URLs.

## Playback model

The common playback layer now detects a `VrVideoLayout`:

- equirectangular 180° or 360°
- fisheye
- mono
- side-by-side or reversed side-by-side
- top-bottom or reversed top-bottom

The detection result is metadata used to select immersive projection. The native probe reports Vulkan/OpenGL capabilities; with `NUVIO_OPENXR_SESSION_PROBE=1`, it also creates and destroys Vulkan and GLX OpenXR sessions. The probe is a capability check only; the player uses the Vulkan renderer when VR mode is selected.

## Native renderer implementation

The VR renderer now uses `XR_KHR_vulkan_enable2` and the pinned libmpv Vulkan render API. OpenXR creates/selects the compatible Vulkan instance, physical device, and device; OpenXR and mpv share that device and serialized queues. The baseline flat renderer remains unchanged. Source and shader compilation has been checked locally, but the ARM64 Flatpak build and headset rendering are still unverified.

Use two GPU paths under that shared device:

- **Cinema:** mpv renders to a reusable Vulkan source image; a Vulkan pass copies it into a quad layer swapchain. Cylinder-layer composition and direct mpv-to-swapchain rendering remain performance improvements to evaluate after baseline headset validation.
- **Immersive:** mpv renders each decoded frame once into a reusable Vulkan source image; one Vulkan projection pass per eye samples it into the OpenXR stereo swapchain. Reuse allocations and synchronization objects. No CPU readback, per-frame image allocation, or device-wide idle wait.

Run mpv rendering and OpenXR frame pacing on one dedicated render thread. Use mpv's Vulkan semaphore handoff and queue lock callbacks; never hold decoder capture buffers past GPU completion. Reuse unchanged source frames while still submitting OpenXR frames at runtime cadence. Keep controller action sync and pointer rays on this thread. SteamVR runtime interaction-model assets are loaded for the controller visuals; no custom controller art is bundled. Restore normal playback only after OpenXR and the Vulkan render context have stopped cleanly.

The WebKit controls are snapshotted into mpv's OSD, then composited into the same Vulkan source image as the video. In VR, size the OSD to that source (or the cinema target) so video and controls stay registered when the VR window is resized; return to host-window sizing on exit.

The separate V4L2/DMA-BUF pipeline is an unintegrated experiment, not the selected playback path. Direct decoder-buffer import can be evaluated later only if it preserves mpv's single session and is proven compatible with Steam Frame's decoder. See [`_internal/research/vr-render-chain.md`](../_internal/research/vr-render-chain.md) for the pinned sources, current renderer status, and validation gates.

The player action cycles through virtual cinema, immersive projection when the current stream has recognized VR metadata, then flat playback. Vulkan cinema uses a quad layer; immersive projection uses a Vulkan pass for equirectangular 180°/360° and fisheye video, including mono/SBS/TB layouts and head-tracked view rays. Cinema placement controls change distance, screen width, height and yaw. Metadata detection uses the current filename and frame dimensions; unusual filenames can therefore require future manual layout selection.

OpenXR initialization stays dormant until the user enables a VR mode. The Vulkan renderer checks the runtime's Vulkan enable2 support and uses Vulkan swapchain images. Steam Frame's OpenXR controller profile supplies tracked aim poses and trigger actions; candidate bindings are validated individually, with Touch and simple-controller fallbacks. The right trigger clicks Nuvio controls at the reticle; the left trigger seeks back. VR mode transitions run off the UI thread. Flatpak packaging includes the Khronos loader and grants read-only access to Steam Frame's host SteamVR runtime manifest and OpenXR config. If SteamVR is not installed or discoverable, normal flat playback remains available.

Build 94's device log shows SteamVR sent `XR_SESSION_STATE_STOPPING` after roughly 38 seconds, and the previous renderer incorrectly treated that orderly transition as a fatal failure. The current unbuilt code calls `xrEndSession`, keeps polling while idle, and begins again on `READY`. Session state changes now log their names and event times so the next trace can show whether SteamVR resumes. The exact cause of the runtime stopping session is not established; confirm that the session resumes and controller input remains available on the next device run.

Historical Build 94 logs showed a successful V4L2 output `STREAMON` followed by `EBUSY` retries and queue polling errors during decoder reconfiguration. The FFmpeg patch treats `EBUSY` as already streaming only for the Iris HEVC output queue after a source-change event. Verify its behavior separately from the Vulkan renderer. Vulkan ARM64 packaging, controller display, headset frame pacing, video orientation, and 2D recovery still need device validation.

### Diagnostics for new playback features

### Controller visibility and output recovery

Build 99 confirmed that Steam Frame trigger and aim actions arrive, but the application did not submit controller visuals. The Vulkan path now loads SteamVR runtime interaction models and renders them in a transparent projection layer; headset verification is pending. It also syncs actions on no-render frames and uses full cinema yaw for pointer intersection. On VR exit, it switches mpv to `gpu` while its render context is alive, then stops the renderer and refreshes playback; verify recovery on the headset.

- Record mode changes and runtime failures with a stable `event=` label in `steamframe-hwdec.log`. Include the active video output, decoder and graphics backend where relevant.
- Log renderer identity once at startup. Record frame counts, render time and failures at a low rate so a lag report can distinguish decoder stalls from rendering stalls.
- Record playback decoder state and dropped-frame counters every 10 seconds. Keep the heavier per-frame and system metrics behind `NUVIO_STEAMFRAME_DIAGNOSTICS=1`.
- Exclude stream URLs, credentials, subtitles and personal data from diagnostic lines. Include enough context to reproduce headset failures without exposing media access details.

### Render-thread invariants

- Create, render, and destroy one libmpv Vulkan render context with the OpenXR-selected Vulkan device; serialize calls and queue submissions through mpv's lock callbacks.
- Keep mpv render calls on a dedicated OpenXR/render thread and install the render-update callback. The renderer continues presenting at the runtime's requested frame cadence.
- Submit decoded frames and projection results through GPU textures/FBOs. Never read the video frame back to CPU memory for eye projection.
- Drive OpenXR frame timing with `xrWaitFrame`/`xrBeginFrame`/`xrEndFrame`, and report completed swaps to libmpv. Avoid blocking the render thread on Kotlin/UI work or GTK.

## Deliberate exclusions

- Android Media3/ExoPlayer and Android-TV focus/navigation
- WebXR or browser-hosted video
- Proton/FEX or any live translation layer
- HDMI/Dolby-FEL/TV-specific audio features
- Copying a separate VR player's UI or media-server stack into NuvioFrame

## Device validation still required

1. Confirm the Flatpak finds `/opt/steamvr/steamxr_linuxarm64.json` and successfully creates an OpenXR session.
2. Test the cinema quad and each placement control, including reset.
3. Test VR180, VR360, fisheye, mono, side-by-side and top-bottom clips; confirm eye order and head tracking.
4. Verify controls remain usable during cinema mode and flat playback remains unaffected after leaving VR.
5. Check frame pacing and decoder diagnostics during a short headset run. Stop and revert to flat mode if the runtime reports an error.

The UV clips in the local test pack are intentionally not committed to the repository; they are test fixtures for the renderer and projection mapping only.


### Controller display and session exit findings

Build 99 confirms the Steam Frame right trigger and aim pose are active. The OpenXR renderer previously had no controller visuals in cinema mode, skipped action sync when `shouldRender` was false, and used half the panel yaw when projecting controller rays onto cinema controls. Draw tracked controller bodies and laser rays in a transparent projection layer, keep action sync before the no-render return, and use the full yaw for screen-local ray transforms. On VR exit, switch mpv to `gpu` and verify the output while the libmpv render context is still alive, then stop the renderer and refresh playback. The headset log shows `current-vo=n/a` after the previous shutdown order. Headset validation remains required.
