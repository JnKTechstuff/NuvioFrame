# Native VR playback plan

## Target

Add an optional immersive playback mode for Steam Frame's native Linux ARM64 build. The mode will use OpenXR with a graphics binding compatible with libmpv's native render API. The normal desktop player remains the existing libmpv/AWT path.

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

The detection result is metadata only until the native VR renderer is available. It is exposed in stream information so test clips can be verified before immersive rendering is enabled. The native probe reports Vulkan/OpenGL extensions and OpenGL API version limits; with `NUVIO_OPENXR_SESSION_PROBE=1`, it also creates and destroys Vulkan and GLX OpenXR sessions. These are capability checks only: they do not render frames or take over normal flat playback.

## Native renderer implementation

The Linux ARM64 player starts flat playback with the clean baseline's embedded Vulkan `vo=gpu` output. The VR control remains visible and attempts OpenXR activation when pressed. The latest headset log proved that mpv's `libmpv` VO must not be selected before creating its render context: mpv emitted `No render context set`, then reported `current-vo=n/a`, leaving video and VR activation black. The renderer now creates the GLX/libmpv render context first, logs `MPV_RENDER_CONTEXT_READY`, then switches to `vo=libmpv`. Build 94 showed that correct context ordering alone does not preserve playback: the live output switch can reinitialize Iris V4L2, leave `hwdec-current=n/a`, and fail to emit a fresh `PLAYBACK_RESTART`. After switching outputs, the recovery path issues an exact seek at the current position and waits for `PLAYBACK_RESTART`, a nonempty decoder state, and a new mpv `MPV_RENDER_UPDATE_FRAME` before continuing. It also requires hardware decoding unless the user selected software decoding. The baseline restore path checks playback time because no mpv render context is retained there. If baseline playback recovery fails, the code tries the `libmpv` flat renderer as a fallback and reports both outcomes. Keep the flat baseline path unchanged, use the same mpv core, and do not add a second video-frame CPU readback path.

The player action cycles through virtual cinema, immersive projection when the current stream has recognized VR metadata, then flat playback. Cinema uses a dedicated quad swapchain matched to the source aspect ratio; immersive rendering retains the recommended per-eye swapchains and supports equirectangular 180°/360° and fisheye projection, mono/SBS/TB eye layouts, head-tracked view rays and yaw adjustment. Cinema placement controls change distance, screen width, height and yaw. Metadata detection uses the current filename and frame dimensions; unusual filenames can therefore require future manual layout selection.

OpenXR initialization stays dormant until the user enables a VR mode. It checks the runtime's OpenGL extension and GL version requirements, uses frame pacing and swapchain ownership calls, and returns to flat mode after runtime/render errors. Steam Frame's OpenXR controller profile supplies tracked aim poses and an analog trigger action bound to `/input/trigger/value`; candidate bindings are validated individually, with Touch and simple-controller fallbacks. The right trigger clicks the composited Nuvio controls at the reticle; the left trigger seeks back. In cinema and immersive modes, the existing mpv controls overlay stays interactive through the controller ray. VR mode transitions run off the UI thread. Flatpak packaging includes the Khronos loader and grants read-only access to Steam Frame's host SteamVR runtime manifest and OpenXR config. If SteamVR is not installed or discoverable, normal flat playback remains available.

Build 94's device log shows SteamVR sent `XR_SESSION_STATE_STOPPING` after roughly 38 seconds, and the previous renderer incorrectly treated that orderly transition as a fatal failure. The current unbuilt code calls `xrEndSession`, keeps polling while idle, and begins again on `READY`. Session state changes now log their names and event times so the next trace can show whether SteamVR resumes. The exact cause of the runtime stopping session is not established; confirm that the session resumes and controller input remains available on the next device run.

The ARM64 build validates compilation and packaging. The Build 94 FFmpeg log showed a successful V4L2 output `STREAMON` followed by `EBUSY` retries and queue polling errors during decoder reconfiguration. The current unbuilt FFmpeg patch treats `EBUSY` as already streaming only for the Iris HEVC output queue after a source-change event; it does not apply this behavior to other V4L2 streams. OpenGL OpenXR behavior still needs headset testing; a [ValveSoftware/SteamOS report](https://github.com/ValveSoftware/SteamOS/issues/3065) describes GPU hangs in some OpenGL OpenXR apps on SteamOS 0.5.8.

### Diagnostics for new playback features

### Controller visibility and output recovery

Build 99 confirmed that Steam Frame trigger and aim actions arrive, but the application did not submit controller visuals. Cinema pointer transforms also used half the screen yaw, and action sync stopped on `shouldRender=false` frames. Draw tracked controller bodies and laser rays in a transparent projection layer, keep action sync before the no-render return, and use full screen yaw for ray intersection. On VR exit, switch mpv to `gpu` while its libmpv render context is alive, then stop the renderer and refresh playback; the prior shutdown order left `current-vo=n/a`.

- Record mode changes and runtime failures with a stable `event=` label in `steamframe-hwdec.log`. Include the active video output, decoder and graphics backend where relevant.
- Log renderer identity once at startup. Record frame counts, render time and failures at a low rate so a lag report can distinguish decoder stalls from rendering stalls.
- Record playback decoder state and dropped-frame counters every 10 seconds. Keep the heavier per-frame and system metrics behind `NUVIO_STEAMFRAME_DIAGNOSTICS=1`.
- Exclude stream URLs, credentials, subtitles and personal data from diagnostic lines. Include enough context to reproduce headset failures without exposing media access details.

### Render-thread invariants

- Create, render, and destroy one libmpv render context with the same current OpenGL context, as required by mpv's API.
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
