# Native VR playback plan

## Target

Add an optional immersive playback mode for Steam Frame's native Linux ARM64 build. The mode will use OpenXR and Vulkan directly. The normal desktop player remains the existing libmpv/AWT path.

Steam Frame supports native ARM64 Linux applications and OpenXR. The implementation target is therefore a native Linux/OpenXR session, not an Android APK, WebXR page, Proton process, or Android-TV player stack.

## Reference source

- Valve Steam Frame hardware documentation: https://partner.steamgames.com/doc/steamhardware/steamframe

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

The detection result is metadata only until the native VR renderer is available. It is exposed in stream information so test clips can be verified before immersive rendering is enabled. The Linux build now installs OpenXR and Vulkan development packages. The native probe now has an opt-in Vulkan-backed OpenXR session check: launch with `NUVIO_OPENXR_SESSION_PROBE=1` to verify that the runtime can create an OpenXR session on Steam Frame. This check creates and destroys the session without taking over normal flat playback or rendering video.

## Native renderer boundary

1. Kotlin selects immersive mode and passes the detected layout plus the resolved stream to the native desktop bridge.
2. The native Linux path owns the OpenXR instance, session, swapchains, view poses, controller input, and recenter action.
3. Vulkan renders one view per eye using a projection shader:
   - 360°: full equirectangular sphere
   - 180°: forward half-dome
   - fisheye: calibrated fisheye mesh
   - flat: floating rectangle for fallback/testing
4. The decode path remains native libmpv/V4L2 hardware decode where available. The renderer should prefer a Vulkan/dma-buf import path; a GPU copy path is the fallback for compatibility.
5. If OpenXR or Vulkan initialization fails, playback stays in the existing flat desktop player and reports the reason.

## Deliberate exclusions

- Android Media3/ExoPlayer and Android-TV focus/navigation
- WebXR or browser-hosted video
- Proton/FEX or any live translation layer
- HDMI/Dolby-FEL/TV-specific audio features
- Copying a separate VR player's UI or media-server stack into NuvioFrame

## Implementation order

1. Add a Linux ARM64 OpenXR capability probe behind a runtime feature flag.
2. Create and validate an OpenXR session through the Vulkan graphics binding.
3. Create an OpenXR session and clear-color stereo swapchain without video.
4. Render a generated UV test pattern for mono, SBS, and top-bottom layouts.
5. Import the native decoded video frame and replace the test texture.
6. Add recenter and controller menu/back controls.
7. Validate the local clips in `outputs/vr-test-clips` on Steam Frame.
8. Enable the feature only after the normal flat player and fallback path remain green.

The UV clips in the local test pack are intentionally not committed to the repository; they are test fixtures for the renderer and projection mapping only.
