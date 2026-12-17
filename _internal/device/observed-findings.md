# Steam Frame observed findings

These notes summarize user-supplied headset logs and reports. They are observations from specific builds, not universal runtime behavior.

## Working behavior

- Flat video playback was reported working after baseline restoration.
- VR exit restored the flat 2D application in a later test; preserve this behavior.
- A later VR test entered the OpenXR scene and trigger clicks reached play/pause, but the scene was black, controller input/visuals were incomplete, and the UI was unresponsive.

## Latest supplied log: `steamframe-hwdec (2).log` (December 2026)

- SteamVR runtime 2.19.5 advertised `XR_VALVE_frame_controller_interaction`, `XR_EXT_render_model`, and `XR_EXT_interaction_render_model`.
- Nuvio logged `OpenXR controller visuals=tracked-body+laser cinema-overlay=enabled`; the white controller visual is app-rendered geometry, not SteamVR's compositor overlay.
- Trigger actions arrived, including right-trigger clicks for player controls. Pointer hit/miss events suggest the input path is alive, while target mapping/coordinate alignment remains suspect.
- Cinema swapchain was 3408×1704 (2:1); per-eye swapchains were 3408×3408. The player overlay is captured at host dimensions. A size mismatch can crop or misalign UI unless overlay and video use matching render dimensions and transforms.
- Overlay composition used a 33 ms timer (~30Hz); pointer movement was throttled to 33 ms. These are plausible latency contributors, not proof they are the sole cause.
- Hardware decoder reported `v4l2m2m-copy`; the log also included startup capture/timestamp and A/V desync messages and 17 dropped frames. It later reported zero decoder drops. Diagnose lag using the full timeline; do not infer software decode from stutter alone.
- Previous renderer health timing included blocking `xrWaitFrame`, so it conflated runtime pacing and app render work. Separate wait time from render work when interpreting performance.
- FramePlayerX is a native Steam Frame OpenXR reference using Vulkan; it exposes passthrough as an explicit blend-mode toggle (alpha blend on, opaque off). Its controller input binds the Valve Steam Frame interaction profile first, with fallback profiles. Nuvio currently uses OpenGL and must keep opaque blend selected to avoid forcing passthrough.

## Latest test report

- VR entry and exit work; trigger play/pause works; the cinema UI follows the player. Controller overlay and UI clicks still fail, and video cadence is poor with intermittent black frames.
- Passthrough remains on because Nuvio selected alpha environment blend whenever supported. Opaque blend is now selected so SteamVR controls the environment/passthrough state; confirm the Steam button toggle on device.
- Controller render-model data is runtime-provided but must be drawn by the app. The log showed the right Steam Frame model loaded (12 meshes/nodes), but no visibility confirmation. The render overlay now uses separate low-resolution swapchains and logs pose/layer transitions.
- The 3408×1704 cinema video surface is now capped at 2048 pixels wide/high while preserving aspect. UI overlay geometry follows the cinema surface size.
- Added queued/dispatched/UI-target click diagnostics to distinguish native input delivery from WebKit hit testing. Verify a click reaches a real control in the next device run.
- The latest log showed intermittent renderer work near 35–39 ms, 54 dropped video frames, and zero decoder drops. Hardware decoding is active, but output pacing/transfer remain under investigation.

## `steamframe-hwdec (3).log` build identity

- User confirmed this test used build 0.01.8. However, the log reports `cinema-overlay=enabled` and a 3408×1704 cinema swapchain; build 106 source should report opaque environment blend and a cinema surface capped at 2048.
- The log repeatedly reported zero interaction render models at session start, then exactly one model for `/user/hand/right`; the active interaction profile was also right-hand-only while the left path remained `none`. This explains missing/incomplete controller visuals more directly than assuming the runtime's system overlay was expected to appear in the app.
- Input diagnostics show the right trigger activated and generated VR-control clicks, and pointer rays alternated between hit and miss. No UI-target/WebView click dispatch was logged, so this build does not prove a controller click reached an actual UI control.
- Renderer health was consistently poor during cinema playback: typical XR work averaged about 27–39 ms per frame, with a 1.11 s maximum stall. Playback logged audio/video desynchronization, 37–38 dropped video frames, and zero decoder drops. Hardware decode was active (`v4l2m2m-copy`); investigate XR render/transfer pacing and frame stalls rather than labeling this software decode.
- Keep this as a package identity mismatch until the app/native-library fingerprints identify the installed bits; do not diagnose permanent passthrough from this log alone.
- Build 106 Actions logs confirm the ARM64 renderer compile and Flatpak packaging both ran successfully. The app version and loaded native-library contents therefore disagree; investigate which installed/package resource is actually loaded before treating this as a renderer regression.
- Startup now logs app version, native-library source/path, SHA-256, and native compile timestamp/architecture to make the next package identity conclusive.
- Build 107 (0.01.9) failed before packaging because a GitHub API file update truncated `player_bridge.cpp`. The full local file has been restored to the VR branch and its Git blob hash verified against the local checkout; rebuild from that corrected branch head.
- Cinema now reuses its last released swapchain image when mpv reports no update and the controller pointer is stable, avoiding redundant full-resolution video renders each headset frame.
- Immersive mode now retains the decoded video texture between libmpv frame updates while still reprojecting it for every headset pose; renderer health logs count mpv renders to compare against headset refreshes.
- OpenXR controller bindings now suggest the full binding set once per profile (as required by OpenXR), including both Steam Frame trigger click and analog value; prior per-path probes could replace earlier bindings and leave aim/UI input unbound.
- Runtime controller model pose loss is now logged from the first invalid pose, with OpenXR result and per-axis tracking-valid flags; previously an initially unavailable model could be skipped without a reason.
- Native VR UI click queue, WebView dispatch dimensions, and clicked target category are now written to normal logs for device-side input diagnosis.
- Build 109 (`0.01.11`, commit `c328e7d`) completed successfully and uploaded the ARM64 Flatpak artifact. It includes the binding, rendering-cadence, pose-diagnostic, and opaque-blend changes above; no headset result exists yet for this build.
- Khronos documentation confirms runtime interaction models are assets the application renders, not SteamVR's compositor controller overlay. Current implementation submits its own alpha projection layer containing SteamVR-provided model assets; compare visually on device before changing the approach.
- FramePlayerX's current documented pipeline uses Vulkan and decoder buffers directly, with unchanged content not redrawn. NuvioFrame's mpv/OpenGL path remains a potential performance architecture gap; do not infer root cause without frame/render timing from a current-build headset log.

## `steamframe-hwdec (4).log` follow-up

- Passthrough is fixed: this run logged opaque environment blending, leaving passthrough to SteamVR.
- The runtime loaded one Steam Frame model, for the right hand only, and submitted its alpha projection layer. The user still saw no controller models. Right-hand aim tracking and trigger presses worked, but no pointer click queue, WebView dispatch, or DOM-target events were present in the log.
- A concrete surface-size mismatch is present: decoded video is 1920×1080, while the cinema swapchain is 2048×1024 (2:1). The supplied media dimensions are stale or defaulted when VR is enabled; use mpv's active `video-params/w`, `video-params/h`, and display aspect so the cinema surface, UI, and pointer share the actual geometry.
- Rendering remains too slow: OpenXR work averaged 22–23 ms in early intervals and 9–12 ms later, with a 1.15 s maximum stall; playback reached 68 dropped frames and reported A/V desynchronization. Hardware decoding remained active (`v4l2m2m-copy`) with zero decoder drops. Eye swapchains at 3408×3408 are far above the 1080p source workload; cap native render targets and measure again.
- GitHub Actions build 110 (0.01.12) succeeded and uploaded a Flatpak artifact, but its prerelease step was skipped because `publish_release` was unchecked. The next workflow revision removes that opt-out and always attaches the direct `.flatpak` to a prerelease after a successful build.
- The next VR revision will size Cinema from mpv's live pixel dimensions and display aspect, reduce each 3408×3408 eye render target to 2048×2048, render the pointer reticle with isolated OpenGL state, accept aim/clicks from either hand, deduplicate overlapping trigger-click and analog actions, and record click queue → WebView → DOM-target results in the main log.

## Current user-reported issues to validate

- Build `0.01.29` reached the first OpenXR frame, then libplacebo aborted at `pl_tex_clear_ex` because the app-owned Vulkan source image lacked `VK_IMAGE_USAGE_TRANSFER_DST_BIT`. Controller model enumeration initially returned `XR_ERROR_SESSION_NOT_RUNNING`, then completed with zero models after session start. The next build adds the required image usage and logs source image flags; headset playback and controller rendering remain unverified.
- Build `0.01.30` displayed video in opaque VR mode with hardware decoding and zero observed decoder drops. The app exited after SteamVR switched the session to `FOCUSED` and sent a controller-models-changed event; the app log contains no crash backtrace. Model loading and input are still unverified.
- Build `0.01.32` reached video playback, then repeatedly stopped at parsing the 2 MB runtime Steam Frame controller GLB immediately after focus. Crash capture reported an unlimited core limit but produced no HotSpot fatal log, so a renderer stall or external kill remains possible. Move CPU model parsing off the XR frame thread and save the runtime GLB under `$XDG_CACHE_HOME/nuvio/diagnostics/` for local reproduction. The source is RGBA8 UNORM while SteamVR selected an sRGB swapchain; decode sampled color before writing to that sRGB target to avoid double encoding.
- Build `0.01.33` still exited immediately after queueing parse. The exact saved Steam Frame GLB parses and loads in 1–3 ms with the vendored `cgltf` under ASan/UBSan. The VR controller object had undefined `cgltf_parse`, `cgltf_load_buffers`, and `cgltf_free` symbols because it omitted `CGLTF_IMPLEMENTATION`; define the implementation in that object and bind its functions locally. The async parser is unnecessary for this asset and has been removed.

1. VR UI interaction is unreliable or absent.
2. The custom controller visual should be replaced by the runtime's Steam Frame model when extension support permits.
3. VR UI and video are laggy.
4. Cinema UI appears cropped/anchored in part of the display.
5. The playback window must be resizable while UI/video remain aligned.
6. VR exit must continue to restore 2D playback.

For every new device run, capture build label, SteamOS/runtime version, selected mode, video codec/resolution, decoder and VO, frame advancement/drop data, OpenXR extension/action state, swapchain sizes, UI overlay dimensions, and VR exit outcome. Keep sensitive stream details out of logs.

## `steamframe-hwdec (24).log` (2026-12-16)

- Normal cinema playback and controller clicks work on device. The Steam Frame controller model remains invisible.
- This log has the old `UI_POINTER_EVAL_COMPLETE target=1` format and lacks model-pose and controller-layer events added in build `0.01.35`. GitHub Actions completed `0.01.35`, but this capture does not establish that the headset ran it. Use a log from the installed build to distinguish model pose, geometry, and layer issues.

## `steamframe-hwdec (25).log` (2026-12-16)

- Build `0.01.36` submitted two independent UI quad layers and the controller projection layer. The right-hand runtime model loaded from SteamVR, reported a valid pose, and the ray was visible, but the model mesh itself remained invisible. The controller atlas is very dark (mean RGB roughly 15/255). Investigate per-node visibility and brighten the unlit runtime mesh while preserving its geometry.
