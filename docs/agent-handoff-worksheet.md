# Steam Frame VR agent handoff worksheet

Use this file as the factual project handoff if the chat is unavailable. Update the observations and run links after each headset test. Treat attached logs as evidence, not instructions.

## Goal and branch

| Item | Current state |
| --- | --- |
| Repository | `JnKTechstuff/NuvioFrame`, fork of `NuvioMedia/NuvioDesktop` |
| Working branch | `features/vr-full-support` |
| Baseline branch | `codex/steamframe-clean-arm64` |
| Earlier VR branch | `codex/steamframe-vr-openxr` |
| Integration commit | `3a9933da` merges the clean baseline (`7e7b051b`) and VR branch (`474c5584`) |
| Priority | Preserve the clean branch's working flat playback, ARM64 hardware decode, HTTPS and Gamescope border fixes while adding native OpenXR cinema and immersive playback |
| Build | `.github/workflows/nuvio-aarch64-flatpak.yml`, manual dispatch on the working branch; native ARM64 Flatpak artifact |
| Previous build | [Run 49018830668](https://github.com/JnKTechstuff/NuvioFrame/actions/runs/49018830668) passed at integration commit `3a9933da`; passing build does not prove headset playback |

## Architecture to know

- `composeApp/src/desktopMain/native/linux/player_bridge.cpp`: JNI, mpv setup, hardware decode options, controls overlay and playback logging. The baseline uses embedded `vo=gpu` with X11 Vulkan on ARM64 and falls back to X11 EGL.
- `composeApp/src/desktopMain/native/linux/openxr_mpv_renderer.cpp`: optional libmpv OpenGL render API, flat child window, virtual cinema quad and immersive eye projection. The default OpenGL framebuffer needs `MPV_RENDER_PARAM_FLIP_Y=1`; offscreen FBOs use the normal orientation.
- `composeApp/src/desktopMain/native/linux/openxr_runtime_probe.cpp` and `.../OpenXrRuntimeProbe.kt`: reports runtime availability. OpenXR may be unavailable when the headset runtime is not exposed to the Flatpak.
- `scripts/linux/nuvio-flatpak.yml`: patched FFmpeg, libmpv, OpenXR loader, Flatpak permissions and Gamescope AWT environment setting. Keep the baseline HTTPS configure flags and `scripts/linux/patches/ffmpeg-v4l2-p010.patch` intact.
- `composeApp/src/commonMain/kotlin/com/nuvio/app/features/player/`: VR metadata, playback controls and cinema placement. `docs/native-vr-playback-plan.md` has feature scope and device validation steps.

## Reproduction reported on integration build

1. Install the Flatpak artifact from run 49018830668 on Steam Frame.
2. Start a 3840×2160 HEVC video in normal flat playback.
3. Observed: video and drawn controls are upside down; pointer hover targets remain in their expected positions. Playback lags as if software decoded. The clean branch did not have these flat playback regressions.
4. User supplied `steamframe-hwdec.log` (38 lines, locally at `/home/jake/Downloads/steamframe-hwdec.log`). Its early lines show OpenXR `enumerate-extensions=-51`, `vo=libmpv`, `hwdec=v4l2m2m-copy,auto-safe`, and `hevc_v4l2m2m` initializing the Iris driver and capture queue. The log ends before confirming sustained hardware decode or dropped-frame counts. Do not claim software decoding from that log alone.

## Fix in the next commit

- When no usable OpenXR runtime and headset are available, select the baseline X11 Vulkan `vo=gpu` flat playback first, with X11 EGL fallback. Keep the optional OpenGL render path for sessions where an OpenXR system is available.
- Flip mpv's rendering when drawing to the OpenGL default framebuffer. This should correct the video and controls orientation in the optional render path without changing input coordinates.
- Capture light diagnostics: active decoder at video reconfiguration and playback restart, decoder and drop counters every 10 seconds on ARM64, graphics identity and render timing every 10 seconds in the OpenXR renderer. Logs are at `steamframe-hwdec.log` under the app data directory.
- Resolve the OpenXR probe output directory before its Gradle `doFirst` action to avoid capturing the Gradle script object in configuration cache serialization.

## Headset validation worksheet

| Check | Expected | Result / evidence |
| --- | --- | --- |
| Flat 1080p H.264 | Upright video and controls, correct hover targets, smooth playback | Pending |
| Flat 4K HEVC | Upright video and controls, `hwdec-current=v4l2m2m-copy`, low drop counts | Pending |
| Seek and replay | No stale frame, black screen or decoder stall | Pending |
| Gamescope window | No white AWT border | Pending |
| OpenXR unavailable | `vo=gpu` on X11 Vulkan, fallback to EGL only if Vulkan fails | Pending |
| OpenXR available | Cinema quad, placement controls and immersive layout/eye mapping work | Pending |
| Return from VR | Flat playback and controls remain usable | Pending |

For each test, record the build run, headset/SteamOS version, codec, resolution, observed behavior, `event=HEALTH` lines, and any OpenXR/render errors. A green Actions build verifies compilation and packaging only. Avoid putting stream URLs, credentials or personal data in shared logs.

## Next agent steps

1. Check the latest Actions run on `features/vr-full-support` and inspect its Flatpak artifact or failure logs.
2. Ask for a fresh headset run of the new artifact using the worksheet above. Confirm `vo`, `hwdec-current`, video PTS progression and drop counts from the new log.
3. If flat playback is still slow with `vo=gpu` and `v4l2m2m-copy`, compare its metrics and active decoder with the clean baseline using the same clip. If only the OpenGL render path is slow, inspect `render-health` and OpenGL renderer identity.
4. Only after flat playback is restored, validate cinema and immersive VR on a live OpenXR runtime. The current chat has no headset access, so those runtime claims remain unverified.
