# Native VR playback plan

## Target

Add an optional immersive playback mode for Steam Frame's native Linux ARM64 build. The mode will use OpenXR and Vulkan directly. The normal desktop player remains the existing libmpv/AWT path.

Steam Frame supports native ARM64 Linux applications and OpenXR. The implementation target is therefore a native Linux/OpenXR session, not an Android APK, WebXR page, Proton process, or Android-TV player stack.

## Reference source

- Valve Steam Frame hardware documentation: https://partner.steamgames.com/doc/steamhardware/steamframe

## Playback model

The common playback layer now detects a `VrVideoLayout`:

- equirectangular 180° or 360°
- fisheye
- mono
- side-by-side or reversed side-by-side
- top-bottom or reversed top-bottom

The detection result is metadata only until the native VR renderer is available. It is exposed in stream information so test clips can be verified before immersive rendering is enabled. The Linux build now installs OpenXR and Vulkan development packages, allowing a small native capability probe and later renderer target to link against the system OpenXR loader. This does not yet create a headset session or render video.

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
2. Create an OpenXR session and clear-color stereo swapchain without video.
3. Render a generated UV test pattern for mono, SBS, and top-bottom layouts.
4. Import the native decoded video frame and replace the test texture.
5. Add recenter and controller menu/back controls.
6. Validate the local clips in `outputs/vr-test-clips` on Steam Frame.
7. Enable the feature only after the normal flat player and fallback path remain green.

The UV clips in the local test pack are intentionally not committed to the repository; they are test fixtures for the renderer and projection mapping only.
