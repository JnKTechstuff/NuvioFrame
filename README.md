<div align="center">

<img src="https://nuvio.tv/assets/nuvio-app-logo-wordmark.webp" alt="Nuvio" width="250" />

# NuvioFrame

**Your media library, built for Steam Frame.**

An unofficial [Nuvio Desktop](https://github.com/NuvioMedia/NuvioDesktop) fork focused on native ARM64 playback and an immersive VR video experience.

[![Platform](https://img.shields.io/badge/platform-Steam%20Frame-1b2838?style=flat-square)](https://partner.steamgames.com/doc/steamhardware/steamframe)
[![Architecture](https://img.shields.io/badge/Linux-ARM64-1793d1?style=flat-square)](https://github.com/JnKTechstuff/NuvioFrame)
[![License](https://img.shields.io/badge/license-GPL--3.0-blue?style=flat-square)](./LICENSE)

[Features](#what-makes-nuvioframe-different) · [VR playback](#vr-playback) · [Install](#install) · [Upstream](#upstream-and-license)

</div>

> **Early test build.** The native flat player is available for testing. Immersive VR playback is in development and is not yet part of a usable release. This project was developed using OpenAI Codex, it is not natively developed so take that for what you will. I do know how to code moderately well but this is not happening on this project!

## What makes NuvioFrame different

| Feature | Status | What it does |
| --- | --- | --- |
| **Native Steam Frame build** | Testing | Runs as a Linux ARM64 Flatpak on the headset, without Android or live CPU architecture translation. |
| **Hardware video decoding** | Testing | Uses the Snapdragon's Qualcomm Iris decoder through V4L2 M2M for supported streams. |
| **Vulkan playback** | Testing | Prefers Vulkan rendering on Steam Frame. A 4K HEVC headset test with hardware decoding reported smooth playback. |
| **Bring your own sources** | Available from Nuvio Desktop | Browse your media with artwork, subtitles, playback controls, and saved progress. |
| **Immersive VR video** | In development | Native OpenXR playback for 180° and 360° video, with mono and stereo layouts. |

## VR playback

NuvioFrame's main goal is to make video feel at home in the Steam Frame headset. The VR player is being built as a **native Linux OpenXR experience**. The first target is head-tracked 180° and 360° playback; stereo side-by-side and top-bottom layouts follow the same native path.

The current VR work detects video layouts and checks for an OpenXR runtime. It does **not** yet display video immersively. Until the VR player is ready, media plays on the existing flat screen.

## Install

Public releases are not available yet. Test Flatpaks are shared during development; a release download will be added here once the Steam Frame baseline is confirmed.

After obtaining a NuvioFrame `.flatpak` file, install and launch it on the headset in Desktop Mode:

```bash
flatpak install --user ./Nuvio-SteamFrame-Linux-aarch64-*.flatpak
flatpak run com.nuvio.media.desktop
```

The Flatpak uses the existing Nuvio Desktop application ID while this fork is being prepared. It may replace another installation with the same ID.

## Upstream and license

NuvioFrame is an **unofficial fork** of [Nuvio Desktop](https://github.com/NuvioMedia/NuvioDesktop). It is not affiliated with or supported by the upstream Nuvio team. Please report fork-specific problems in [this repository](https://github.com/JnKTechstuff/NuvioFrame/issues).

NuvioFrame does not provide media or streaming sources. Bring content you are permitted to play.

Licensed under [GPL-3.0](./LICENSE).
