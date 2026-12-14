# Project scope and architecture

## Product goal

NuvioFrame is a native Linux ARM64 Flatpak fork of NuvioDesktop for Steam Frame. Playback and rendering must run natively; do not introduce Proton, FEX, WebXR, Android player stacks, or other translation layers. Preserve baseline flat playback, hardware decoding, HTTPS, and Gamescope behavior while adding optional OpenXR cinema and immersive playback.

Upstream projects:

- Fork: https://github.com/JnKTechstuff/NuvioFrame
- Base: https://github.com/NuvioMedia/NuvioDesktop
- VR reference player: https://github.com/remotesojourner/frameplayerx (reference only; do not transplant its architecture without review)

## Branch and source map

- Working branch: `features/vr-full-support`. The redundant remote branch `codex/steamframe-vr-openxr` was merged into this branch and deleted after confirming both pointed to the same commit (`da3dbbd5`).
- Local and remote `features/vr-full-support` were synchronized at `da3dbbd5` after retrying Git fetch successfully. The redundant remote branch was deleted after both remote refs were verified at the same commit.
- Flatpak workflow: `.github/workflows/nuvio-aarch64-flatpak.yml`.
- Flatpak manifest: `scripts/linux/nuvio-flatpak.yml`.
- Native playback, decoding setup, overlay composition, and diagnostics: `composeApp/src/desktopMain/native/linux/player_bridge.cpp`.
- OpenXR session, swapchains, cinema/projection rendering, and controller input: `composeApp/src/desktopMain/native/linux/openxr_mpv_renderer.cpp` and `.h`.
- Player controls: `composeApp/src/desktopMain/resources/player-ui/controls.html` and `controls.js`.
- Feature behavior and UI state: `composeApp/src/commonMain/kotlin/com/nuvio/app/features/player/`.
- Existing broader handoff and feature plan: `docs/agent-handoff-worksheet.md` and `docs/native-vr-playback-plan.md`.

Always inspect `git status` and the active branch before editing. The working tree may contain user or in-progress agent changes; preserve them and avoid staging unrelated edits.

## Design constraints

- Normal flat playback remains the baseline and must recover after VR exit.
- OpenXR should initialize only when requested; runtime unavailability must not break flat playback.
- Keep video frames on the GPU; avoid CPU readback for projection/compositing.
- Maintain one aligned video/UI surface. Resizing must update both together and keep UI hit testing in the same coordinate space.
- Log meaningful feature transitions and failures, without exposing stream URLs, credentials, subtitles, or personal data.
- Successful CI packaging does not prove headset behavior; report those separately.
