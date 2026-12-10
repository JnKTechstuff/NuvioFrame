# NuvioFrame

NuvioFrame is a [Nuvio Desktop](https://github.com/NuvioMedia/NuvioDesktop) fork for the Valve Steam Frame. It keeps the desktop app's library and playback experience while adding a native Linux ARM64 Flatpak and Steam Frame specific playback support. This is a tester build, not a published Steam app.

## Steam Frame baseline

- Native ARM64 Linux build; no Android player stack or live architecture translation.
- Qualcomm Iris hardware video decoding through V4L2 M2M when the stream is supported.
- Vulkan X11 rendering preferred on ARM64, with EGL as an initialization fallback. A Steam Frame test of 4K HEVC playback with Vulkan and hardware decoding reported no headset lag; the packaged default still needs device confirmation.
- Detailed playback diagnostics are opt-in so their sampling does not burden normal playback.

Download the latest successful artifact from [Steam Frame ARM64 Flatpak — clean playback baseline](https://github.com/JnKTechstuff/NuvioFrame/actions/workflows/nuvio-aarch64-flatpak.yml). Extract the ZIP and install the `.flatpak` on the headset:

```bash
flatpak install --user ./Nuvio-SteamFrame-Linux-aarch64-*.flatpak
flatpak run com.nuvio.media.desktop
```

For a short diagnostic session, launch with `flatpak run --env=NUVIO_STEAMFRAME_DIAGNOSTICS=1 com.nuvio.media.desktop`. The log is at `~/.var/app/com.nuvio.media.desktop/data/nuvio/steamframe-hwdec.log`. It can contain playback metadata, so review it before sharing publicly.

## Project direction

The current priority is a stable Steam Frame baseline. A separate branch, `codex/steamframe-vr-playback`, is being developed for native OpenXR immersive playback of VR video. Its existing layout detection and runtime probe are preparation; immersive rendering is not yet available. Playback enhancements live separately in `codex/steamframe-playback-features`. These branches will be tested before integration.

NuvioFrame is a fork of Nuvio Desktop, built with Kotlin Multiplatform and Compose Multiplatform. For other desktop platforms and upstream releases, see the [original project](https://github.com/NuvioMedia/NuvioDesktop). Source code remains under [GPL-3.0](./LICENSE).
