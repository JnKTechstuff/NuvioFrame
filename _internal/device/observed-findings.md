# Steam Frame observed findings

These notes summarize user-supplied headset logs and reports. They are observations from specific builds, not universal runtime behavior.

## Working behavior

- Flat video playback was reported working after baseline restoration.
- VR exit restored the flat 2D application in a later test; preserve this behavior.
- A later VR test entered the OpenXR scene and trigger clicks reached play/pause, but the scene was black, controller input/visuals were incomplete, and the UI was unresponsive.

## Latest supplied log: `steamframe-hwdec (9).log`

- SteamVR runtime 2.19.5 advertised `XR_VALVE_frame_controller_interaction`, `XR_EXT_render_model`, and `XR_EXT_interaction_render_model`.
- Nuvio logged `OpenXR controller visuals=tracked-body+laser cinema-overlay=enabled`; the white controller visual is app-rendered geometry, not SteamVR's compositor overlay.
- Trigger actions arrived, including right-trigger clicks for player controls. Pointer hit/miss events suggest the input path is alive, while target mapping/coordinate alignment remains suspect.
- Cinema swapchain was 3408×1704 (2:1); per-eye swapchains were 3408×3408. The player overlay is captured at host dimensions. A size mismatch can crop or misalign UI unless overlay and video use matching render dimensions and transforms.
- Overlay composition used a 33 ms timer (~30Hz); pointer movement was throttled to 33 ms. These are plausible latency contributors, not proof they are the sole cause.
- Hardware decoder reported `v4l2m2m-copy`; the log also included startup capture/timestamp and A/V desync messages and 17 dropped frames. It later reported zero decoder drops. Diagnose lag using the full timeline; do not infer software decode from stutter alone.
- Previous renderer health timing included blocking `xrWaitFrame`, so it conflated runtime pacing and app render work. Separate wait time from render work when interpreting performance.

## Current user-reported issues to validate

1. VR UI interaction is unreliable or absent.
2. The custom controller visual should be replaced by the runtime's Steam Frame model when extension support permits.
3. VR UI and video are laggy.
4. Cinema UI appears cropped/anchored in part of the display.
5. The playback window must be resizable while UI/video remain aligned.
6. VR exit must continue to restore 2D playback.

For every new device run, capture build label, SteamOS/runtime version, selected mode, video codec/resolution, decoder and VO, frame advancement/drop data, OpenXR extension/action state, swapchain sizes, UI overlay dimensions, and VR exit outcome. Keep sensitive stream details out of logs.
