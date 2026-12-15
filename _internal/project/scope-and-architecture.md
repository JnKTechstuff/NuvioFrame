# Project scope and architecture

## Product goal

NuvioFrame is a native Linux ARM64 Flatpak fork of NuvioDesktop for Steam Frame. Playback and rendering must run natively; do not introduce Proton, FEX, WebXR, Android player stacks, or other translation layers. Preserve baseline flat playback, hardware decoding, HTTPS, and Gamescope behavior while adding optional OpenXR cinema and immersive playback.

Upstream projects:

- Fork: https://github.com/JnKTechstuff/NuvioFrame
- Base: https://github.com/NuvioMedia/NuvioDesktop
- VR reference player: https://github.com/remotesojourner/frameplayerx (reference only; do not transplant its architecture without review)

## Branch and source map

- Working branch: `features/vr-full-support`.
- The NuvioDesktop `Dev` beta line was merged at `0.1.44-beta` (`e0625970`) in merge commit `aafec3fe`; the parent is the NuvioFrame VR head `01a9a620`. Review upstream changes against the Steam Frame ARM64 target during future syncs and preserve fork-specific playback/rendering behavior.
- Latest remote VR fixes through `854c4472` were merged locally in `dc9c5122`; OpenXR controller input, pacing, beta playback changes, and VR diagnostics now share one history. No build was started for these local sync commits.
- `upstream` fetch remote: `https://github.com/NuvioMedia/NuvioDesktop.git`. It is fetch-only; push to `origin` (`JnKTechstuff/NuvioFrame`).
- `codex/pre-beta-sync` and stash `pre NuvioDesktop 0.1.44-beta sync` preserve the pre-merge VR tree until combined work is reviewed and committed.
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
